#include "linvx/loader.hpp"
#include "linvx/win32.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <pthread.h>
#include <string>
#include <thread>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

#include <sys/mman.h>

namespace {

std::string hex32(std::uint32_t value) {
    return std::format("{:#010x}", value);
}

void printReport(const linvx::LoadedImage& image) {
    const linvx::BindReport& bind = image.bind;
    std::cout << std::format("{}: base={} preferred={} delta={:+#x} relocs={} (unsupported {})\n",
                             image.path.filename().string(),
                             hex32(static_cast<std::uint32_t>(
                                 reinterpret_cast<std::uintptr_t>(image.base))),
                             hex32(image.info.imageBase), image.delta, image.relocationsApplied,
                             image.relocationsUnsupported);
    std::size_t totalImports = 0;
    for (const auto& lib : image.info.imports) {
        totalImports += lib.functions.size();
    }
    std::cout << std::format("  imports: {} functions from {} libraries\n", totalImports,
                             image.info.imports.size());
    std::cout << std::format("  bound: {} by image, {} by native, {} stubbed\n",
                             bind.answeredByImage, bind.answeredByNative, bind.stubbed);
    for (const std::string& missing : bind.missingExports) {
        std::cout << "  missing export: " << missing << "\n";
    }
    std::cout << "  entry: " << hex32(image.info.entryPointRva) << " (RVA)\n";
}

std::string lowerString(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}

void collectAsiDirectory(const std::filesystem::path& directory,
                         std::vector<std::filesystem::path>& plugins,
                         std::unordered_set<std::string>& seen) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        return;
    }
    std::vector<std::filesystem::path> found;
    std::filesystem::directory_iterator it(
        directory, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::directory_iterator end;
    while (!ec && it != end) {
        std::error_code entryEc;
        if (it->is_regular_file(entryEc) &&
            lowerString(it->path().extension().string()) == ".asi") {
            found.push_back(std::filesystem::absolute(it->path(), entryEc));
        }
        it.increment(ec);
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return lowerString(a.filename().string()) < lowerString(b.filename().string());
    });
    for (const auto& path : found) {
        std::error_code canonicalEc;
        const std::filesystem::path canonical =
            std::filesystem::weakly_canonical(path, canonicalEc);
        const std::string key = (canonicalEc ? path : canonical).string();
        if (seen.insert(key).second) {
            plugins.push_back(canonicalEc ? path : canonical);
        }
    }
}

std::vector<std::filesystem::path> discoverAsiPlugins(
    const std::filesystem::path& exeDir,
    const std::vector<std::filesystem::path>& extraDirs) {
    std::vector<std::filesystem::path> plugins;
    std::unordered_set<std::string> seen;
    collectAsiDirectory(exeDir, plugins, seen);
    collectAsiDirectory(exeDir / "scripts", plugins, seen);
    collectAsiDirectory(exeDir / "plugins", plugins, seen);
    collectAsiDirectory(exeDir / "update", plugins, seen);
    for (const auto& dir : extraDirs) {
        collectAsiDirectory(dir, plugins, seen);
    }
    return plugins;
}

void loadAsiPlugins(linvx::Loader& loader, const std::vector<std::filesystem::path>& plugins) {
    if (plugins.empty()) {
        return;
    }
    std::error_code cwdEc;
    const std::filesystem::path originalDir = std::filesystem::current_path(cwdEc);
    std::unordered_set<const linvx::LoadedImage*> initialized;
    for (const auto& plugin : plugins) {
        std::error_code dirEc;
        if (!plugin.parent_path().empty()) {
            std::filesystem::current_path(plugin.parent_path(), dirEc);
        }
        auto loaded = loader.load(plugin);
        if (!loaded) {
            std::fprintf(stderr, "linvx: ASI %s: %s\n", plugin.string().c_str(),
                         loaded.error().c_str());
            if (!cwdEc) {
                std::filesystem::current_path(originalDir, dirEc);
            }
            continue;
        }
        const linvx::LoadedImage* image = *loaded;
        printReport(*image);
        if (initialized.insert(image).second) {
            linvx::ImportFunction wanted;
            wanted.name = std::string("InitializeASI");
            if (const linvx::ExportFunction* found = image->findExport(wanted)) {
                void* proc = image->atRva(found->rva);
                (void)linvx::win32::callTitleStdcall(proc, nullptr, 0);
                std::cout << "linvx: ASI initialized " << plugin.filename().string() << "\n";
            }
        }
        std::cout.flush();
        if (!cwdEc) {
            std::filesystem::current_path(originalDir, dirEc);
        }
    }
    if (!cwdEc) {
        std::filesystem::current_path(originalDir, cwdEc);
    }
}

bool pageMappedForSignal(unsigned long addr) {
    unsigned long page = addr & ~4095UL;
    unsigned char vec = 0;
    long ret = 0;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(218), "b"(page), "c"(4096UL), "d"(&vec)
                     : "memory", "cc");
    return ret == 0;
}

#ifdef LINVX_FREEZE_DIAGNOSTICS
unsigned currentLinuxTidForSignal() {
    unsigned tid = 0;
    __asm__ volatile("int $0x80" : "=a"(tid) : "a"(224) : "memory", "cc");
    return tid;
}

