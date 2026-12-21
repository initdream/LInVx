#include "linvx/loader.hpp"
#include "linvx/win32.hpp" // TEB readiness and DllMain calls

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>

#include <sys/mman.h>
#include <unistd.h>

namespace linvx {
namespace {

constexpr std::size_t kPageSize = 4096;

[[nodiscard]] std::size_t alignUp(std::size_t value, std::size_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

[[nodiscard]] std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

[[nodiscard]] std::string errnoText(const char* what) {
    return std::format("{}: {}", what, std::strerror(errno));
}

[[nodiscard]] std::expected<std::vector<std::byte>, std::string> readFile(
    const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::unexpected(std::format("cannot open {}", path.string()));
    }
    std::vector<char> chars{std::istreambuf_iterator<char>(file),
                            std::istreambuf_iterator<char>()};
    if (file.bad()) {
        return std::unexpected(std::format("cannot read {}", path.string()));
    }
    std::vector<std::byte> bytes(chars.size());
    if (!chars.empty()) {
        std::memcpy(bytes.data(), chars.data(), chars.size());
    }
    return bytes;
}

void applyRelocations(LoadedImage& image) {
    const DataDirectory& dir = image.info.directories[kDirReloc];
    if (!dir.present() || image.delta == 0) {
        return;
    }
    std::uint32_t consumed = 0;
    while (consumed + 8 <= dir.size) {
        const std::uint32_t blockRva = dir.rva + consumed;
        auto* pageRva = reinterpret_cast<std::uint32_t*>(image.atRva(blockRva));
        auto* blockSize = reinterpret_cast<std::uint32_t*>(image.atRva(blockRva + 4));
        if (pageRva == nullptr || blockSize == nullptr || *blockSize < 8) {
            break;
        }
        const std::uint32_t entries = (*blockSize - 8) / 2;
        for (std::uint32_t i = 0; i < entries; ++i) {
            const auto entry =
                *reinterpret_cast<std::uint16_t*>(image.atRva(blockRva + 8 + i * 2));
            const std::uint16_t type = static_cast<std::uint16_t>(entry >> 12);
            const std::uint32_t offset = entry & 0x0fffu;
            if (type == 0) {
                continue; // IMAGE_REL_BASED_ABSOLUTE: padding
            }
            if (type != 3) { // IMAGE_REL_BASED_HIGHLOW is the only 32-bit type that stores
                ++image.relocationsUnsupported;
                continue;
            }
            auto* slot = reinterpret_cast<std::uint32_t*>(image.atRva(*pageRva + offset));
            if (slot != nullptr) {
                *slot = static_cast<std::uint32_t>(static_cast<std::int32_t>(*slot) + image.delta);
                ++image.relocationsApplied;
            } else {
                ++image.relocationsUnsupported;
            }
        }
        consumed += *blockSize;
    }
}

} // namespace

extern "C" std::uintptr_t linvx_unimplemented_stub() {
    // May be entered with FS = Windows TEB: no libc calls, no thread-locals.
    const auto retAddr = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    char buffer[72]{};
    int len = 0;
    const auto append = [&](const char* text) {
        for (const char* p = text; *p != '\0'; ++p) {
            buffer[len++] = *p;
        }
    };
    append("linvx: unimplemented import called ret=0x");
    for (int shift = 28; shift >= 0; shift -= 4) {
        const unsigned digit = static_cast<unsigned>((retAddr >> shift) & 0xfu);
        buffer[len++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + digit - 10);
    }
    buffer[len++] = '\n';
    int written = 0;
    __asm__ volatile("mov $4, %%eax\n\tmov $2, %%ebx\n\tint $0x80"
                     : "=a"(written)
                     : "c"(buffer), "d"(len)
                     : "memory", "cc");
    (void)written;
    return 0;
}

// --- named missing-import stubs ------------------------------------------------

namespace {

std::vector<std::string> g_missingNames;
std::mutex g_missingMu;
unsigned char* g_stubArena = nullptr;
std::size_t g_stubUsed = 0;
constexpr std::size_t kStubArenaSize = 64 * 1024;

} // namespace

extern "C" void linvx_missing_import(int index) {
    // FS may be the Windows TEB here: raw syscalls only.
    const std::string& name = g_missingNames[static_cast<std::size_t>(index)];
    char buffer[256]{};
    int len = 0;
    const auto append = [&](const char* text) {
        for (const char* p = text; *p != '\0' && len < static_cast<int>(sizeof(buffer)) - 2; ++p) {
            buffer[len++] = *p;
        }
    };
    append("linvx: missing import ");
    append(name.c_str());
    buffer[len++] = '\n';
    int written = 0;
    __asm__ volatile("mov $4, %%eax\n\tmov $2, %%ebx\n\tint $0x80"
                     : "=a"(written)
                     : "c"(buffer), "d"(len)
                     : "memory", "cc");
    (void)written;
    for (;;) {
        __asm__ volatile("mov $252, %%eax\n\txor %%ebx, %%ebx\n\tint $0x80" ::: "memory", "cc");
    }
}

void* makeMissingImportStub(const std::string& dll, const std::string& function) {
    std::lock_guard lock(g_missingMu);
    g_missingNames.push_back(dll + "!" + function);
    const int index = static_cast<int>(g_missingNames.size() - 1);
    if (g_stubArena == nullptr) {
        void* mapped = ::mmap(nullptr, kStubArenaSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED) {
            return reinterpret_cast<void*>(&linvx_unimplemented_stub);
        }
        g_stubArena = static_cast<unsigned char*>(mapped);
    }
    if (g_stubUsed + 16 > kStubArenaSize) {
        return reinterpret_cast<void*>(&linvx_unimplemented_stub);
    }
    unsigned char* code = g_stubArena + g_stubUsed;
    std::size_t pc = 0;
    code[pc++] = 0x68; // push $index
    for (int i = 0; i < 4; ++i) {
        code[pc++] = static_cast<unsigned char>((static_cast<std::uint32_t>(index) >> (8 * i)) & 0xff);
    }
    code[pc++] = 0xE8; // call linvx_missing_import
    const auto from = reinterpret_cast<std::uintptr_t>(code + pc + 4);
    const auto to = reinterpret_cast<std::uintptr_t>(&linvx_missing_import);
    for (int i = 0; i < 4; ++i) {
        code[pc++] = static_cast<unsigned char>(((to - from) >> (8 * i)) & 0xff);
    }
    __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code + pc));
    g_stubUsed += 16;
    return code;
}

