#include "linvx/win32.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

extern char** environ;

namespace linvx::win32 {
namespace {

Peb32* g_peb = nullptr;
std::once_flag g_processOnce;

struct TlsModule {
    const LoadedImage* image = nullptr;
    std::uint32_t index = 0;
    std::size_t templateSize = 0;
    std::size_t totalSize = 0;
    std::uint32_t templateRva = 0;
};
std::vector<TlsModule> g_tlsModules;
std::mutex g_tlsMu;

struct ThreadBlocks {
    void** slots = nullptr; // 1024-entry TLS pointer array owned by the Teb
    std::vector<std::uint8_t*> blocks;
};
std::unordered_map<Teb32*, ThreadBlocks> g_threadBlocks;

thread_local Teb32* g_currentTeb = nullptr;

struct LdrEntryHolder {
    LdrDataTableEntry32 entry{};
    std::u16string fullName;
    std::u16string baseName;
};

PebLdrData32* g_ldr = nullptr;
std::vector<std::unique_ptr<LdrEntryHolder>> g_ldrEntries;
std::unordered_set<void*> g_ldrBases;

std::u16string toWide(const std::string& text);

std::u16string toWindowsWide(std::string text) {
    for (char& c : text) {
        if (c == '/') {
            c = '\\';
        }
    }
    return toWide(text);
}

void linkTail(ListEntry32* head, ListEntry32* node) {
    node->flink = head;
    node->blink = head->blink;
    head->blink->flink = node;
    head->blink = node;
}

void addLdrEntry(void* base, void* entryPoint, std::uint32_t sizeOfImage,
                 const std::string& fullPath, const std::string& baseName, bool isMain,
                 bool inInitializationOrder, bool hasTls = false) {
    if (g_ldr == nullptr || base == nullptr || !g_ldrBases.insert(base).second) {
        return;
    }
    auto holder = std::make_unique<LdrEntryHolder>();
    holder->fullName = toWindowsWide(fullPath);
    holder->baseName = toWindowsWide(baseName);
    LdrDataTableEntry32& entry = holder->entry;
    entry.dllBase = base;
    entry.entryPoint = entryPoint;
    entry.sizeOfImage = sizeOfImage;
    entry.fullDllName.length =
        static_cast<std::uint16_t>(holder->fullName.size() * sizeof(char16_t));
    entry.fullDllName.maximumLength = static_cast<std::uint16_t>(
        (holder->fullName.size() + 1) * sizeof(char16_t));
    entry.fullDllName.buffer = reinterpret_cast<std::uint16_t*>(holder->fullName.data());
    entry.baseDllName.length =
        static_cast<std::uint16_t>(holder->baseName.size() * sizeof(char16_t));
    entry.baseDllName.maximumLength = static_cast<std::uint16_t>(
        (holder->baseName.size() + 1) * sizeof(char16_t));
    entry.baseDllName.buffer = reinterpret_cast<std::uint16_t*>(holder->baseName.data());
    entry.loadCount = isMain ? 0xffffu : 1u;
    entry.tlsIndex = hasTls ? 0xffffu : 0u;
    linkTail(&g_ldr->inLoadOrderModuleList, &entry.inLoadOrderLinks);
    linkTail(&g_ldr->inMemoryOrderModuleList, &entry.inMemoryOrderLinks);
    if (inInitializationOrder) {
        linkTail(&g_ldr->inInitializationOrderModuleList, &entry.inInitializationOrderLinks);
    } else {
        entry.inInitializationOrderLinks.flink = &entry.inInitializationOrderLinks;
        entry.inInitializationOrderLinks.blink = &entry.inInitializationOrderLinks;
    }
    // Internal links kept valid for code that walks/writes them.
    entry.hashLinks.flink = &entry.hashLinks;
    entry.hashLinks.blink = &entry.hashLinks;
    entry.forwarderLinks.flink = &entry.forwarderLinks;
    entry.forwarderLinks.blink = &entry.forwarderLinks;
    entry.serviceTagLinks.flink = &entry.serviceTagLinks;
    entry.serviceTagLinks.blink = &entry.serviceTagLinks;
    entry.staticLinks.flink = &entry.staticLinks;
    entry.staticLinks.blink = &entry.staticLinks;
    g_ldrEntries.push_back(std::move(holder));
}

// Process-lifetime storage for the parameter strings.
std::u16string g_commandWide, g_imageWide, g_currentDirWide, g_envWide, g_dllPathWide;

UnicodeString32 makeUnicode(const std::u16string& text) {
    UnicodeString32 out;
    out.length = static_cast<std::uint16_t>(text.size() * sizeof(char16_t));
    out.maximumLength = out.length;
    out.buffer = reinterpret_cast<std::uint16_t*>(const_cast<char16_t*>(text.data()));
    return out;
}

std::u16string toWide(const std::string& text) {
    std::u16string out;
    for (unsigned char c : text) {
        out.push_back(c);
    }
    return out;
}

std::uint8_t* allocateTlsBlock(const TlsModule& module) {
    auto* block = new std::uint8_t[std::max<std::size_t>(module.totalSize, 1)]();
    if (module.templateSize > 0 && module.image != nullptr) {
        const std::uint8_t* src = reinterpret_cast<const std::uint8_t*>(
            module.image->atRva(module.templateRva));
        if (src != nullptr) {
            std::memcpy(block, src, module.templateSize);
        }
    }
    return block;
}

bool registerTlsModuleLocked(const LoadedImage& image, bool existingThreads) {
    if (!image.info.tls) {
        return false;
    }
    for (const TlsModule& module : g_tlsModules) {
        if (module.image == &image) {
            return false;
        }
    }
    const TlsInfo& tls = *image.info.tls;
    const bool hasRaw =
        tls.startAddressOfRawData != 0 && tls.endAddressOfRawData > tls.startAddressOfRawData;
    if (!hasRaw && tls.sizeOfZeroFill == 0 && tls.callbackRvas.empty()) {
        return false;
    }
    constexpr std::size_t kSlots = 1024;
    if (g_tlsModules.size() >= kSlots) {
        return false;
    }
    TlsModule module;
    module.image = &image;
    module.index = static_cast<std::uint32_t>(g_tlsModules.size());
    module.templateSize = hasRaw ? (tls.endAddressOfRawData - tls.startAddressOfRawData) : 0;
    module.totalSize = module.templateSize + tls.sizeOfZeroFill;
    module.templateRva = hasRaw ? (tls.startAddressOfRawData - image.info.imageBase) : 0;
    // The loader writes the module's TLS index where the TLS directory
    // points (AddressOfIndex), exactly like the Windows loader.
    if (tls.addressOfIndex != 0) {
        const std::uint32_t indexRva = tls.addressOfIndex - image.info.imageBase;
        if (auto* slot = reinterpret_cast<std::uint32_t*>(image.atRva(indexRva))) {
            *slot = module.index;
        }
    }
    g_tlsModules.push_back(module);
    if (existingThreads) {
        // LoadLibrary can add a TLS-bearing DLL after threads already exist.
        // Give every live thread a block for the new slot before its DllMain
        // runs, so thread-local state reads valid template data.
        for (auto& entry : g_threadBlocks) {
            ThreadBlocks& blocks = entry.second;
            std::uint8_t* block = allocateTlsBlock(module);
            blocks.slots[module.index] = block;
            blocks.blocks.push_back(block);
        }
    }
    return true;
}

void buildTlsModules() {
    // Needs the loader context; called from initProcess after load.
    Context* ctx = contextPtr();
    if (ctx == nullptr || ctx->loader == nullptr) {
        return;
    }
    std::lock_guard lock(g_tlsMu);
    for (auto& imagePtr : ctx->loader->images()) {
        (void)registerTlsModuleLocked(*imagePtr, false);
    }
}

void allocateTlsBlocks(Teb32* teb) {
    constexpr std::size_t kSlots = 1024;
    auto* slots = new void*[kSlots]();
    ThreadBlocks blocks;
    blocks.slots = slots;
    std::lock_guard lock(g_tlsMu);
    for (const TlsModule& module : g_tlsModules) {
        std::uint8_t* block = allocateTlsBlock(module);
        slots[module.index] = block;
        blocks.blocks.push_back(block);
    }
    teb->threadLocalStoragePointer = slots;
    g_threadBlocks.emplace(teb, std::move(blocks));
}

void freeTlsBlocks(Teb32* teb) {
    ThreadBlocks blocks;
    {
        std::lock_guard lock(g_tlsMu);
        auto it = g_threadBlocks.find(teb);
        if (it == g_threadBlocks.end()) {
            return;
        }
        blocks = std::move(it->second);
        g_threadBlocks.erase(it);
    }
    for (std::uint8_t* block : blocks.blocks) {
        delete[] block;
    }
    delete[] blocks.slots;
}

} // namespace

Teb32* beginWinThreadWithStack(std::uintptr_t stackTop, std::uintptr_t stackLimit) {
    auto* teb = static_cast<Teb32*>(std::calloc(1, sizeof(Teb32)));
    if (teb == nullptr) {
        return nullptr;
    }
    teb->self = teb;
    teb->processEnvironmentBlock = g_peb;
    teb->clientId.uniqueProcess = static_cast<std::uint32_t>(::getpid());
    teb->clientId.uniqueThread = static_cast<std::uint32_t>(::syscall(SYS_gettid));
    if (stackTop != 0 && stackLimit != 0 && stackLimit < stackTop) {
        teb->stackBase = static_cast<std::uint32_t>(stackTop);
        teb->stackLimit = static_cast<std::uint32_t>(stackLimit);
    } else {
        // Best effort: report the host stack bounds (main host thread).
        pthread_attr_t attr{};
        if (::pthread_getattr_np(::pthread_self(), &attr) == 0) {
            void* addr = nullptr;
            std::size_t size = 0;
            if (::pthread_attr_getstack(&attr, &addr, &size) == 0 && addr != nullptr && size > 0) {
                teb->stackLimit = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(addr));
                teb->stackBase =
                    static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(addr) + size);
            }
            ::pthread_attr_destroy(&attr);
        }
    }
    allocateTlsBlocks(teb);
    registerThreadFs(teb);
    g_currentTeb = teb;
    return teb;
}

