// FS switching between the host (glibc) thread context and a title thread's
// Windows TEB, plus generated trampolines for native calls made by title
// code. This file is compiled with -fno-stack-protector (see CMakeLists):
// its entry points run while FS still points at a Windows TEB, so they must
// not use the stack canary or libc calls that touch FS-based TLS. Host
// thread-local storage lives in GS on i386 Linux and remains valid while FS
// points at the Windows TEB. Raw syscalls, plain memory and spinlocks are used
// on the cold paths.

#include "linvx/win32.hpp"

#include <cstdint>
#include <mutex>
#include <unordered_map>

#include <sys/mman.h>

namespace linvx::win32 {
namespace {

// One saved-state frame per nested title->native call. Native calls can
// re-enter title code (LoadLibraryA runs DllMain, callbacks, ...) which in
// turn calls more native APIs through the same per-thread trampoline slot,
// so the saved state must be a stack, not a single slot.
struct HostFsFrame {
    std::uint32_t savedEax = 0; // 0
    std::uint32_t savedEcx = 0; // 4
    std::uint32_t savedEdx = 0; // 8
    std::uint32_t savedRet = 0; // 12
    std::uint32_t savedEbx = 0; // 16
};
static_assert(sizeof(HostFsFrame) == 20);

constexpr std::uint32_t kMaxNestDepth = 64;
constexpr std::uint32_t kFramesOffset = 40;

struct HostFsEntry {
    std::uint32_t reserved[5] = {}; // 0..19 (former single-slot saved regs)
    std::uint32_t tid = 0;          // 20
    std::uint32_t hostBase = 0;     // 24
    std::uint16_t hostSelector = 0; // 28
    std::uint16_t winSelector = 0;  // 30
    std::uint32_t winBase = 0;      // 32
    std::uint32_t depth = 0;        // 36
    HostFsFrame frames[kMaxNestDepth]{}; // 40
};
static_assert(offsetof(HostFsEntry, tid) == 20);
static_assert(offsetof(HostFsEntry, hostBase) == 24);
static_assert(offsetof(HostFsEntry, hostSelector) == 28);
static_assert(offsetof(HostFsEntry, winSelector) == 30);
static_assert(offsetof(HostFsEntry, winBase) == 32);
static_assert(offsetof(HostFsEntry, depth) == 36);
static_assert(offsetof(HostFsEntry, frames) == kFramesOffset);

constexpr std::size_t kMaxEntries = 256;
HostFsEntry g_entries[kMaxEntries]{};
volatile int g_entryLock = 0;

// Per-thread cache for generated guest->native trampolines. This uses host
// TLS (GS on i386 Linux), which stays valid while FS points at the Windows
// TEB, and keeps the cache out of guest-visible TEB memory.
thread_local HostFsEntry* g_hostFsEntry = nullptr;

std::uint32_t hostFsEntryTlsOffset() {
    std::uintptr_t threadPointer = 0;
    __asm__ volatile("mov %%gs:0, %0" : "=r"(threadPointer));
    return static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(&g_hostFsEntry) - threadPointer);
}

inline std::uint32_t rawGettid() {
    std::uint32_t tid = 0;
    __asm__ volatile("mov $224, %%eax\n\tint $0x80" : "=a"(tid) : : "memory");
    return tid;
}

inline void loadFsSelector(std::uint16_t selector) {
    __asm__ volatile("mov %0, %%fs" ::"r"(selector) : "memory");
}

// Native i386 Linux uses GS for TLS; FS is only used for the Windows TEB.
// Loading a null FS selector costs several times more than reloading a
// nonzero flat data selector, so keep a valid flat selector in FS while
// native code runs and switch between it and the thread's TEB selector.
std::uint16_t flatHostSelector() {
    std::uint16_t selector = 0;
    __asm__ volatile("mov %%ds, %0" : "=r"(selector));
    if (selector == 0) {
        __asm__ volatile("mov %%ss, %0" : "=r"(selector));
    }
    return selector;
}

struct UserDesc {
    std::uint32_t entryNumber = 0;
    std::uint32_t baseAddr = 0;
    std::uint32_t limit = 0;
    std::uint32_t flags = 0; // seg_32bit | useable
};

inline std::int32_t rawSyscall1(std::uint32_t number, void* arg) {
    std::int32_t ret = 0;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(number), "b"(arg) : "memory", "cc");
    return ret;
}