LoadedImage::~LoadedImage() {
    if (base != nullptr) {
        ::munmap(base, alignUp(info.sizeOfImage, kPageSize));
    }
}

const ExportFunction* LoadedImage::findExport(const ImportFunction& fn) const {
    for (const ExportFunction& candidate : info.exports) {
        if (fn.byOrdinal()) {
            if (candidate.ordinal == *fn.ordinal) {
                return &candidate;
            }
        } else if (candidate.name && fn.name && *candidate.name == *fn.name) {
            return &candidate;
        }
    }
    return nullptr;
}

void Loader::lockLoader() {
    const auto me = std::this_thread::get_id();
    std::unique_lock lock(loaderMutex_);
    loaderCv_.wait(lock, [&] { return loaderOwner_ == std::thread::id{} || loaderOwner_ == me; });
    loaderOwner_ = me;
    ++loaderDepth_;
}

void Loader::unlockLoader() {
    std::lock_guard lock(loaderMutex_);
    if (loaderDepth_ == 0) {
        return;
    }
    if (--loaderDepth_ == 0) {
        loaderOwner_ = {};
        loaderCv_.notify_one();
    }
}

namespace {
class LoaderGuard {
  public:
    explicit LoaderGuard(Loader& loader) : loader_(loader) { loader_.lockLoader(); }
    ~LoaderGuard() { loader_.unlockLoader(); }
    LoaderGuard(const LoaderGuard&) = delete;
    LoaderGuard& operator=(const LoaderGuard&) = delete;
  private:
    Loader& loader_;
};

std::string normalizeDllName(std::string_view name) {
    std::string key(name);
    const std::size_t slash = key.find_last_of("/\\");
    if (slash != std::string::npos) {
        key.erase(0, slash + 1);
    }
    for (char& c : key) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (key.find('.') == std::string::npos && !key.empty()) {
        key += ".dll";
    }
    return key;
}
} // namespace

