#include "linvx/win32.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <sys/stat.h>

namespace linvx::win32 {
namespace {

struct AsiSettings {
    bool loadPlugins = true;
    bool loadFromScriptsOnly = false;
    bool loadRecursively = true;
    bool dontLoadFromDllMain = true;
    bool debugLog = false;
    std::string loadExtraPlugins;
    std::string loadFromApi;
    std::string overloadFromFolder = "update";
};

struct PluginEntry {
    std::filesystem::path path;
    std::filesystem::path cwd;
    bool early = false;
};

std::mutex g_mu;
Loader* g_loader = nullptr;
std::filesystem::path g_exeDir;
std::filesystem::path g_exeDirCanonical;
std::filesystem::path g_logPath;
AsiSettings g_settings;
std::vector<PluginEntry> g_plugins;
std::unordered_set<const LoadedImage*> g_earlyModules;
std::unordered_set<const LoadedImage*> g_initializedModules;
std::unordered_set<const LoadedImage*> g_loadedModules;
std::atomic<int> g_pluginState{2}; // 0 = pending, 1 = loading, 2 = done
std::atomic<bool> g_busy{false};
bool g_configured = false;
bool g_requested = false;

std::string lowerAscii(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string trimAscii(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string normalizeConfigPath(std::string_view text) {
    std::string out(text);
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::vector<std::string> splitList(std::string_view value, char delimiter) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t end = value.find(delimiter, start);
        const std::size_t stop = end == std::string_view::npos ? value.size() : end;
        std::string item = trimAscii(value.substr(start, stop - start));
        if (!item.empty()) {
            out.push_back(std::move(item));
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return out;
}

std::optional<std::string> readIniValue(const std::filesystem::path& filePath,
                                        std::string_view section, std::string_view key) {
    std::ifstream file(filePath);
    if (!file) {
        return std::nullopt;
    }
    std::string line;
    std::string currentSection;
    while (std::getline(file, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
            continue;
        }
        if (trimmed.front() == '[') {
            const std::size_t close = trimmed.find(']');
            currentSection = close == std::string::npos
                                 ? std::string()
                                 : trimAscii(trimmed.substr(1, close - 1));
            continue;
        }
        const std::size_t eq = trimmed.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        if (lowerAscii(currentSection) == lowerAscii(section) &&
            lowerAscii(trimAscii(trimmed.substr(0, eq))) == lowerAscii(key)) {
            std::string value = trimAscii(trimmed.substr(eq + 1));
            const std::size_t comment = value.find(';');
            if (comment != std::string::npos) {
                value = trimAscii(value.substr(0, comment));
            }
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                value = value.substr(1, value.size() - 2);
            }
            return value;
        }
    }
    return std::nullopt;
}

bool parseBool(std::string_view value, bool fallback) {
    const std::string text = lowerAscii(trimAscii(value));
    if (text.empty()) {
        return fallback;
    }
    if (text == "true" || text == "yes" || text == "on") {
        return true;
    }
    if (text == "false" || text == "no" || text == "off") {
        return false;
    }
    return std::strtol(text.c_str(), nullptr, 0) != 0;
}

void readIniBool(const std::filesystem::path& filePath, std::string_view section,
                 std::string_view key, bool& target) {
    if (const auto value = readIniValue(filePath, section, key)) {
        target = parseBool(*value, target);
    }
}

void readIniString(const std::filesystem::path& filePath, std::string_view section,
                   std::string_view key, std::string& target) {
    if (const auto value = readIniValue(filePath, section, key)) {
        target = normalizeConfigPath(*value);
    }
}

AsiSettings loadSettings(const std::filesystem::path& exeDir) {
    AsiSettings settings;
    const std::vector<std::filesystem::path> files = {
        exeDir / "linvx.ini",
        exeDir / "global.ini",
        exeDir / "scripts" / "global.ini",
        exeDir / "plugins" / "global.ini",
        exeDir / "update" / "global.ini",
    };
    for (const auto& file : files) {
        readIniBool(file, "GlobalSets", "LoadPlugins", settings.loadPlugins);
        readIniBool(file, "GlobalSets", "LoadFromScriptsOnly", settings.loadFromScriptsOnly);
        readIniBool(file, "GlobalSets", "LoadRecursively", settings.loadRecursively);
        readIniBool(file, "GlobalSets", "DontLoadFromDllMain", settings.dontLoadFromDllMain);
        readIniBool(file, "GlobalSets", "DebugLog", settings.debugLog);
        readIniString(file, "GlobalSets", "LoadExtraPlugins", settings.loadExtraPlugins);
        readIniString(file, "GlobalSets", "LoadFromAPI", settings.loadFromApi);
        readIniString(file, "FileLoader", "OverloadFromFolder", settings.overloadFromFolder);
    }
    return settings;
}

std::vector<std::filesystem::path> chooseOverlayFolders(const std::string& configured,
                                                        const std::filesystem::path& exeDir) {
    for (const std::string& rawChoice : splitList(configured, '|')) {
        const bool hasLt = rawChoice.find('<') != std::string::npos;
        const bool hasGt = rawChoice.find('>') != std::string::npos;
        if (hasLt && hasGt) {
            continue;
        }
        std::vector<std::string> tokens = splitList(rawChoice, hasLt ? '<' : '>');
        if (hasLt) {
            std::reverse(tokens.begin(), tokens.end());
        }
        std::vector<std::filesystem::path> roots;
        for (const std::string& token : tokens) {
            const std::filesystem::path configuredPath(normalizeConfigPath(token));
            std::filesystem::path root = configuredPath.is_absolute()
                                             ? configuredPath
                                             : exeDir / configuredPath;
            std::error_code ec;
            if (!std::filesystem::is_directory(root, ec)) {
                continue;
            }
            root = std::filesystem::absolute(root, ec).lexically_normal();
            roots.push_back(root);
        }
        if (!roots.empty()) {
            return roots;
        }
    }
    return {};
}

bool hasEarlyResource(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize <= 0 || fileSize > (256LL << 20)) {
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::vector<unsigned char> data(static_cast<std::size_t>(fileSize));
    if (!file.read(reinterpret_cast<char*>(data.data()), fileSize)) {
        return false;
    }
    const auto u16 = [&](std::size_t off) -> std::uint16_t {
        if (off + 2 > data.size()) return 0;
        return static_cast<std::uint16_t>(data[off] | (data[off + 1] << 8));
    };
    const auto u32 = [&](std::size_t off) -> std::uint32_t {
        if (off + 4 > data.size()) return 0;
        return static_cast<std::uint32_t>(data[off]) |
               (static_cast<std::uint32_t>(data[off + 1]) << 8) |
               (static_cast<std::uint32_t>(data[off + 2]) << 16) |
               (static_cast<std::uint32_t>(data[off + 3]) << 24);
    };
    if (data.size() < 0x40 || data[0] != 'M' || data[1] != 'Z') {
        return false;
    }
    const std::size_t pe = u32(0x3c);
    if (pe + 24 > data.size() || data[pe] != 'P' || data[pe + 1] != 'E' ||
        data[pe + 2] != 0 || data[pe + 3] != 0) {
        return false;
    }
    const std::uint16_t numberOfSections = u16(pe + 6);
    const std::uint16_t optionalSize = u16(pe + 20);
    const std::size_t opt = pe + 24;
    if (opt + 96 > data.size() || u16(opt) != 0x10b) {
        return false;
    }
    const std::uint32_t resourceRva = u32(opt + 96 + 2 * 8);
    if (resourceRva == 0) {
        return false;
    }
    std::vector<std::pair<std::uint32_t, std::size_t>> sectionMap;
    std::size_t sec = opt + optionalSize;
    for (std::uint16_t i = 0; i < numberOfSections; ++i, sec += 40) {
        if (sec + 40 > data.size()) {
            return false;
        }
        const std::uint32_t virtualSize = u32(sec + 8);
        const std::uint32_t virtualAddress = u32(sec + 12);
        const std::uint32_t rawSize = u32(sec + 16);
        const std::uint32_t rawOffset = u32(sec + 20);
        const std::uint32_t span = std::max(virtualSize, rawSize);
        if (resourceRva >= virtualAddress && resourceRva < virtualAddress + span) {
            const std::uint64_t off = static_cast<std::uint64_t>(rawOffset) +
                                      (resourceRva - virtualAddress);
            if (off >= data.size()) {
                return false;
            }
            sectionMap.emplace_back(0, static_cast<std::size_t>(off));
        }
    }
    if (sectionMap.empty()) {
        return false;
    }
    const std::size_t resBase = sectionMap.front().second;
    constexpr wchar_t kMarker[] = L"UAL_EARLY";
    const auto matchesMarker = [&](std::uint32_t stringOffset) -> bool {
        const std::size_t pos = resBase + stringOffset;
        if (pos + 2 > data.size()) {
            return false;
        }
        const std::uint16_t chars = u16(pos);
        if (chars != 9 || pos + 2 + chars * 2 > data.size()) {
            return false;
        }
        for (std::uint32_t i = 0; i < chars; ++i) {
            const std::uint16_t ch = u16(pos + 2 + i * 2);
            if (ch != static_cast<std::uint16_t>(kMarker[i])) {
                return false;
            }
        }
        return true;
    };
    const auto scanDirectory = [&](auto&& self, std::size_t dirOffset,
                                   int depth) -> bool {
        if (depth > 4 || dirOffset + 16 > data.size()) {
            return false;
        }
        const std::uint16_t named = u16(dirOffset + 12);
        const std::uint16_t ids = u16(dirOffset + 14);
        const std::size_t entryBase = dirOffset + 16;
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(named) + ids; ++i) {
            const std::size_t entry = entryBase + static_cast<std::size_t>(i) * 8;
            if (entry + 8 > data.size()) {
                return false;
            }
            const std::uint32_t nameField = u32(entry);
            const std::uint32_t dataField = u32(entry + 4);
            if ((nameField & 0x80000000u) != 0 && matchesMarker(nameField & 0x7fffffffu)) {
                return true;
            }
            if ((dataField & 0x80000000u) != 0) {
                const std::size_t child = resBase + (dataField & 0x7fffffffu);
                if (self(self, child, depth + 1)) {
                    return true;
                }
            }
        }
        return false;
    };
    return scanDirectory(scanDirectory, resBase, 0);
}

void logLine(const std::string& text) {
    if (!g_settings.debugLog || g_logPath.empty()) {
        return;
    }
    std::ofstream log(g_logPath, std::ios::app);
    if (log) {
        log << text << '\n';
    }
}

void addPluginFile(std::vector<PluginEntry>& plugins, std::unordered_set<std::string>& seen,
                   const std::filesystem::path& path, const std::filesystem::path& cwd,
                   bool allowEarly, bool requireAsiExtension) {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    if (requireAsiExtension) {
        if (!std::filesystem::is_regular_file(path, ec) ||
            lowerAscii(path.extension().string()) != ".asi") {
            return;
        }
    }
    const std::filesystem::path absolutePath =
        std::filesystem::absolute(path, ec).lexically_normal();
    const std::filesystem::path canonical =
        std::filesystem::weakly_canonical(absolutePath, ec);
    const std::filesystem::path keyPath = ec ? absolutePath : canonical;
    const std::string key = keyPath.string();
    if (!seen.insert(key).second) {
        return;
    }
    PluginEntry entry;
    entry.path = keyPath;
    entry.cwd = std::filesystem::absolute(cwd, ec).lexically_normal();
    entry.early = allowEarly && hasEarlyResource(entry.path);
    plugins.push_back(std::move(entry));
}

void collectDirectory(const std::filesystem::path& directory, bool recursive, bool allowEarly,
                      std::vector<PluginEntry>& plugins, std::unordered_set<std::string>& seen) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        return;
    }
    std::vector<std::filesystem::path> subdirs;
    std::vector<std::filesystem::path> files;
    std::filesystem::directory_iterator it(
        directory, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::directory_iterator end;
    while (!ec && it != end) {
        std::error_code entryEc;
        if (it->is_directory(entryEc)) {
            subdirs.push_back(it->path());
        } else if (it->is_regular_file(entryEc) &&
                   lowerAscii(it->path().extension().string()) == ".asi") {
            files.push_back(it->path());
        }
        it.increment(ec);
    }
    const auto lessPath = [](const std::filesystem::path& a, const std::filesystem::path& b) {
        const std::string an = lowerAscii(a.filename().string());
        const std::string bn = lowerAscii(b.filename().string());
        return an != bn ? an < bn : a.string() < b.string();
    };
    std::sort(subdirs.begin(), subdirs.end(), lessPath);
    std::sort(files.begin(), files.end(), lessPath);
    if (recursive) {
        for (const auto& subdir : subdirs) {
            std::error_code dirEc;
            std::vector<std::filesystem::path> subFiles;
            std::filesystem::directory_iterator subIt(
                subdir, std::filesystem::directory_options::skip_permission_denied, dirEc);
            while (!dirEc && subIt != end) {
                std::error_code entryEc;
                if (subIt->is_regular_file(entryEc) &&
                    lowerAscii(subIt->path().extension().string()) == ".asi") {
                    subFiles.push_back(subIt->path());
                }
                subIt.increment(dirEc);
            }
            std::sort(subFiles.begin(), subFiles.end(), lessPath);
            for (const auto& file : subFiles) {
                addPluginFile(plugins, seen, file, subdir, allowEarly, false);
            }
        }
    }
    for (const auto& file : files) {
        addPluginFile(plugins, seen, file, directory, allowEarly, false);
    }
}

void discoverPlugins(const std::filesystem::path& exeDir,
                     const std::vector<std::filesystem::path>& overlayRoots,
                     const std::vector<std::filesystem::path>& extraDirs) {
    std::unordered_set<std::string> seen;
    for (const std::string& item : splitList(g_settings.loadExtraPlugins, '|')) {
        const std::filesystem::path configured(normalizeConfigPath(item));
        const std::filesystem::path path =
            configured.is_absolute() ? configured : exeDir / configured;
        addPluginFile(g_plugins, seen, path, exeDir, true, false);
    }
    if (!g_settings.loadFromScriptsOnly) {
        collectDirectory(exeDir, g_settings.loadRecursively, true, g_plugins, seen);
    }
    collectDirectory(exeDir / "scripts", g_settings.loadRecursively, true, g_plugins, seen);
    collectDirectory(exeDir / "plugins", g_settings.loadRecursively, true, g_plugins, seen);
    for (const auto& root : overlayRoots) {
        collectDirectory(root, g_settings.loadRecursively, false, g_plugins, seen);
    }
    for (const auto& dir : extraDirs) {
        collectDirectory(dir, g_settings.loadRecursively, true, g_plugins, seen);
    }
}

const LoadedImage* findImageForAddress(const Loader& loader, std::uint32_t address) {
    for (const auto& image : loader.images()) {
        const auto base = reinterpret_cast<std::uintptr_t>(image->base);
        if (address >= base && address < base + image->info.sizeOfImage) {
            return image.get();
        }
    }
    return nullptr;
}

void initializePlugin(const LoadedImage* image, const PluginEntry& entry) {
    if (image == nullptr) {
        return;
    }
    {
        std::lock_guard lock(g_mu);
        if (!g_initializedModules.insert(image).second) {
            return;
        }
    }
    ImportFunction wanted;
    wanted.name = std::string("InitializeASI");
    if (const ExportFunction* found = image->findExport(wanted); found != nullptr && found->rva != 0) {
        void* proc = image->atRva(found->rva);
        (void)callTitleStdcall(proc, nullptr, 0);
        logLine("ASI initialized " + entry.path.filename().string());
        std::printf("linvx: ASI initialized %s\n", entry.path.filename().string().c_str());
        std::fflush(stdout);
    }
}

const LoadedImage* loadPlugin(const PluginEntry& entry, bool initialize) {
    if (g_loader == nullptr) {
        return nullptr;
    }
    std::error_code cwdEc;
    const std::filesystem::path previousDir = std::filesystem::current_path(cwdEc);
    if (!entry.cwd.empty()) {
        std::error_code ec;
        std::filesystem::current_path(entry.cwd, ec);
    }
    auto loaded = g_loader->load(entry.path);
    if (!loaded) {
        std::fprintf(stderr, "linvx: ASI %s: %s\n", entry.path.string().c_str(),
                     loaded.error().c_str());
        logLine("ASI load failed " + entry.path.string() + ": " + loaded.error());
        if (!cwdEc) {
            std::error_code ec;
            std::filesystem::current_path(previousDir, ec);
        }
        return nullptr;
    }
    if (!entry.cwd.empty()) {
        std::error_code ec;
        std::filesystem::current_path(entry.cwd, ec);
    }
    const LoadedImage* image = *loaded;
    if (initialize) {
        initializePlugin(image, entry);
    }
    if (!cwdEc) {
        std::error_code ec;
        std::filesystem::current_path(previousDir, ec);
    }
    bool firstLoad = false;
    {
        std::lock_guard lock(g_mu);
        firstLoad = g_loadedModules.insert(image).second;
    }
    if (firstLoad) {
        logLine(std::string(initialize ? "ASI loaded " : "ASI early loaded ") +
                entry.path.filename().string());
        std::printf("linvx: ASI loaded %s\n", entry.path.filename().string().c_str());
        std::fflush(stdout);
    }
    return image;
}

void loadEarlyPlugins() {
    if (g_plugins.empty()) {
        return;
    }
    g_busy.store(true, std::memory_order_release);
    for (const PluginEntry& entry : g_plugins) {
        if (!entry.early) {
            continue;
        }
        if (const LoadedImage* image = loadPlugin(entry, false)) {
            std::lock_guard lock(g_mu);
            g_earlyModules.insert(image);
        }
    }
    g_busy.store(false, std::memory_order_release);
}

void loadNormalPlugins() {
    g_busy.store(true, std::memory_order_release);
    for (const PluginEntry& entry : g_plugins) {
        loadPlugin(entry, true);
    }
    g_busy.store(false, std::memory_order_release);
}

bool apiMatchesTrigger(const char* apiName) {
    const std::string api = lowerAscii(apiName == nullptr ? "" : apiName);
    if (!g_settings.loadFromApi.empty()) {
        std::string configured = lowerAscii(trimAscii(g_settings.loadFromApi));
        const std::size_t dot = configured.find('.');
        if (dot != std::string::npos) {
            configured = configured.substr(dot + 1);
        }
        return api == configured;
    }
    static constexpr const char* kTriggers[] = {
        "getstartupinfoa",
        "getstartupinfow",
        "getmodulehandlea",
        "getmodulehandlew",
        "getprocaddress",
        "createeventa",
        "createeventw",
        "getsysteminfo",
        "sleep",
        "getsystemtimeasfiletime",
        "getcurrentprocessid",
        "getcommandlinea",
        "getcommandlinew",
        "createfilea",
        "createfilew",
        "getfileattributesa",
        "getfileattributesw",
        "getfileattributesexw",
        "findfirstfilea",
        "findfirstfilew",
        "findfirstfileexw",
    };
    for (const char* trigger : kTriggers) {
        if (api == trigger) {
            return true;
        }
    }
    return false;
}

bool callerMatches(const char* apiName, std::uint32_t returnAddress) {
    if (g_loader == nullptr || g_loader->images().empty()) {
        return false;
    }
    const LoadedImage* image = findImageForAddress(*g_loader, returnAddress);
    if (image == nullptr) {
        return false;
    }
    const LoadedImage* mainImage = g_loader->images().front().get();
    if (!g_settings.loadFromApi.empty()) {
        std::string configured = lowerAscii(trimAscii(g_settings.loadFromApi));
        const std::size_t dot = configured.find('.');
        std::string moduleName;
        if (dot != std::string::npos) {
            moduleName = configured.substr(0, dot);
        }
        if (moduleName.empty()) {
            return image == mainImage;
        }
        if (moduleName.find('.') == std::string::npos) {
            moduleName += ".dll";
        }
        return lowerAscii(image->path.filename().string()) == moduleName;
    }
    (void)apiName;
    if (image == mainImage) {
        return true;
    }
    {
        std::lock_guard lock(g_mu);
        if (g_earlyModules.contains(image)) {
            return false;
        }
    }
    std::error_code ec;
    const std::filesystem::path imageDir =
        std::filesystem::weakly_canonical(image->path.parent_path(), ec);
    if (!ec && imageDir == g_exeDirCanonical) {
        return true;
    }
    const std::string fileName = lowerAscii(image->path.filename().string());
    return fileName == "unityplayer.dll" || fileName == "clr.dll" || fileName == "coreclr.dll";
}

} // namespace

void configureAsiLoader(Loader& loader, const std::filesystem::path& exePath, bool requested,
                        const std::vector<std::filesystem::path>& extraDirs) {
    std::lock_guard lock(g_mu);
    g_loader = &loader;
    std::error_code ec;
    g_exeDir = std::filesystem::absolute(exePath.parent_path(), ec).lexically_normal();
    const std::filesystem::path canonicalExe = std::filesystem::weakly_canonical(exePath, ec);
    g_exeDirCanonical = ec ? g_exeDir : canonicalExe.parent_path().lexically_normal();
    g_settings = loadSettings(g_exeDir);
    g_logPath = g_exeDir / "linvx.log";
    g_requested = requested;
    g_configured = true;
    g_earlyModules.clear();
    g_initializedModules.clear();
    g_loadedModules.clear();
    g_plugins.clear();

    const std::vector<std::filesystem::path> overlayRoots =
        chooseOverlayFolders(g_settings.overloadFromFolder, g_exeDir);
    setOverlayFolders(overlayRoots);
    logLine("configure: plugin_loading=" + std::string(requested && g_settings.loadPlugins ? "1" : "0") +
            " scripts_only=" + (g_settings.loadFromScriptsOnly ? "1" : "0") +
            " recursive=" + (g_settings.loadRecursively ? "1" : "0"));

    if (!requested || !g_settings.loadPlugins) {
        g_pluginState.store(2, std::memory_order_release);
        return;
    }
    discoverPlugins(g_exeDir, overlayRoots, extraDirs);
    logLine("plugins discovered: " + std::to_string(g_plugins.size()));
    g_pluginState.store(g_plugins.empty() ? 2 : 0, std::memory_order_release);
}

std::size_t asiPluginCount() {
    std::lock_guard lock(g_mu);
    return g_plugins.size();
}

void asiOnThreadReady() {
    if (!g_configured) {
        return;
    }
    if (!g_requested || !g_loader || !g_settings.loadPlugins || g_plugins.empty()) {
        g_pluginState.store(2, std::memory_order_release);
        return;
    }
    if (g_pluginState.load(std::memory_order_acquire) != 0) {
        return;
    }
    loadEarlyPlugins();
    if (g_settings.dontLoadFromDllMain) {
        return;
    }
    int expected = 0;
    if (g_pluginState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        loadNormalPlugins();
        g_pluginState.store(2, std::memory_order_release);
    }
}

void asiNotifyApiCall(const char* apiName) {
    if (!g_configured || !g_requested || !g_settings.loadPlugins || g_loader == nullptr) {
        return;
    }
    if (g_pluginState.load(std::memory_order_acquire) != 0 ||
        g_busy.load(std::memory_order_acquire)) {
        return;
    }
    if (!apiMatchesTrigger(apiName)) {
        return;
    }
    const std::uint32_t returnAddress = currentTitleReturnAddress();
    if (returnAddress == 0 || !callerMatches(apiName, returnAddress)) {
        return;
    }
    int expected = 0;
    if (!g_pluginState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        return;
    }
    const LoadedImage* caller =
        g_loader == nullptr ? nullptr : findImageForAddress(*g_loader, returnAddress);
    logLine("plugin trigger via " + std::string(apiName) + " from " +
            (caller != nullptr ? caller->path.filename().string() : std::string("unknown")));
    loadNormalPlugins();
    g_pluginState.store(2, std::memory_order_release);
}

} // namespace linvx::win32