bool createSelectorForBase(std::uint32_t base, std::uint16_t& selectorOut) {
    // On i386 Linux glibc uses GS for its own TLS. The kernel provides three
    // GDT TLS entries per thread; the Windows TEB lives in FS, so we must use
    // one of the remaining fixed entries rather than allocating a fresh entry
    // with entryNumber=-1 on every thread (new threads inherit the parent's
    // GDT TLS descriptors, and after two generations allocation fails).
    std::uint16_t gsSelector = 0;
    __asm__ volatile("mov %%gs, %0" : "=r"(gsSelector));
    const std::uint32_t gsEntry = (static_cast<std::uint32_t>(gsSelector) >> 3) & 0x1fffu;
    constexpr std::uint32_t kCandidates[] = {13u, 14u, 12u};
    for (std::uint32_t entry : kCandidates) {
        if (entry == gsEntry) {
            continue;
        }
        UserDesc desc{};
        desc.entryNumber = entry;
        desc.baseAddr = base;
        desc.limit = 0xffffffffu;
        desc.flags = 0x41u; // seg_32bit=1, useable=1 (bit 6)
        if (rawSyscall1(243, &desc) == 0) { // __NR_set_thread_area
            selectorOut = static_cast<std::uint16_t>((entry << 3) | 3u);
            return true;
        }
    }
    return false;
}

void lockEntries() {
    while (__sync_lock_test_and_set(&g_entryLock, 1) != 0) {
        __asm__ volatile("pause");
    }
}
void unlockEntries() { __sync_lock_release(&g_entryLock); }

HostFsEntry* findEntryLocked(std::uint32_t tid) {
    for (HostFsEntry& entry : g_entries) {
        if (entry.tid == tid) {
            return &entry;
        }
    }
    for (HostFsEntry& entry : g_entries) {
        if (entry.tid == 0) {
            entry.tid = tid;
            return &entry;
        }
    }
    return nullptr;
}

} // namespace

extern "C" __attribute__((used)) void* linvx_lookup_entry(std::uint32_t tid) {
    lockEntries();
    HostFsEntry* entry = findEntryLocked(tid);
    unlockEntries();
    return entry;
}

std::uint32_t currentTitleReturnAddress() {
    HostFsEntry* entry = g_hostFsEntry;
    if (entry == nullptr || entry->depth == 0 || entry->depth > kMaxNestDepth) {
        return 0;
    }
    return entry->frames[entry->depth - 1].savedRet;
}

#ifdef LINVX_FREEZE_DIAGNOSTICS
// Diagnostic helper: original title return address of the innermost active
// title->native call on this thread (0 when called from native code).
extern "C" std::uint32_t linvx_title_return_address() {
    std::uint32_t tid = 0;
    __asm__ volatile("mov $224, %%eax\n\tint $0x80" : "=a"(tid) : : "memory");
    HostFsEntry* entry = static_cast<HostFsEntry*>(linvx_lookup_entry(tid));
    if (entry == nullptr || entry->depth == 0 || entry->depth > kMaxNestDepth) {
        return 0;
    }
    return entry->frames[entry->depth - 1].savedRet;
}
#endif

extern "C" __attribute__((regparm(1))) void linvx_switch_to_host(void* opaque) {
    auto* entry = static_cast<HostFsEntry*>(opaque);
    if (entry != nullptr) {
        loadFsSelector(entry->hostSelector);
    }
}

void prepareHostThreadFs() {
    const std::uint16_t selector = flatHostSelector();
    if (selector == 0) {
        return;
    }
    std::uint16_t current = 0;
    __asm__ volatile("mov %%fs, %0" : "=r"(current));
    if (current != selector) {
        loadFsSelector(selector);
    }
}