Loader::ExportResolution Loader::resolveExportFrom(const LoadedImage& image,
                                                    const ImportFunction& fn,
                                                    int depth) const {
    if (depth >= 32) {
        return {};
    }
    const ExportFunction* found = image.findExport(fn);
    if (found == nullptr) {
        return {};
    }
    if (found->rva != 0) {
        return {image.atRva(found->rva), true, false};
    }
    if (!found->forwarder || found->forwarder->empty()) {
        return {};
    }
    const std::string& forward = *found->forwarder;
    const std::size_t dot = forward.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= forward.size()) {
        return {};
    }
    const std::string targetDll = normalizeDllName(forward.substr(0, dot));
    const std::string targetSymbol = forward.substr(dot + 1);
    ImportFunction target;
    if (!targetSymbol.empty() && targetSymbol[0] == '#') {
        char* end = nullptr;
        const unsigned long ordinal = std::strtoul(targetSymbol.c_str() + 1, &end, 10);
        if (end == targetSymbol.c_str() + 1 || *end != '\0' || ordinal > 0xffffu) {
            return {};
        }
        target.ordinal = static_cast<std::uint16_t>(ordinal);
    } else {
        target.name = targetSymbol;
    }
    if (auto it = byDllName_.find(targetDll); it != byDllName_.end() && it->second != nullptr) {
        ExportResolution forwarded = resolveExportFrom(*it->second, target, depth + 1);
        if (forwarded.address != nullptr) {
            return forwarded;
        }
    }
    if (nativeResolver_) {
        if (void* address = nativeResolver_(targetDll, target); address != nullptr) {
            return {address, false, true};
        }
    }
    return {};
}

void Loader::runTlsCallbacks(const LoadedImage& image, std::uint32_t reason) const {
    if (win32::currentTeb() == nullptr || !image.info.tls) {
        return;
    }
    for (const std::uint32_t rva : image.info.tls->callbackRvas) {
        void* callback = image.atRva(rva);
        if (callback == nullptr) {
            continue;
        }
        std::uint32_t args[3] = {
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(image.base)),
            reason,
            0,
        };
        (void)win32::callTitleStdcall(callback, args, 3);
    }
}

std::expected<const LoadedImage*, std::string> Loader::load(const std::filesystem::path& path) {
    LoaderGuard guard(*this);
    const std::size_t imageCountBefore = images_.size();
    auto mainImage = loadOne(path);
    if (!mainImage) {
        return std::unexpected(mainImage.error());
    }
    // Repeated LoadLibrary calls on an already-loaded DLL have nothing new to
    // bind. Only the newly mapped images are bound and protected; existing
    // images must not have their protections toggled while title threads run.
    if (images_.size() == imageCountBefore) {
        return mainImage.value();
    }
    for (std::size_t i = imageCountBefore; i < images_.size(); ++i) {
        bindImage(*images_[i]);
    }
    for (std::size_t i = imageCountBefore; i < images_.size(); ++i) {
        protectImage(*images_[i]);
    }
    if (win32::currentTeb() != nullptr) {
        if (!runPendingDllMains()) {
            return std::unexpected("DLL initialization failed");
        }
    }
    return mainImage.value();
}