void appendTextForSignal(char* buffer, int& len, int capacity, const char* text) {
    for (const char* p = text; *p != '\0' && len < capacity - 1; ++p) {
        buffer[len++] = *p;
    }
}

void appendHexForSignal(char* buffer, int& len, int capacity, unsigned long value, int digits) {
    static const char kHex[] = "0123456789abcdef";
    char out[16]{};
    for (int i = digits - 1; i >= 0; --i) {
        out[i] = kHex[value & 0xfUL];
        value >>= 4;
    }
    for (int i = 0; i < digits && len < capacity - 1; ++i) {
        buffer[len++] = out[i];
    }
}

// Non-fatal stack diagnostic: send SIGUSR1 to a thread to dump its registers
// and a window of its stack. May run with FS = Windows TEB, so stick to raw
// syscalls and stack buffers.
void dumpHandler(int, siginfo_t*, void* context) {
    if (context == nullptr) {
        return;
    }
    const auto* uctx = static_cast<ucontext_t*>(context);
    const unsigned tid = currentLinuxTidForSignal();
    const unsigned long eip = static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EIP]);
    const unsigned long esp = static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_ESP]);
    const unsigned long ebp = static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EBP]);
    char buffer[256]{};
    int len = 0;
    appendTextForSignal(buffer, len, sizeof(buffer), "linvx: dump tid=");
    appendHexForSignal(buffer, len, sizeof(buffer), tid, 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " eip=");
    appendHexForSignal(buffer, len, sizeof(buffer), eip, 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " esp=");
    appendHexForSignal(buffer, len, sizeof(buffer), esp, 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " ebp=");
    appendHexForSignal(buffer, len, sizeof(buffer), ebp, 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " eax=");
    appendHexForSignal(buffer, len, sizeof(buffer),
                       static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EAX]), 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " ecx=");
    appendHexForSignal(buffer, len, sizeof(buffer),
                       static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_ECX]), 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " edx=");
    appendHexForSignal(buffer, len, sizeof(buffer),
                       static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EDX]), 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " ebx=");
    appendHexForSignal(buffer, len, sizeof(buffer),
                       static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EBX]), 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " esi=");
    appendHexForSignal(buffer, len, sizeof(buffer),
                       static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_ESI]), 8);
    appendTextForSignal(buffer, len, sizeof(buffer), " edi=");
    appendHexForSignal(buffer, len, sizeof(buffer),
                       static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EDI]), 8);
    appendTextForSignal(buffer, len, sizeof(buffer), "\n");
    (void)::write(2, buffer, static_cast<std::size_t>(len));

    std::uint32_t guestReturns[16]{};
    const int guestReturnCount =
        linvx::win32::snapshotSavedFrames(tid, guestReturns, 16);
    for (int i = 0; i < guestReturnCount; ++i) {
        len = 0;
        appendTextForSignal(buffer, len, sizeof(buffer), "linvx: gret ");
        appendHexForSignal(buffer, len, sizeof(buffer), tid, 8);
        appendTextForSignal(buffer, len, sizeof(buffer), " ");
        appendHexForSignal(buffer, len, sizeof(buffer), static_cast<unsigned long>(i), 2);
        appendTextForSignal(buffer, len, sizeof(buffer), "=");
        appendHexForSignal(buffer, len, sizeof(buffer), guestReturns[i], 8);
        appendTextForSignal(buffer, len, sizeof(buffer), "\n");
        (void)::write(2, buffer, static_cast<std::size_t>(len));
    }

    unsigned signalPid = 7955u;
    __asm__ volatile("int $0x80" : "=a"(signalPid) : "a"(20) : "memory", "cc");
    if (signalPid == tid) {
        linvx::win32::HeldCritSection held[64]{};
        const int heldCount = linvx::win32::snapshotHeldCriticalSections(held, 64);
        int trackedCount = 0, overflowCount = 0;
        linvx::win32::getCriticalSectionRegistryStats(&trackedCount, &overflowCount);
        len = 0;
        appendTextForSignal(buffer, len, sizeof(buffer), "linvx: critreg tracked=");
        appendHexForSignal(buffer, len, sizeof(buffer), static_cast<unsigned long>(trackedCount), 8);
        appendTextForSignal(buffer, len, sizeof(buffer), " overflow=");
        appendHexForSignal(buffer, len, sizeof(buffer), static_cast<unsigned long>(overflowCount), 8);
        appendTextForSignal(buffer, len, sizeof(buffer), " held=");
        appendHexForSignal(buffer, len, sizeof(buffer), static_cast<unsigned long>(heldCount), 8);
        appendTextForSignal(buffer, len, sizeof(buffer), "\n");
        (void)::write(2, buffer, static_cast<std::size_t>(len));
        for (int i = 0; i < heldCount; ++i) {
            len = 0;
            appendTextForSignal(buffer, len, sizeof(buffer), "linvx: held cs=");
            appendHexForSignal(buffer, len, sizeof(buffer), held[i].cs, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " owner=");
            appendHexForSignal(buffer, len, sizeof(buffer), held[i].ownerTid, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " depth=");
            appendHexForSignal(buffer, len, sizeof(buffer), held[i].depth, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), "\n");
            (void)::write(2, buffer, static_cast<std::size_t>(len));
        }
        linvx::win32::CritSecDebugInfo debug[32]{};
        const int debugCount = linvx::win32::snapshotCritSecDebug(debug, 32);
        for (int i = 0; i < debugCount; ++i) {
            len = 0;
            appendTextForSignal(buffer, len, sizeof(buffer), "linvx: cstate cs=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].cs, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " state=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].state, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " lock=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].lock, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), " cnt=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].recursion, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), " mowner=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].mutexOwner, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " kind=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].kind, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), " ownerTid=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].ownerTid, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " depth=");
            appendHexForSignal(buffer, len, sizeof(buffer), debug[i].depth, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), "\n");
            (void)::write(2, buffer, static_cast<std::size_t>(len));
        }
        linvx::win32::CritEventInfo events[96]{};
        const int eventCount = linvx::win32::snapshotCritEvents(events, 96);
        for (int i = 0; i < eventCount; ++i) {
            len = 0;
            appendTextForSignal(buffer, len, sizeof(buffer), "linvx: cev seq=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].seq, 4);
            appendTextForSignal(buffer, len, sizeof(buffer), " op=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].op, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), " tid=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].tid, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " depth=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].depth, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), " lock=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].lock, 2);
            appendTextForSignal(buffer, len, sizeof(buffer), " owner=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].owner, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " state=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].state, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), " gret=");
            appendHexForSignal(buffer, len, sizeof(buffer), events[i].gret, 8);
            appendTextForSignal(buffer, len, sizeof(buffer), "\n");
            (void)::write(2, buffer, static_cast<std::size_t>(len));
        }
    }
    len = 0;

    // Dump 96 words (384 bytes) starting at ESP, in rows of 8 words. This
    // covers the native API frames plus the saved guest EBP/return addresses.
    const unsigned long base = esp & ~3UL;
    for (int row = 0; row < 12; ++row) {
        len = 0;
        appendTextForSignal(buffer, len, sizeof(buffer), "linvx: stk ");
        appendHexForSignal(buffer, len, sizeof(buffer), tid, 8);
        appendTextForSignal(buffer, len, sizeof(buffer), " +");
        appendHexForSignal(buffer, len, sizeof(buffer), static_cast<unsigned long>(row * 32), 2);
        appendTextForSignal(buffer, len, sizeof(buffer), ":");
        for (int col = 0; col < 8; ++col) {
            const int index = row * 8 + col;
            const unsigned long addr = base + static_cast<unsigned long>(index) * 4UL;
            unsigned value = 0;
            if (pageMappedForSignal(addr)) {
                value = *reinterpret_cast<volatile unsigned*>(addr);
            }
            appendTextForSignal(buffer, len, sizeof(buffer), " ");
            appendHexForSignal(buffer, len, sizeof(buffer), value, 8);
        }
        appendTextForSignal(buffer, len, sizeof(buffer), "\n");
        (void)::write(2, buffer, static_cast<std::size_t>(len));
    }
}