// Cold path: allocate the per-thread Windows TEB selector. Kept out of the
// hot helper so the common selector reload has no stack-realigning prologue.
extern "C" __attribute__((used, noinline)) void linvx_switch_to_win_cold(void* opaque) {
    auto* entry = static_cast<HostFsEntry*>(opaque);
    if (entry == nullptr || entry->winBase == 0) {
        return;
    }
    if (entry->winSelector == 0) {
        createSelectorForBase(entry->winBase, entry->winSelector);
    }
    if (entry->winSelector != 0) {
        loadFsSelector(entry->winSelector);
    }
}

extern "C" __attribute__((naked)) void linvx_switch_to_win(void* /*opaque*/) {
    // Entry: eax = HostFsEntry*. Fast path reloads the cached nonzero selector
    // directly; only the first call per thread takes the cold path.
    __asm__ volatile(
        "test %%eax, %%eax\n\t"
        "jz 1f\n\t"
        "cmpl $0, 32(%%eax)\n\t"      // winBase
        "je 1f\n\t"
        "movzwl 30(%%eax), %%ecx\n\t" // winSelector
        "test %%cx, %%cx\n\t"
        "jz 2f\n\t"
        "mov %%ecx, %%fs\n\t"
        "1:\n\t"
        "ret\n\t"
        "2:\n\t"
        "push %%eax\n\t"
        "call linvx_switch_to_win_cold\n\t"
        "add $4, %%esp\n\t"
        "ret\n\t" ::
            : "memory");
}

void registerThreadFs(void* winFsBase) {
    prepareHostThreadFs();
    const std::uint32_t tid = rawGettid();
    auto* entry = static_cast<HostFsEntry*>(linvx_lookup_entry(tid));
    if (entry == nullptr) {
        return;
    }
    std::uint16_t currentSelector = 0;
    __asm__ volatile("mov %%fs, %0" : "=r"(currentSelector));
    entry->hostBase = 0;
    entry->hostSelector = currentSelector;
    entry->winBase = reinterpret_cast<std::uint32_t>(winFsBase);
    entry->winSelector = 0;
    g_hostFsEntry = entry;
}

__attribute__((naked)) std::uint32_t callTitleEntry(void* /*entryPoint*/) {
    __asm__ volatile(
        "push %%ebx\n\t"
        "push %%esi\n\t"
        "push %%edi\n\t"
        "push %%ebp\n\t"
        "mov 20(%%esp), %%esi\n\t"          // title entry point
        "mov $224, %%eax\n\tint $0x80\n\t" // gettid
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_win\n\t"    // eax = HostFsEntry* (regparm)
        "call *%%esi\n\t"                  // title entry, FS = Windows TEB
        "mov %%eax, %%ebx\n\t"              // result
        "mov $224, %%eax\n\tint $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_host\n\t"
        "mov %%ebx, %%eax\n\t"
        "pop %%ebp\n\tpop %%edi\n\tpop %%esi\n\tpop %%ebx\n\t"
        "ret\n\t" ::
            : "memory");
}

__attribute__((naked)) std::uint32_t callDllMain(void* /*entry*/, void* /*imageBase*/,
                                                std::uint32_t /*reason*/, void* /*reserved*/) {
    __asm__ volatile(
        "push %%ebx\n\t"
        "push %%esi\n\t"
        "push %%edi\n\t"
        "push %%ebp\n\t"
        "mov 20(%%esp), %%esi\n\t" // entry
        "mov 24(%%esp), %%ebx\n\t" // image base
        "mov 28(%%esp), %%edi\n\t" // reason
        "mov 32(%%esp), %%ebp\n\t" // reserved
        "mov $224, %%eax\n\tint $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_win\n\t"
        "push %%ebp\n\t"
        "push %%edi\n\t"
        "push %%ebx\n\t"
        "call *%%esi\n\t" // stdcall: DllMain pops its 12 bytes
        "mov %%eax, %%ebx\n\t"
        "mov $224, %%eax\n\tint $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_host\n\t"
        "mov %%ebx, %%eax\n\t"
        "pop %%ebp\n\tpop %%edi\n\tpop %%esi\n\tpop %%ebx\n\t"
        "ret\n\t" ::
            : "memory");
}