std::expected<LoadedImage*, std::string> Loader::loadOne(const std::filesystem::path& path) {
    std::error_code ec;
    const std::string canonical = std::filesystem::canonical(path, ec).string();
    if (ec || !loadingPaths_.insert(canonical).second) {
        // Already loaded (or being loaded): return the registered image.
        const std::string key = lower(path.filename().string());
        if (auto it = byDllName_.find(key); it != byDllName_.end()) {
            return it->second;
        }
        return std::unexpected(std::format("circular or duplicate load of {}", path.string()));
    }

    auto bytes = readFile(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto info = parsePe32(*bytes);
    if (!info) {
        return std::unexpected(std::format("{}: {}", path.string(), info.error()));
    }

    auto image = std::make_unique<LoadedImage>();
    image->path = path;
    image->info = std::move(*info);

    const std::size_t allocation = alignUp(image->info.sizeOfImage, kPageSize);
    void* preferred = reinterpret_cast<void*>(static_cast<std::uintptr_t>(image->info.imageBase));
    void* mapped = ::mmap(preferred, allocation, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapped == MAP_FAILED && preferred != nullptr) {
        mapped = ::mmap(nullptr, allocation, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (mapped == MAP_FAILED) {
        return std::unexpected(errnoText("mmap image"));
    }
    image->base = static_cast<std::byte*>(mapped);
    image->delta = static_cast<std::int32_t>(
        reinterpret_cast<std::uintptr_t>(mapped) -
        static_cast<std::uintptr_t>(image->info.imageBase));

    const std::size_t headerBytes = std::min<std::size_t>(image->info.sizeOfHeaders, bytes->size());
    std::memcpy(image->base, bytes->data(), headerBytes);
    for (const Section& section : image->info.sections) {
        if (section.sizeOfRawData == 0 || section.pointerToRawData >= bytes->size()) {
            continue;
        }
        const std::size_t available = bytes->size() - section.pointerToRawData;
        const std::size_t copy = std::min<std::size_t>(section.sizeOfRawData, available);
        std::memcpy(image->base + section.virtualAddress, bytes->data() + section.pointerToRawData,
                    copy);
    }
    applyRelocations(*image);

    LoadedImage* raw = image.get();
    const std::string key = lower(path.filename().string());
    byDllName_.try_emplace(key, raw);
    images_.push_back(std::move(image));
    win32::notifyModuleLoaded(*raw);
    // Sibling DLLs next to this image, recursively. Push this image after
    // its dependencies so pendingDllMains_ is in dependency-first order.
    const std::filesystem::path dir = path.parent_path();
    for (const ImportLibrary& lib : raw->info.imports) {
        if (byDllName_.contains(lower(lib.dll))) {
            continue;
        }
        const std::filesystem::path sibling = findSiblingDll(dir, lib.dll);
        if (sibling.empty()) {
            continue;
        }
        auto child = loadOne(sibling);
        if (!child) {
            std::fprintf(stderr, "linvx: warning: sibling %s failed to load: %s\n",
                         sibling.string().c_str(), child.error().c_str());
        }
    }
    if (raw->info.isDll && raw->info.entryPointRva != 0) {
        pendingDllMains_.push_back(raw);
    }
    return raw;
}

std::filesystem::path Loader::findSiblingDll(const std::filesystem::path& importerDir,
                                             std::string_view dll) const {
    const std::string want = lower(dll);
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(importerDir, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        if (lower(entry.path().filename().string()) == want) {
            return entry.path();
        }
    }
    return {};
}

void Loader::bindImage(LoadedImage& image) {
    BindReport& report = image.bind;
    for (const ImportLibrary& lib : image.info.imports) {
        const LoadedImage* sibling = nullptr;
        if (auto it = byDllName_.find(normalizeDllName(lib.dll));
            it != byDllName_.end()) {
            sibling = it->second;
        }
        const std::uint32_t slotBase = lib.firstThunkRva;
        for (std::size_t i = 0; i < lib.functions.size(); ++i) {
            const ImportFunction& fn = lib.functions[i];
            void* address = nullptr;
            bool native = false;
            if (sibling != nullptr) {
                ExportResolution resolved = resolveExportFrom(*sibling, fn, 0);
                address = resolved.address;
                native = resolved.byNative;
                if (address != nullptr) {
                    if (native) {
                        ++report.answeredByNative;
                    } else {
                        ++report.answeredByImage;
                    }
                }
            }
            if (address == nullptr && nativeResolver_) {
                address = nativeResolver_(lib.dll, fn);
                if (address != nullptr) {
                    ++report.answeredByNative;
                    native = true;
                }
            }
            if (address != nullptr && native && wrapNative_) {
                address = win32::makeNativeTrampoline(address);
            }
            if (address == nullptr) {
                const std::string name =
                    fn.name.value_or("#" + std::to_string(fn.ordinal.value_or(0)));
                address = makeMissingImportStub(lib.dll, name);
                ++report.stubbed;
                if ((sibling != nullptr || std::getenv("LINVX_REPORT_STUBS") != nullptr) &&
                    report.missingExports.size() < 64) {
                    report.missingExports.push_back(std::format("{}!{}", lib.dll, name));
                }
            }
            if (slotBase != 0) {
                auto* slot = reinterpret_cast<std::uintptr_t*>(
                    image.atRva(slotBase + static_cast<std::uint32_t>(i * 4)));
                if (slot != nullptr) {
                    *slot = reinterpret_cast<std::uintptr_t>(address);
                }
            }
        }
    }
}

void Loader::removeImage(LoadedImage* image) {
    if (image == nullptr) return;
    const std::string key = normalizeDllName(image->path.filename().string());
    if (auto it = byDllName_.find(key); it != byDllName_.end() && it->second == image) {
        byDllName_.erase(it);
    }
    attachOrder_.erase(std::remove(attachOrder_.begin(), attachOrder_.end(), image),
                       attachOrder_.end());
    pendingDllMains_.erase(std::remove(pendingDllMains_.begin(), pendingDllMains_.end(), image),
                           pendingDllMains_.end());
    win32::forgetModule(*image);
    images_.erase(std::remove_if(images_.begin(), images_.end(),
                                 [&](const std::unique_ptr<LoadedImage>& candidate) {
                                     return candidate.get() == image;
                                 }),
                  images_.end());
}

bool Loader::runPendingDllMains() {
    LoaderGuard guard(*this);
    if (win32::currentTeb() == nullptr) {
        return true;
    }
    std::vector<LoadedImage*> pending;
    pending.swap(pendingDllMains_);
    bool failed = false;
    LoadedImage* failedImage = nullptr;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        LoadedImage& image = *pending[i];
        if (image.dllMainDone) {
            continue;
        }
        if (std::getenv("LINVX_TRACE") != nullptr) {
            std::fprintf(stderr, "linvx: loader attach %s base=%p entry=%x\n",
                         image.path.filename().string().c_str(),
                         reinterpret_cast<void*>(image.base), image.info.entryPointRva);
        }
        runTlsCallbacks(image, 1 /*DLL_PROCESS_ATTACH*/);
        image.dllMainDone = true;
        if (image.info.entryPointRva != 0) {
            const std::uint32_t ok = win32::callDllMain(
                image.atRva(image.info.entryPointRva), image.base,
                1 /*DLL_PROCESS_ATTACH*/, nullptr);
            if (ok == 0) {
                failed = true;
                failedImage = &image;
                // Roll back the refused image and the not-yet-attached tail.
                std::vector<LoadedImage*> refused;
                for (std::size_t j = i; j < pending.size(); ++j) {
                    refused.push_back(pending[j]);
                }
                for (LoadedImage* victim : refused) {
                    removeImage(victim);
                }
                break;
            }
        }
        image.attached = true;
        attachOrder_.push_back(&image);
    }
    (void)failedImage;
    if (failed) {
        return false;
    }
    if (!mainProcessTlsDone_ && !images_.empty()) {
        LoadedImage& mainImage = *images_.front();
        if (!mainImage.info.isDll) {
            runTlsCallbacks(mainImage, 1 /*DLL_PROCESS_ATTACH*/);
            mainImage.attached = true;
            mainProcessTlsDone_ = true;
        }
    }
    return true;
}

void Loader::notifyThreadAttach() {
    LoaderGuard guard(*this);
    if (win32::currentTeb() == nullptr) return;
    const auto notify = [&](LoadedImage& image) {
        if (image.threadCallsDisabled) return;
        runTlsCallbacks(image, 2 /*DLL_THREAD_ATTACH*/);
        if (image.info.isDll && image.info.entryPointRva != 0 && image.dllMainDone) {
            (void)win32::callDllMain(image.atRva(image.info.entryPointRva), image.base,
                                     2 /*DLL_THREAD_ATTACH*/, nullptr);
        }
    };
    for (LoadedImage* image : attachOrder_) {
        if (image != nullptr && image->attached) notify(*image);
    }
    if (!images_.empty() && images_.front()->attached && !images_.front()->info.isDll) {
        runTlsCallbacks(*images_.front(), 2 /*DLL_THREAD_ATTACH*/);
    }
}

void Loader::notifyThreadDetach() {
    LoaderGuard guard(*this);
    if (win32::currentTeb() == nullptr) return;
    const auto notify = [&](LoadedImage& image) {
        if (image.threadCallsDisabled) return;
        runTlsCallbacks(image, 3 /*DLL_THREAD_DETACH*/);
        if (image.info.isDll && image.info.entryPointRva != 0 && image.dllMainDone) {
            (void)win32::callDllMain(image.atRva(image.info.entryPointRva), image.base,
                                     3 /*DLL_THREAD_DETACH*/, nullptr);
        }
    };
    for (auto it = attachOrder_.rbegin(); it != attachOrder_.rend(); ++it) {
        if (*it != nullptr && (*it)->attached) notify(**it);
    }
    if (!images_.empty() && images_.front()->attached && !images_.front()->info.isDll) {
        runTlsCallbacks(*images_.front(), 3 /*DLL_THREAD_DETACH*/);
    }
}

void* Loader::resolveExport(void* module, const ImportFunction& fn) {
    LoaderGuard guard(*this);
    LoadedImage* image = findImageByBase(module);
    if (image == nullptr) return nullptr;
    ExportResolution resolved = resolveExportFrom(*image, fn, 0);
    if (resolved.address != nullptr && resolved.byNative && wrapNative_) {
        return win32::makeNativeTrampoline(resolved.address);
    }
    return resolved.address;
}

bool Loader::disableThreadLibraryCalls(void* module) {
    LoaderGuard guard(*this);
    LoadedImage* image = findImageByBase(module);
    if (image == nullptr || image->info.tls.has_value()) {
        return false;
    }
    image->threadCallsDisabled = true;
    return true;
}

LoadedImage* Loader::findImageByBase(void* base) {
    for (const auto& image : images_) {
        if (image != nullptr && image->base == base) {
            return image.get();
        }
    }
    return nullptr;
}

LoadedImage* Loader::findImageByName(std::string_view name) {
    const std::string key = normalizeDllName(name);
    if (auto it = byDllName_.find(key); it != byDllName_.end()) {
        return it->second;
    }
    return nullptr;
}

void Loader::protectImage(const LoadedImage& image, bool writable) const {
    auto protect = [&](std::uintptr_t start, std::size_t length, int prot) {
        const std::uintptr_t page = start & ~std::uintptr_t{kPageSize - 1};
        const std::size_t size = alignUp(start - page + length, kPageSize);
        ::mprotect(reinterpret_cast<void*>(page), size, prot);
    };
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(image.base);
    protect(base, image.info.sizeOfHeaders,
            PROT_READ | (writable ? PROT_WRITE : 0));
    for (const Section& section : image.info.sections) {
        if (section.virtualSize == 0) {
            continue;
        }
        int prot = 0;
        if ((section.characteristics & 0x40000000u) != 0) {
            prot |= PROT_READ;
        }
        if (writable || (section.characteristics & 0x80000000u) != 0) {
            prot |= PROT_WRITE;
        }
        if ((section.characteristics & 0x20000000u) != 0) {
            prot |= PROT_EXEC;
        }
        if (prot == 0) {
            prot = PROT_READ;
        }
        protect(base + section.virtualAddress, section.virtualSize, prot);
    }
}

} // namespace linvx