#endif // LINVX_FREEZE_DIAGNOSTICS

// Minimal async-signal-safe-ish diagnostic: may run on a faulting title
// thread (FS = Windows TEB), so only write(2) and stack buffers are used.
void faultHandler(int, siginfo_t* info, void* context) {
    char buffer[160]{};
    int len = 0;
    const auto append = [&](const char* text) {
        for (const char* p = text; *p != '\0' && len < static_cast<int>(sizeof(buffer)) - 1; ++p) {
            buffer[len++] = *p;
        }
    };
    const auto appendHex = [&](const char* label, unsigned long value) {
        append(label);
        char digits[16]{};
        int n = 0;
        if (value == 0) {
            digits[n++] = '0';
        }
        while (value != 0 && n < 16) {
            const unsigned digit = static_cast<unsigned>(value & 0xfUL);
            digits[n++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + digit - 10);
            value >>= 4;
        }
        while (n > 0 && len < static_cast<int>(sizeof(buffer)) - 1) {
            buffer[len++] = digits[--n];
        }
        buffer[len++] = '\n';
    };
    append("linvx: fault");
    if (info != nullptr) {
        appendHex(" addr=0x", reinterpret_cast<unsigned long>(info->si_addr));
    }
    if (context != nullptr) {
        const auto* uctx = static_cast<ucontext_t*>(context);
        appendHex(" eip=0x", static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EIP]));
        appendHex(" esp=0x", static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_ESP]));
        appendHex(" ebp=0x", static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EBP]));
    }
    (void)::write(2, buffer, static_cast<std::size_t>(len));
    // Dump the top of the faulting stack to expose the caller return address.
    const auto appendFixedHex = [&](unsigned long value) {
        static const char kHex[] = "0123456789abcdef";
        for (int shift = 28; shift >= 0; shift -= 4) {
            if (len < static_cast<int>(sizeof(buffer)) - 1) {
                buffer[len++] = kHex[(value >> shift) & 0xfUL];
            }
        }
    };
    auto pageMapped = [](unsigned long addr) { return pageMappedForSignal(addr); };
    if (context != nullptr) {
        const auto* uctx = static_cast<ucontext_t*>(context);
        const unsigned long sp = static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_ESP]);
        for (int row = 0; row < 4; ++row) {
            len = 0;
            append("  stk +");
            appendFixedHex(static_cast<unsigned long>(row * 32));
            append(":");
            for (int col = 0; col < 8; ++col) {
                const unsigned long addr = sp + static_cast<unsigned long>(row * 32 + col * 4);
                unsigned long value = 0;
                if (pageMapped(addr)) {
                    value = *reinterpret_cast<volatile unsigned long*>(addr);
                }
                append(" ");
                appendFixedHex(value);
            }
            buffer[len++] = '\n';
            (void)::write(2, buffer, static_cast<std::size_t>(len));
        }
    }
    // Walk the EBP chain if frames are readable (debug aid for stack overflows).
    if (context != nullptr) {
        const auto* uctx = static_cast<ucontext_t*>(context);
        unsigned long frame = static_cast<unsigned long>(uctx->uc_mcontext.gregs[REG_EBP]);
        for (int depth = 0; depth < 80 && frame > 0x1000; ++depth) {
            if (!pageMapped(frame) || !pageMapped(frame + 16)) {
                append("  chain unmapped at frame\n");
                appendHex("  0x", frame);
                (void)::write(2, buffer, static_cast<std::size_t>(len));
                break;
            }
            const unsigned long ret = *reinterpret_cast<unsigned long*>(frame + 4);
            const unsigned long next = *reinterpret_cast<unsigned long*>(frame);
            append("  frame ret=0x");
            // print ret and frame
            appendHex("", ret); // no label; just hex + newline
            append("    fp=0x");
            appendHex("", frame);
            (void)::write(2, buffer, static_cast<std::size_t>(len));
            len = 0;
            if (next <= frame || next - frame > 0x400000UL) {
                break;
            }
            frame = next;
        }
    }
    ::_exit(139);
}