Teb32* beginWinThread() { return beginWinThreadWithStack(0, 0); }

TitleStack allocateTitleStack(std::size_t requestedBytes) {
    constexpr std::size_t kPage = 4096;
    constexpr std::size_t kMinimum = 1024 * 1024;
    const std::size_t usable =
        std::max(kMinimum, (requestedBytes + kPage - 1) / kPage * kPage);
    const std::size_t total = usable + kPage; // guard page at the bottom
    void* base = ::mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return {};
    }
    ::mprotect(base, kPage, PROT_NONE);
    TitleStack stack;
    stack.allocation = base;
    stack.allocationSize = total;
    stack.limit = static_cast<unsigned char*>(base) + kPage;
    stack.top = static_cast<unsigned char*>(base) + total;
    return stack;
}

void endWinThread(Teb32* teb) {
    if (teb == nullptr) {
        return;
    }
    // Run FLS callbacks while this thread still has its TEB/TLS state.
    runThreadFlsCleanup();
    if (g_currentTeb == teb) {
        g_currentTeb = nullptr;
    }
    freeTlsBlocks(teb);
    std::free(teb);
}

Teb32* currentTeb() { return g_currentTeb; }
Peb32* processEnvironmentBlock() { return g_peb; }

std::vector<std::pair<std::uint32_t, std::uint32_t>> snapshotThreadTlsWord70(
    std::uint32_t moduleIndex) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    std::lock_guard lock(g_tlsMu);
    out.reserve(g_threadBlocks.size());
    for (const auto& entry : g_threadBlocks) {
        const Teb32* teb = entry.first;
        std::uint32_t value = 0;
        if (teb->threadLocalStoragePointer != nullptr) {
            if (void* block = teb->threadLocalStoragePointer[moduleIndex]; block != nullptr) {
                std::memcpy(&value, static_cast<const std::uint8_t*>(block) + 0x70, sizeof(value));
            }
        }
        out.emplace_back(teb->clientId.uniqueThread, value);
    }
    std::sort(out.begin(), out.end());
    return out;
}