// Calls a title stdcall function with four 32-bit arguments while FS points
// at the Windows TEB (window procs, dialog procs, timer callbacks, ...).
__attribute__((naked)) std::uint32_t callTitleProc4(void* /*proc*/, std::uint32_t /*a*/,
                                                    std::uint32_t /*b*/, std::uint32_t /*c*/,
                                                    std::uint32_t /*d*/) {
    __asm__ volatile(
        "push %%ebx\n\t"
        "push %%esi\n\t"
        "push %%edi\n\t"
        "push %%ebp\n\t"
        "mov 20(%%esp), %%esi\n\t" // proc
        "mov 24(%%esp), %%ebx\n\t" // a
        "mov 28(%%esp), %%edi\n\t" // b
        "mov 32(%%esp), %%ebp\n\t" // c
        "push 36(%%esp)\n\t"       // d
        "mov $224, %%eax\n\t"
        "int $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_win\n\t"
        "pop %%eax\n\t"            // d
        "push %%eax\n\t"           // arg4 = d
        "push %%ebp\n\t"           // arg3 = c
        "push %%edi\n\t"           // arg2 = b
        "push %%ebx\n\t"           // arg1 = a
        "call *%%esi\n\t"          // stdcall: pops 16 bytes
        "mov %%eax, %%ebx\n\t"
        "mov $224, %%eax\n\t"
        "int $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_host\n\t"
        "mov %%ebx, %%eax\n\t"
        "pop %%ebp\n\tpop %%edi\n\tpop %%esi\n\tpop %%ebx\n\t"
        "ret\n\t" ::
            : "memory");
}

// Calls a title stdcall function with `count` 32-bit stack arguments taken
// from `args` (args[0] is the first argument), with FS = Windows TEB.
__attribute__((naked)) std::uint32_t callTitleStdcall(void* /*proc*/, const std::uint32_t* /*args*/,
                                                      std::uint32_t /*count*/) {
    __asm__ volatile(
        "push %%ebx\n\t"
        "push %%esi\n\t"
        "push %%edi\n\t"
        "push %%ebp\n\t"
        "mov 20(%%esp), %%esi\n\t" // proc
        "mov 24(%%esp), %%ebx\n\t" // args
        "mov 28(%%esp), %%ebp\n\t" // count
        "mov $224, %%eax\n\t"
        "int $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_win\n\t"
        "test %%ebp, %%ebp\n\t"
        "jz 2f\n\t"
        "1:\n\t"
        "sub $1, %%ebp\n\t"
        "pushl (%%ebx,%%ebp,4)\n\t"
        "jnz 1b\n\t"
        "2:\n\t"
        "call *%%esi\n\t" // stdcall: callee pops the arguments
        "mov %%eax, %%ebx\n\t"
        "mov $224, %%eax\n\t"
        "int $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_host\n\t"
        "mov %%ebx, %%eax\n\t"
        "pop %%ebp\n\tpop %%edi\n\tpop %%esi\n\tpop %%ebx\n\t"
        "ret\n\t" ::
            : "memory");
}

__attribute__((naked)) std::uint32_t callThreadProc(void* /*entry*/, void* /*parameter*/) {
    __asm__ volatile(
        "push %%ebx\n\t"
        "push %%esi\n\t"
        "push %%edi\n\t"
        "push %%ebp\n\t"
        "mov 20(%%esp), %%esi\n\t" // thread proc
        "mov 24(%%esp), %%ebx\n\t" // parameter
        "mov $224, %%eax\n\tint $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_win\n\t"
        "push %%ebx\n\t"
        "call *%%esi\n\t" // stdcall: the proc pops its argument
        "mov %%eax, %%ebx\n\t"
        "mov $224, %%eax\n\tint $0x80\n\t"
        "push %%eax\n\tcall linvx_lookup_entry\n\tadd $4, %%esp\n\t"
        "call linvx_switch_to_host\n\t"
        "mov %%ebx, %%eax\n\t"
        "pop %%ebp\n\tpop %%edi\n\tpop %%esi\n\tpop %%ebx\n\t"
        "ret\n\t" ::
            : "memory");
}