// Installed before load() in execute mode so faults during DllMain (which
// runs inside load) still report instead of dying silently.
void installFaultHandler() {
    static unsigned char* altStack = nullptr;
    constexpr std::size_t kAltStackSize = 128 * 1024;
    if (altStack == nullptr) {
        altStack = static_cast<unsigned char*>(
            ::mmap(nullptr, kAltStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (altStack != MAP_FAILED) {
            stack_t stack{};
            stack.ss_sp = altStack;
            stack.ss_size = kAltStackSize;
            ::sigaltstack(&stack, nullptr);
        }
    }
    struct sigaction action {};
    action.sa_sigaction = faultHandler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    ::sigaction(SIGSEGV, &action, nullptr);
    ::sigaction(SIGABRT, &action, nullptr);
    ::sigaction(SIGBUS, &action, nullptr);
#ifdef LINVX_FREEZE_DIAGNOSTICS
    struct sigaction dumpAction {};
    dumpAction.sa_sigaction = dumpHandler;
    dumpAction.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&dumpAction.sa_mask);
    ::sigaction(SIGUSR1, &dumpAction, nullptr);
#endif
}

// Optional read-only spatial-audio diagnostics. Enabled with
// LINVX_SPATIAL_DIAG=/path/prefix; writes <prefix>.listeners.csv,
// <prefix>.sounds.csv and <prefix>.state.csv sampled at 10 Hz. This does not
// modify guest state and is inactive unless the environment variable is set.
struct SpatialMap {
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
};

std::vector<SpatialMap> g_spatialMaps;

void refreshSpatialMaps() {
    std::vector<SpatialMap> maps;
    std::ifstream in("/proc/self/maps");
    std::string line;
    while (std::getline(in, line)) {
        unsigned long long begin = 0, end = 0;
        char perms[8]{};
        if (std::sscanf(line.c_str(), "%llx-%llx %7s", &begin, &end, perms) == 3 &&
            perms[0] == 'r') {
            maps.push_back({static_cast<std::uintptr_t>(begin), static_cast<std::uintptr_t>(end)});
        }
    }
    std::sort(maps.begin(), maps.end(), [](const SpatialMap& a, const SpatialMap& b) {
        return a.begin < b.begin;
    });
    g_spatialMaps = std::move(maps);
}

bool spatialReadable(std::uintptr_t addr, std::size_t size) {
    if (addr == 0 || size == 0 || addr + size < addr) return false;
    const std::uintptr_t end = addr + size;
    auto it = std::lower_bound(g_spatialMaps.begin(), g_spatialMaps.end(), addr,
                               [](const SpatialMap& m, std::uintptr_t a) { return m.end <= a; });
    return it != g_spatialMaps.end() && it->begin <= addr && end <= it->end;
}

template <typename T>
bool readGuest(std::uintptr_t addr, T& value) {
    if (!spatialReadable(addr, sizeof(T))) return false;
    std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(T));
    return true;
}