void initProcess() {
    std::call_once(g_processOnce, [] {
        // Make timer/sleep resolution match the console timer cadence used by
        // Windows titles; threads created later inherit this slack.
        (void)::prctl(PR_SET_TIMERSLACK, 50'000UL, 0, 0, 0);
        Context* ctx = contextPtr();

        auto* params = static_cast<UserProcessParameters32*>(std::calloc(1, sizeof(UserProcessParameters32)));
        g_commandWide = toWide(ctx != nullptr && !ctx->commandLine.empty()
                                   ? ctx->commandLine
                                   : (ctx != nullptr ? ctx->exePath.string() : std::string{}));
        const std::filesystem::path exePath =
            ctx != nullptr && ctx->loader != nullptr && !ctx->loader->images().empty()
                ? ctx->loader->images().front()->path
                : (ctx != nullptr ? ctx->exePath : std::filesystem::path{});
        g_imageWide = toWide(exePath.string());
        std::error_code ec;
        g_currentDirWide = toWide(std::filesystem::current_path(ec).string());
        g_dllPathWide = toWide(exePath.parent_path().string());
        for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
            const std::u16string item = toWide(*e);
            g_envWide += item;
            g_envWide.push_back(0);
        }
        g_envWide.push_back(0);

        params->currentDirectory.dosPath = makeUnicode(g_currentDirWide);
        params->dllPath = makeUnicode(g_dllPathWide);
        params->imagePathName = makeUnicode(g_imageWide);
        params->commandLine = makeUnicode(g_commandWide);
        params->environment = makeUnicode(g_envWide);
        params->length = static_cast<std::uint32_t>(sizeof(UserProcessParameters32));

        g_peb = new Peb32();
        if (g_peb != nullptr) {
            g_peb->processParameters = params;
            g_peb->processHeap = processHeapHandle();
            g_ldr = new PebLdrData32();
            g_ldr->length = sizeof(PebLdrData32);
            g_ldr->initialized = 1;
            for (ListEntry32* head : {&g_ldr->inLoadOrderModuleList,
                                      &g_ldr->inMemoryOrderModuleList,
                                      &g_ldr->inInitializationOrderModuleList}) {
                head->flink = head;
                head->blink = head;
            }
            g_peb->ldr = g_ldr;
            if (ctx != nullptr && ctx->loader != nullptr && !ctx->loader->images().empty()) {
                g_peb->imageBaseAddress = ctx->loader->images().front()->base;
            }
            // Fields past the structured prefix (offsets used by MSVC CRT).
            auto* bytes = reinterpret_cast<std::uint8_t*>(g_peb);
            *reinterpret_cast<std::uint32_t*>(bytes + 0xA4) = 6;    // OS major
            *reinterpret_cast<std::uint32_t*>(bytes + 0xA8) = 1;    // OS minor (Windows 7)
            *reinterpret_cast<std::uint16_t*>(bytes + 0xAC) = 7601; // build
            *reinterpret_cast<std::uint16_t*>(bytes + 0xAE) = 1;    // CSD version (SP1)
            *reinterpret_cast<std::uint32_t*>(bytes + 0xB0) = 2;    // VER_PLATFORM_WIN32_NT
        }

        // Populate the PEB loader lists: the main image first, then the core
        // system DLLs Windows always has mapped, then the remaining real
        // sibling DLLs loaded alongside the executable.
        if (ctx != nullptr && ctx->loader != nullptr && !ctx->loader->images().empty()) {
            const auto& images = ctx->loader->images();
            const LoadedImage& mainImage = *images.front();
            addLdrEntry(mainImage.base,
                        mainImage.info.entryPointRva != 0
                            ? mainImage.atRva(mainImage.info.entryPointRva)
                            : nullptr,
                        static_cast<std::uint32_t>(mainImage.info.sizeOfImage),
                        mainImage.path.string(), mainImage.path.filename().string(), true, false,
                        mainImage.info.tls.has_value());
        }
        for (std::string_view systemDll :
             {"ntdll.dll", "kernel32.dll", "kernelbase.dll", "user32.dll", "gdi32.dll",
              "advapi32.dll", "shell32.dll", "shlwapi.dll", "ole32.dll", "oleaut32.dll",
              "shfolder.dll"}) {
            void* base = moduleHandleFor(systemDll);
            addLdrEntry(base, nullptr, 0x100000, modulePathForHandle(base), std::string(systemDll), false,
                        true);
        }
        if (ctx != nullptr && ctx->loader != nullptr && ctx->loader->images().size() > 1) {
            const auto& images = ctx->loader->images();
            for (std::size_t i = 1; i < images.size(); ++i) {
                const LoadedImage& image = *images[i];
                addLdrEntry(image.base,
                            image.info.entryPointRva != 0
                                ? image.atRva(image.info.entryPointRva)
                                : nullptr,
                            static_cast<std::uint32_t>(image.info.sizeOfImage), image.path.string(),
                            image.path.filename().string(), false, true);
            }
        }

        buildTlsModules();
        seedInstallRegistry(std::filesystem::current_path().string());
        (void)beginWinThread(); // main thread TEB, current for native code
    });
}