namespace {

std::mutex g_trampolineMu;
std::unordered_map<void*, void*> g_trampolines;
unsigned char* g_arena = nullptr;
std::size_t g_arenaUsed = 0;
constexpr std::size_t kArenaSize = 4u * 1024 * 1024;

void* makeTrampolineLocked(void* target) {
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
    unsigned char* code = g_arena + g_arenaUsed;
    std::size_t pc = 0;
    const auto byte = [&](unsigned char b) { code[pc++] = b; };
    const auto bytes = [&](std::initializer_list<unsigned char> bs) {
        for (unsigned char b : bs) byte(b);
    };
    const auto imm32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) byte(static_cast<unsigned char>((v >> (8 * i)) & 0xff));
    };
    std::size_t epilogueImmPos = 0;
    std::size_t callSwitchHost = 0, callSwitchWin = 0;
    const auto callRel = [&](std::uintptr_t destination) {
        const std::size_t relPos = pc + 1;
        byte(0xE8);
        const auto from = reinterpret_cast<std::uintptr_t>(code + pc + 4); // pc is past opcode
        imm32(static_cast<std::uint32_t>(destination - from));
        return relPos;
    };
    const std::uintptr_t switchHostAddr = reinterpret_cast<std::uintptr_t>(&linvx_switch_to_host);
    const std::uintptr_t switchWinAddr = reinterpret_cast<std::uintptr_t>(&linvx_switch_to_win);
    const std::uint32_t tlsOffset = hostFsEntryTlsOffset();

    // Entry (FS = Windows TEB, stack = [ret][args...]). Saved registers and
    // the title return address go into frames[depth] (re-entrant).
    bytes({0x53, 0x50, 0x51, 0x52});              // push ebx,eax,ecx,edx
    // Keep the per-transition gettid syscall: removing it triggered
    // intermittent benchmark freezes even with a cached HostFsEntry.
    byte(0xB8); imm32(224);                        // mov $224,%eax (gettid)
    bytes({0xCD, 0x80});                           // int $0x80
    bytes({0x65, 0xA1}); imm32(tlsOffset);         // mov eax, gs:[hostFsEntryTlsOffset]
    // eax = entry*; edx = &frames[depth]
    bytes({0x8B, 0x48, 0x24});                     // mov 36(%eax),%ecx (depth)
    bytes({0x89, 0xCA});                           // mov %ecx,%edx
    byte(0x42);                                    // inc %edx
    bytes({0x89, 0x50, 0x24});                     // mov %edx,36(%eax) (depth+1)
    bytes({0x6B, 0xD2, 0x14});                     // imul $20,%edx,%edx
    bytes({0x8D, 0x54, 0x10, 0x14});               // lea 20(%eax,%edx),%edx (frame*)
    bytes({0x8B, 0x4C, 0x24, 0x0C});               // mov 12(%esp),%ecx (saved ebx)
    bytes({0x89, 0x4A, 0x10});                     // mov %ecx,16(%edx)
    bytes({0x8B, 0x4C, 0x24, 0x08});               // mov 8(%esp),%ecx (saved eax)
    bytes({0x89, 0x0A});                           // mov %ecx,0(%edx)
    bytes({0x8B, 0x4C, 0x24, 0x04});               // mov 4(%esp),%ecx (saved ecx)
    bytes({0x89, 0x4A, 0x04});                     // mov %ecx,4(%edx)
    bytes({0x8B, 0x0C, 0x24});                     // mov (%esp),%ecx (saved edx)
    bytes({0x89, 0x4A, 0x08});                     // mov %ecx,8(%edx)
    bytes({0x8B, 0x4C, 0x24, 0x10});               // mov 16(%esp),%ecx (title retaddr)
    bytes({0x89, 0x4A, 0x0C});                     // mov %ecx,12(%edx)
    bytes({0xC7, 0x44, 0x24, 0x10});               // movl $epilogue,16(%esp)
    epilogueImmPos = pc;
    imm32(0);
    callSwitchHost = callRel(switchHostAddr);      // call switch_to_host (eax = entry*)
    bytes({0x8B, 0x14, 0x24});                     // mov (%esp),%edx
    bytes({0x8B, 0x4C, 0x24, 0x04});               // mov 4(%esp),%ecx
    bytes({0x8B, 0x44, 0x24, 0x08});               // mov 8(%esp),%eax
    bytes({0x8B, 0x5C, 0x24, 0x0C});               // mov 12(%esp),%ebx
    bytes({0x83, 0xC4, 0x10});                     // add $16,%esp
    byte(0xB8); imm32(reinterpret_cast<std::uint32_t>(target)); // mov $target,%eax
    bytes({0xFF, 0xE0});                           // jmp *%eax

    const std::size_t epilogue = pc;
    // Epilogue (FS = host, entered via target's stdcall return; eax = result):
    byte(0x50);                                    // push %eax (result)
    byte(0xB8); imm32(224);                        // mov $224,%eax (gettid)
    bytes({0xCD, 0x80});                           // int $0x80
    bytes({0x65, 0xA1}); imm32(tlsOffset);         // mov eax, gs:[hostFsEntryTlsOffset]
    // eax = entry*; ebx = &frames[depth-1]
    bytes({0x8B, 0x48, 0x24});                     // mov 36(%eax),%ecx (depth)
    byte(0x49);                                    // dec %ecx
    bytes({0x89, 0x48, 0x24});                     // mov %ecx,36(%eax) (depth-1)
    bytes({0x6B, 0xC9, 0x14});                     // imul $20,%ecx,%ecx
    bytes({0x8D, 0x5C, 0x08, 0x28});               // lea 40(%eax,%ecx),%ebx (frame*)
    callSwitchWin = callRel(switchWinAddr);        // call switch_to_win (eax = entry*)
    bytes({0x8B, 0x04, 0x24});                     // mov (%esp),%eax (result)
    bytes({0x83, 0xC4, 0x04});                     // add $4,%esp
    bytes({0x8B, 0x4B, 0x0C});                     // mov 12(%ebx),%ecx (title retaddr)
    bytes({0x8B, 0x5B, 0x10});                     // mov 16(%ebx),%ebx (orig ebx)
    bytes({0xFF, 0xE1});                           // jmp *%ecx

    // Patch epilogue immediate.
    const std::uint32_t epilogueAddr =
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(code + epilogue));
    for (int i = 0; i < 4; ++i) {
        code[epilogueImmPos + i] = static_cast<unsigned char>((epilogueAddr >> (8 * i)) & 0xff);
    }
    (void)callSwitchHost;
    (void)callSwitchWin;

    __builtin___clear_cache(code, code + pc);
    g_arenaUsed += (pc + 15) & ~std::size_t{15};
    g_trampolines.emplace(target, code);
    return code;
}

} // namespace

void* makeNativeTrampoline(void* target) {
    std::lock_guard lock(g_trampolineMu);
    return makeTrampolineLocked(target);
}

#ifdef LINVX_FREEZE_DIAGNOSTICS
int snapshotSavedFrames(std::uint32_t tid, std::uint32_t* outRetAddrs, int maxFrames) {
    if (outRetAddrs == nullptr || maxFrames <= 0) {
        return 0;
    }
    for (const auto& entry : g_entries) {
        if (entry.tid != tid || entry.depth == 0) {
            continue;
        }
        std::uint32_t depth = entry.depth;
        if (depth > kMaxNestDepth) {
            depth = kMaxNestDepth;
        }
        int count = 0;
        for (std::uint32_t i = 0; i < depth && count < maxFrames; ++i) {
            outRetAddrs[count++] = entry.frames[depth - 1 - i].savedRet;
        }
        return count;
    }
    return 0;
}
#endif

} // namespace linvx::win32