bool readU8(std::uintptr_t addr, std::uint8_t& v) { return readGuest(addr, v); }
bool readU16(std::uintptr_t addr, std::uint16_t& v) { return readGuest(addr, v); }
bool readU32(std::uintptr_t addr, std::uint32_t& v) { return readGuest(addr, v); }
bool readF32(std::uintptr_t addr, float& v) { return readGuest(addr, v); }

void runSpatialDiagnostics(const std::string& prefix) {
    std::string listenerPath = prefix + ".listeners.csv";
    std::string soundPath = prefix + ".sounds.csv";
    std::string statePath = prefix + ".state.csv";
    FILE* lf = std::fopen(listenerPath.c_str(), "w");
    FILE* sf = std::fopen(soundPath.c_str(), "w");
    FILE* tf = std::fopen(statePath.c_str(), "w");
    if (lf == nullptr || sf == nullptr || tf == nullptr) {
        std::fprintf(stderr, "linvx: spatial diag: cannot open %s\n", prefix.c_str());
        if (lf != nullptr) std::fclose(lf);
        if (sf != nullptr) std::fclose(sf);
        if (tf != nullptr) std::fclose(tf);
        return;
    }
    std::fprintf(lf, "t_ms,bank,slot,weight,px,py,pz,r0x,r0y,r0z,r1x,r1y,r1z,r2x,r2y,r2z\n");
    std::fprintf(sf,
                 "t_ms,bank,idx,state,type,id,flags,gain,state2,near,far,voice,render_slot,"
                 "child0,child1,child2,child3,posx,posy,posz,g0,g4,g8,gc,w10,w12,f14,w18,"
                 "b1d,b1e,b1f,voice_e7,voice_e8,rs_gain,rs_w10,rs_w12,rs_w18,rs_w1a,rs_c1c,rs_c20,own_bank\n");
    std::fprintf(tf,
                 "t_ms,ring_idx,f1fe,f1ff,e429,e42a,fceb72,win_active,f201,f202,tls70\n");
    std::fflush(lf);
    std::fflush(sf);
    std::fflush(tf);

    using Clock = std::chrono::steady_clock;
    auto nextMaps = Clock::now();
    auto nextSample = Clock::now();
    const auto start = Clock::now();
    while (true) {
        const auto now = Clock::now();
        if (now >= nextMaps) {
            refreshSpatialMaps();
            nextMaps = now + std::chrono::milliseconds(250);
        }
        if (now < nextSample) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        nextSample = now + std::chrono::milliseconds(100);
        const double tMs = std::chrono::duration<double, std::milli>(now - start).count();

        {
            std::uint32_t ringIdx = 0, f1fe = 0, f1ff = 0, e429 = 0, e42a = 0;
            std::uint32_t fceb72 = 0, winActive = 0, f201 = 0, f202 = 0;
            readU32(0x104c344u, ringIdx);
            readU8(0x104f1feu, reinterpret_cast<std::uint8_t&>(f1fe));
            readU8(0x104f1ffu, reinterpret_cast<std::uint8_t&>(f1ff));
            readU8(0x116e429u, reinterpret_cast<std::uint8_t&>(e429));
            readU8(0x116e42au, reinterpret_cast<std::uint8_t&>(e42a));
            readU8(0x00fceb72u, reinterpret_cast<std::uint8_t&>(fceb72));
            readU8(0x018216b0u, reinterpret_cast<std::uint8_t&>(winActive));
            readU8(0x104f201u, reinterpret_cast<std::uint8_t&>(f201));
            readU8(0x104f202u, reinterpret_cast<std::uint8_t&>(f202));
            std::uint32_t tlsIndex = 0;
            readU32(0x169cd8cu, tlsIndex);
            std::string tls;
            if (tlsIndex < 1024) {
                for (const auto& [tid, value] : linvx::win32::snapshotThreadTlsWord70(tlsIndex)) {
                    if (!tls.empty()) tls += ';';
                    tls += std::to_string(tid) + ":" + std::to_string(value);
                }
            }
            std::fprintf(tf, "%.1f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s\n",
                         tMs, ringIdx, f1fe, f1ff, e429, e42a, fceb72, winActive,
                         f201, f202, tls.c_str());
            std::fflush(tf);
        }

        // Listener banks: A=0, B=1, C=2, D=3. Each bank has 20 0x40-byte
        // matrices; position is at matrix+0x30. Active weights at 0x104c1c0.
        for (unsigned bank = 0; bank < 4; ++bank) {
            const std::uintptr_t bankBase = 0x104ac40u + bank * 0x500u;
            for (unsigned slot = 0; slot < 20; ++slot) {
                const std::uintptr_t m = bankBase + slot * 0x40u;
                float weight = 0.0f, px = 0.0f, py = 0.0f, pz = 0.0f;
                float r0[3]{}, r1[3]{}, r2[3]{};
                if (!readF32(0x104c1c0u + slot * 4u, weight)) continue;
                bool ok = true;
                ok &= readF32(m + 0x30, px);
                ok &= readF32(m + 0x34, py);
                ok &= readF32(m + 0x38, pz);
                for (unsigned i = 0; i < 3; ++i) {
                    ok &= readF32(m + i * 4u, r0[i]);
                    ok &= readF32(m + 0x10u + i * 4u, r1[i]);
                    ok &= readF32(m + 0x20u + i * 4u, r2[i]);
                }
                if (!ok) continue;
                const bool nonZeroPos = px != 0.0f || py != 0.0f || pz != 0.0f;
                if (weight == 0.0f && !nonZeroPos) continue;
                std::fprintf(lf,
                             "%.1f,%u,%u,%.5g,%.5f,%.5f,%.5f,"
                             "%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f\n",
                             tMs, bank, slot, weight, px, py, pz, r0[0], r0[1], r0[2],
                             r1[0], r1[1], r1[2], r2[0], r2[1], r2[2]);
            }
        }

        // Sound/voice bank scan: bank table at 0x10476d0, 16 banks of 0x6f40.
        std::uint32_t bankTable = 0;
        if (readU32(0x10476d0u, bankTable) && bankTable != 0) {
            constexpr std::uintptr_t kSoundStride = 0x100;
            constexpr std::uintptr_t kVoiceStride = 0xF0;
            for (unsigned bank = 0; bank < 16; ++bank) {
                const std::uintptr_t bankBase = static_cast<std::uintptr_t>(bankTable) + bank * 0x6f40u;
                std::uint32_t soundPool = 0, voicePool = 0;
                if (!readU32(bankBase + 0x6f10u, soundPool) || soundPool == 0) continue;
                if (!readU32(bankBase + 0x6f14u, voicePool) || voicePool == 0) continue;
                for (unsigned idx = 0; idx < 256; ++idx) {
                    const std::uintptr_t s = static_cast<std::uintptr_t>(soundPool) +
                                             idx * kSoundStride;
                    if (!spatialReadable(s, kSoundStride)) continue;
                    std::uint16_t state = 0;
                    std::uint8_t voice = 0xff;
                    if (!readU16(s + 6, state) || !readU8(s + 4, voice)) continue;
                    if (state == 0 || state > 2) continue;
                    std::uint8_t type = 0, flags = 0, child[4]{0xff, 0xff, 0xff, 0xff};
                    std::uint8_t renderSlot = 0xff, ownBank = 0xff;
                    std::uint16_t id = 0;
                    std::uint16_t state2 = 0;
                    float gain = 0.0f, near = 0.0f, far = 0.0f;
                    readU8(s + 0x3b, type);
                    readU16(s + 0x3c, id);
                    readU8(s + 0x38, flags);
                    readF32(s + 0x24, gain);
                    readU16(s + 0x42, state2);
                    readU8(s + 0xe8, renderSlot);
                    for (unsigned i = 0; i < 4; ++i) readU8(s + 0x48 + i, child[i]);
                    readF32(s + 0xb0, near);
                    readF32(s + 0xb4, far);
                    readU8(s + 0x40, ownBank);

                    float posx = 0.0f, posy = 0.0f, posz = 0.0f;
                    float g0 = 0, g4 = 0, g8 = 0, gc = 0, f14 = 0;
                    std::uint16_t w10 = 0, w12 = 0, w18 = 0;
                    std::uint8_t b1d = 0, b1e = 0, b1f = 0, ve7 = 0, ve8 = 0;
                    if (voice != 0xff) {
                        const std::uintptr_t v = static_cast<std::uintptr_t>(voicePool) +
                                                 voice * kVoiceStride;
                        if (spatialReadable(v, kVoiceStride)) {
                            readU8(v + 0xe7, ve7);
                            readU8(v + 0xe8, ve8);
                            std::uint32_t ringA = 0, ringB = 0;
                            if (readU32(0x104c544u + (ve7 & 7u) * 8u, ringA) &&
                                readU32(0x104c548u + (ve7 & 7u) * 8u, ringB) &&
                                ringA < 3 && ringB < 3) {
                                const std::uintptr_t pos = v + 0x10u + ringA * 0x10u;
                                readF32(pos, posx);
                                readF32(pos + 4, posy);
                                readF32(pos + 8, posz);
                                const std::uintptr_t b = v + 0x40u + ringA * 0x20u;
                                readF32(b, g0);
                                readF32(b + 4, g4);
                                readF32(b + 8, g8);
                                readF32(b + 0xc, gc);
                                readU16(b + 0x10, w10);
                                readU16(b + 0x12, w12);
                                readF32(b + 0x14, f14);
                                readU16(b + 0x18, w18);
                                readU8(b + 0x1d, b1d);
                                readU8(b + 0x1e, b1e);
                                readU8(b + 0x1f, b1f);
                            }
                        }
                    }

                    float rsGain = 0, rsC1c = 0, rsC20 = 0;
                    std::uint16_t rsW10 = 0, rsW12 = 0, rsW18 = 0, rsW1a = 0;
                    if (renderSlot != 0xff &&
                        spatialReadable(bankBase + renderSlot, 1) &&
                        *reinterpret_cast<const std::uint8_t*>(bankBase + renderSlot) != 0) {
                        const std::uintptr_t rs = bankBase + 0xc0u + renderSlot * 0x70u;
                        if (spatialReadable(rs, 0x70)) {
                            readF32(rs, rsGain);
                            readU16(rs + 0x10, rsW10);
                            readU16(rs + 0x12, rsW12);
                            readU16(rs + 0x18, rsW18);
                            readU16(rs + 0x1a, rsW1a);
                            readF32(rs + 0x1c, rsC1c);
                            readF32(rs + 0x20, rsC20);
                        }
                    }

                    std::fprintf(
                        sf,
                        "%.1f,%u,%u,%u,%u,%u,%u,%.5f,%u,%.4f,%.4f,%u,%u,"
                        "%u,%u,%u,%u,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%.5f,"
                        "%u,%u,%.5f,%u,%u,%u,%u,%u,%u,%.5f,%u,%u,%u,%u,%.5f,%.5f,%u\n",
                        tMs, bank, idx, state, type, id, flags, gain, state2, near, far,
                        voice, renderSlot, child[0], child[1], child[2], child[3],
                        posx, posy, posz, g0, g4, g8, gc, w10, w12, f14, w18,
                        b1d, b1e, b1f, ve7, ve8, rsGain, rsW10, rsW12, rsW18, rsW1a,
                        rsC1c, rsC20, ownBank);
                }
            }
        }
        std::fflush(lf);
        std::fflush(sf);
    }
}