void notifyModuleLoaded(const LoadedImage& image) {
    if (g_ldr == nullptr) {
        return;
    }
    Context* ctx = contextPtr();
    const bool isMain = ctx != nullptr && ctx->loader != nullptr &&
                        !ctx->loader->images().empty() &&
                        ctx->loader->images().front().get() == &image;
    addLdrEntry(image.base,
                image.info.entryPointRva != 0 ? image.atRva(image.info.entryPointRva) : nullptr,
                static_cast<std::uint32_t>(image.info.sizeOfImage), image.path.string(),
                image.path.filename().string(), isMain, !isMain,
                image.info.tls.has_value());
    std::lock_guard lock(g_tlsMu);
    (void)registerTlsModuleLocked(image, true);
}

void forgetModule(const LoadedImage& image) {
    if (g_ldr != nullptr) {
        auto unlink = [](ListEntry32* node) {
            if (node != nullptr && node->flink != nullptr && node->blink != nullptr &&
                node->flink != node) {
                node->blink->flink = node->flink;
                node->flink->blink = node->blink;
            }
            if (node != nullptr) {
                node->flink = node;
                node->blink = node;
            }
        };
        for (auto it = g_ldrEntries.begin(); it != g_ldrEntries.end(); ++it) {
            if ((*it)->entry.dllBase == image.base) {
                unlink(&(*it)->entry.inLoadOrderLinks);
                unlink(&(*it)->entry.inMemoryOrderLinks);
                unlink(&(*it)->entry.inInitializationOrderLinks);
                g_ldrBases.erase(image.base);
                g_ldrEntries.erase(it);
                break;
            }
        }
    }
    std::lock_guard lock(g_tlsMu);
    for (TlsModule& module : g_tlsModules) {
        if (module.image == &image) {
            module.image = nullptr;
            module.templateSize = 0;
            module.templateRva = 0;
        }
    }
}

} // namespace linvx::win32
