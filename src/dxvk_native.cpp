#include "linvx/win32.hpp"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <dlfcn.h>
#include <sys/mman.h>

namespace linvx::win32 {
namespace {

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string basenameLower(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    return lower(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string windowsStylePath(const std::filesystem::path& path) {
    std::string out = path.lexically_normal().generic_string();
    for (char& c : out) {
        if (c == '/') {
            c = '\\';
        }
    }
    if (!out.empty() && out[0] == '\\') {
        out.insert(0, "Z:");
    }
    return out;
}

std::filesystem::path exeDirectory() {
    std::error_code ec;
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !self.empty()) {
        return self.parent_path();
    }
    return std::filesystem::current_path(ec);
}

std::filesystem::path findLibraryFile(const std::string& fileName) {
    const Context* ctx = contextPtr();
    const bool sarek = ctx != nullptr && ctx->dxvkBackend == DxvkBackend::Sarek;
    const char* variantDir = sarek ? "dxvk-sarek" : "dxvk-native";

    std::vector<std::filesystem::path> roots;
    if (const char* env = std::getenv("LINVX_DXVK_DIR")) {
        roots.emplace_back(env);
    }
    const std::filesystem::path exeDir = exeDirectory();
    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    roots.push_back(exeDir / variantDir);
    roots.push_back(exeDir / "build" / variantDir);
    if (!cwd.empty()) {
        roots.push_back(cwd / "build" / variantDir);
        roots.push_back(cwd / variantDir);
    }
    const std::vector<std::filesystem::path> recursiveRoots = roots;
    roots.push_back(exeDir);

    for (const auto& root : roots) {
        const std::filesystem::path direct = root / "lib" / fileName;
        if (std::filesystem::exists(direct, ec)) {
            return direct;
        }
        const std::filesystem::path flat = root / fileName;
        if (std::filesystem::exists(flat, ec)) {
            return flat;
        }
    }
    // Bounded recursive search under the backend-specific roots only, so an
    // unavailable backend cannot silently fall back to the other variant.
    for (const auto& root : recursiveRoots) {
        if (!std::filesystem::is_directory(root, ec)) {
            continue;
        }
        auto it = std::filesystem::recursive_directory_iterator(
            root, std::filesystem::directory_options::skip_permission_denied, ec);
        const auto end = std::filesystem::recursive_directory_iterator{};
        for (; !ec && it != end; it.increment(ec)) {
            if (it.depth() > 5) {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file(ec) && it->path().filename() == fileName) {
                return it->path();
            }
        }
    }
    return {};
}

struct DxvkLibrary {
    void* handle = nullptr;
    bool attempted = false;
};

std::mutex g_mu;
std::unordered_map<std::string, DxvkLibrary> g_libraries;
std::unordered_map<void*, void*> g_trampolines;
unsigned char* g_arena = nullptr;
std::size_t g_arenaUsed = 0;
constexpr std::size_t kArenaSize = 4u * 1024 * 1024;

const char* libraryFileFor(const std::string& dllLower) {
    if (dllLower == "d3d9.dll") return "libdxvk_d3d9.so";
    if (dllLower == "d3d11.dll") return "libdxvk_d3d11.so";
    if (dllLower == "dxgi.dll") return "libdxvk_dxgi.so";
    return nullptr;
}

void* loadLibrary(const std::string& dllLower) {
    DxvkLibrary& slot = g_libraries[dllLower]; // caller holds g_mu
    if (slot.attempted) {
        return slot.handle;
    }
    slot.attempted = true;
    const char* fileName = libraryFileFor(dllLower);
    if (fileName == nullptr) {
        return nullptr;
    }
    const std::filesystem::path path = findLibraryFile(fileName);
    if (path.empty()) {
        const Context* ctx = contextPtr();
        const bool sarek = ctx != nullptr && ctx->dxvkBackend == DxvkBackend::Sarek;
        if (sarek) {
            std::fprintf(stderr, "linvx: DXVK-Sarek library %s not found (build it with scripts/build-dxvk-native.sh sarek)\n",
                         fileName);
        } else {
            std::fprintf(stderr, "linvx: DXVK-native library %s not found (build it with scripts/build-dxvk-native.sh upstream)\n",
                         fileName);
        }
        return nullptr;
    }
    // DXVK-native normally derives the application identity from
    // /proc/self/exe, which is the LInVx host binary rather than the loaded
    // PE. Pass the guest executable as a Windows-style path so built-in game
    // profiles, [<exe>] config sections, Vulkan app naming and shader-cache
    // identity all match the title.
    const Context* ctx = contextPtr();
    if (ctx != nullptr && !ctx->exePath.empty()) {
        const std::string exePath = windowsStylePath(ctx->exePath);
        if (!exePath.empty()) {
            ::setenv("LINVX_DXVK_EXE_PATH", exePath.c_str(), 1);
        }
    } else {
        ::unsetenv("LINVX_DXVK_EXE_PATH");
    }
    // Upstream DXVK Native requires an explicit WSI backend at runtime even
    // when only one WSI was compiled in. LInVx presents SDL2 windows as HWNDs.
    if (std::getenv("DXVK_WSI_DRIVER") == nullptr) {
        ::setenv("DXVK_WSI_DRIVER", "SDL2", 1);
    }
    if (ctx != nullptr && ctx->windowed) {
        ::setenv("LINVX_DXVK_WINDOWED", "1", 1);
    } else {
        ::unsetenv("LINVX_DXVK_WINDOWED");
    }
    // DXVK's SDL2 WSI queries SDL_Vulkan_LoadLibrary/GetInstanceExtensions
    // while creating the D3D9 instance, before the title creates its window.
    // SDL2-compat crashes if SDL video has not been initialized yet.
    ensureSdlVideo();
    slot.handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (slot.handle == nullptr) {
        std::fprintf(stderr, "linvx: dlopen(%s) failed: %s\n", path.c_str(), ::dlerror());
    }
    return slot.handle;
}

void* makeTailTrampoline(void* target) { // caller holds g_mu
    if (auto it = g_trampolines.find(target); it != g_trampolines.end()) {
        return it->second;
    }
    if (g_arena == nullptr) {
        void* mapped = ::mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED) {
            return target;
        }
        g_arena = static_cast<unsigned char*>(mapped);
    }
    if (g_arenaUsed + 16 > kArenaSize) {
        return target;
    }
    unsigned char* code = g_arena + g_arenaUsed;
    // mov $target,%eax ; jmp *%eax
    const std::uint32_t address = reinterpret_cast<std::uint32_t>(target);
    code[0] = 0xB8;
    for (int i = 0; i < 4; ++i) {
        code[1 + i] = static_cast<unsigned char>((address >> (8 * i)) & 0xff);
    }
    code[5] = 0xFF;
    code[6] = 0xE0;
    __builtin___clear_cache(code, code + 7);
    g_arenaUsed += 16;
    g_trampolines.emplace(target, code);
    return code;
}

} // namespace

void* resolveDxvkNative(std::string_view dll, const ImportFunction& function) {
    const std::string dllLower = basenameLower(dll);
    if (libraryFileFor(dllLower) == nullptr || !function.name) {
        return nullptr;
    }
    std::lock_guard lock(g_mu);
    void* handle = loadLibrary(dllLower);
    if (handle == nullptr) {
        return nullptr;
    }
    void* real = ::dlsym(handle, function.name->c_str());
    if (real == nullptr) {
        std::fprintf(stderr, "linvx: %s has no export %s in dxvk-native\n", dllLower.c_str(),
                     function.name->c_str());
        return nullptr;
    }
    return makeTailTrampoline(real);
}

} // namespace linvx::win32