void startSpatialDiagnostics() {
    const char* path = std::getenv("LINVX_SPATIAL_DIAG");
    if (path == nullptr || path[0] == '\0') return;
    const std::string prefix(path);
    std::thread([prefix] { runSpatialDiagnostics(prefix); }).detach();
}

} // namespace

int main(int argc, char* argv[]) {
    bool execute = false;
    bool windowed = false;
    bool asiEnabled = false;
    std::vector<std::filesystem::path> asiDirs;
    int timeoutSeconds = 0; // 0 = no timeout unless --timeout is given
    std::string dxvkBackendName;
    if (const char* envBackend = std::getenv("LINVX_DXVK_BACKEND")) {
        if (envBackend[0] != '\0') {
            dxvkBackendName = envBackend;
        }
    }
    std::string exeArg;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help") {
            std::cout << "usage: linvx [--execute] [--windowed] [--timeout SECONDS] [--asi] [--asi-dir DIR] [--dxvk-backend upstream|sarek] <file.exe>\n"
                         "Load a 32-bit PE executable (and sibling DLLs next to it),\n"
                         "apply relocations and bind imports. With --execute, run the\n"
                         "entry point on a dedicated thread with FS set to its TEB;\n"
                         "native Win32 calls switch back to the host FS in trampolines.\n"
                         "By default the game window is borderless desktop fullscreen;\n"
                         "--windowed uses a normal resizable window instead.\n"
                         "--asi optionally loads *.asi plugins from the executable directory,\n"
                         "scripts/, plugins/, update/, and any extra --asi-dir directories.\n"
                         "It also overlays read-only files from <exe dir>/update onto the game tree.\n"
                         "--dxvk-backend upstream|sarek selects the DXVK-native backend (default: upstream).\n";
            return 0;
        }
        if (arg == "--execute") {
            execute = true;
        } else if (arg == "--windowed") {
            windowed = true;
        } else if (arg == "--asi") {
            asiEnabled = true;
        } else if (arg == "--asi-dir" && i + 1 < argc) {
            asiEnabled = true;
            asiDirs.emplace_back(std::filesystem::absolute(argv[++i]));
        } else if (arg == "--dxvk-backend" && i + 1 < argc) {
            dxvkBackendName = argv[++i];
        } else if (arg == "--dxvk-backend") {
            std::cerr << "linvx: --dxvk-backend requires upstream or sarek\n";
            return 2;
        } else if (arg == "--timeout" && i + 1 < argc) {
            timeoutSeconds = std::atoi(argv[++i]);
        } else if (exeArg.empty() && arg.rfind("--", 0) == 0) {
            std::cerr << "usage: linvx [--execute] [--windowed] [--timeout SECONDS] [--asi] [--asi-dir DIR] [--dxvk-backend upstream|sarek] <file.exe>\n";
            return 2;
        } else if (exeArg.empty()) {
            exeArg = arg;
        } else {
            // Arguments after the executable are passed through to the title
            // on its command line (for example, GTA IV's -benchmark).
        }
    }
    if (exeArg.empty()) {
        std::cerr << "usage: linvx [--execute] [--timeout SECONDS] <file.exe>\n";
        return 2;
    }
    linvx::win32::DxvkBackend dxvkBackend = linvx::win32::DxvkBackend::Upstream;
    if (!dxvkBackendName.empty()) {
        const std::string backendLower = lowerString(dxvkBackendName);
        if (backendLower == "upstream") {
            dxvkBackend = linvx::win32::DxvkBackend::Upstream;
        } else if (backendLower == "sarek") {
            dxvkBackend = linvx::win32::DxvkBackend::Sarek;
        } else {
            std::cerr << "linvx: unknown DXVK backend: " << dxvkBackendName << "\n";
            return 2;
        }
    }

    linvx::Loader loader(
        [](std::string_view dll, const linvx::ImportFunction& fn) {
            return linvx::win32::resolve(dll, fn);
        },
        execute);
    std::string commandLine;
    for (int i = 0; i < argc; ++i) {
        if (i > 0) {
            commandLine += ' ';
        }
        commandLine += argv[i];
    }
    const std::filesystem::path exePath = std::filesystem::absolute(exeArg);
    linvx::win32::init(linvx::win32::Context{
        .loader = &loader,
        .exePath = exePath,
        .commandLine = commandLine,
        .wrapNative = execute,
        .useSdlWindows = execute,
        .windowed = windowed,
        .updateOverlay = asiEnabled,
        .dxvkBackend = dxvkBackend,
    });
    std::error_code ec;
    std::filesystem::current_path(exePath.parent_path(), ec);

    if (execute) {
        installFaultHandler(); // before load: DllMain faults must report too
    }
    auto mainImage = loader.load(exePath);
    if (!mainImage) {
        std::cerr << "linvx: " << mainImage.error() << "\n";
        return 1;
    }
    linvx::win32::initProcess();
    if (!loader.runPendingDllMains()) {
        std::cerr << "linvx: DLL initialization failed\n";
        return 1;
    }

    std::cout << "loaded " << loader.images().size() << " image(s):\n";
    for (const auto& image : loader.images()) {
        printReport(*image);
    }
    if (!execute) {
        return 0;
    }
    startSpatialDiagnostics();

    std::vector<std::filesystem::path> asiPlugins;
    if (asiEnabled) {
        asiPlugins = discoverAsiPlugins(exePath.parent_path(), asiDirs);
        std::cout << "linvx: ASI loader enabled (" << asiPlugins.size() << " plugin(s))\n";
    }

    void* entry = mainImage.value()->base + mainImage.value()->info.entryPointRva;
    std::cout << "linvx: executing entry " << hex32(reinterpret_cast<std::uint32_t>(
                  reinterpret_cast<std::uintptr_t>(entry)));
    if (timeoutSeconds > 0) {
        std::cout << " (timeout " << timeoutSeconds << "s)";
    } else {
        std::cout << " (no timeout)";
    }
    std::cout << "\n";
    std::cout.flush();

    struct RunnerContext {
        void* entry = nullptr;
        linvx::win32::TitleStack stack;
        std::atomic<bool>* finished = nullptr;
        std::atomic<std::uint32_t>* result = nullptr;
        linvx::Loader* loader = nullptr;
        std::vector<std::filesystem::path> asiPlugins;
    };
    std::atomic<bool> finished{false};
    std::atomic<std::uint32_t> result{0};
    RunnerContext runnerContext{entry, linvx::win32::allocateTitleStack(16 * 1024 * 1024), &finished,
                                &result};
    runnerContext.loader = &loader;
    runnerContext.asiPlugins = std::move(asiPlugins);

    pthread_attr_t attr{};
    ::pthread_attr_init(&attr);
    if (runnerContext.stack.top != nullptr) {
        ::pthread_attr_setstack(
            &attr, runnerContext.stack.limit,
            static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(runnerContext.stack.top) -
                                     reinterpret_cast<std::uintptr_t>(runnerContext.stack.limit)));
    }
    pthread_t runnerThread{};
    const int createRc = ::pthread_create(
        &runnerThread, &attr,
        [](void* arg) -> void* {
            auto* ctx = static_cast<RunnerContext*>(arg);
            if (void* alt = ::mmap(nullptr, 128 * 1024, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                alt != MAP_FAILED) {
                stack_t ss{};
                ss.ss_sp = alt;
                ss.ss_size = 128 * 1024;
                ::sigaltstack(&ss, nullptr);
            }
            linvx::win32::Teb32* teb = linvx::win32::beginWinThreadWithStack(
                reinterpret_cast<std::uintptr_t>(ctx->stack.top),
                reinterpret_cast<std::uintptr_t>(ctx->stack.limit));
            if (ctx->loader != nullptr && !ctx->asiPlugins.empty()) {
                loadAsiPlugins(*ctx->loader, ctx->asiPlugins);
            }
            ctx->result->store(linvx::win32::callTitleEntry(ctx->entry));
            ctx->finished->store(true);
            linvx::win32::endWinThread(teb);
            return nullptr;
        },
        &runnerContext);
    ::pthread_attr_destroy(&attr);
    if (createRc != 0) {
        std::fprintf(stderr, "linvx: failed to start entry thread\n");
        return 1;
    }

    const auto start = std::chrono::steady_clock::now();
    while (!finished.load()) {
        if (timeoutSeconds > 0 &&
            std::chrono::steady_clock::now() > start + std::chrono::seconds(timeoutSeconds)) {
            std::fprintf(stderr, "linvx: timed out after %ds; exiting\n", timeoutSeconds);
            std::fflush(stderr);
            ::_Exit(124);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ::pthread_join(runnerThread, nullptr);
    std::cout << "linvx: entry returned " << result.load() << "\n";
    return 0;
}
