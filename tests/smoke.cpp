// Smoke test for the native kernel32 implementations: call them directly
// (they are plain stdcall functions) and check the observable behavior.
#include "linvx/win32.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <filesystem>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef LINVX_HAVE_SDL2
#include <SDL.h>
#endif

#define WINAPI __attribute__((stdcall))

extern "C" {
typedef int BOOL;
typedef std::uint32_t DWORD;
typedef void* HANDLE;

DWORD WINAPI GetTickCount();
DWORD WINAPI GetCurrentThreadId();
void WINAPI Sleep(DWORD);
HANDLE WINAPI GetProcessHeap();
void* WINAPI HeapAlloc(HANDLE, DWORD, std::size_t);
BOOL WINAPI HeapFree(HANDLE, DWORD, void*);
void* WINAPI VirtualAlloc(void*, std::size_t, DWORD, DWORD);
BOOL WINAPI VirtualFree(void*, std::size_t, DWORD);
HANDLE WINAPI CreateFileA(const char*, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
BOOL WINAPI WriteFile(HANDLE, const void*, DWORD, DWORD*, void*);
BOOL WINAPI ReadFile(HANDLE, void*, DWORD, DWORD*, void*);
BOOL WINAPI CloseHandle(HANDLE);
DWORD WINAPI GetPrivateProfileStringA(const char*, const char*, const char*, char*, DWORD,
                                      const char*);
DWORD WINAPI GetPrivateProfileStringW(const std::uint16_t*, const std::uint16_t*,
                                      const std::uint16_t*, std::uint16_t*, DWORD,
                                      const std::uint16_t*);
BOOL WINAPI WritePrivateProfileStringA(const char*, const char*, const char*, const char*);
BOOL WINAPI WritePrivateProfileStringW(const std::uint16_t*, const std::uint16_t*,
                                       const std::uint16_t*, const std::uint16_t*);
DWORD WINAPI TlsAlloc();
BOOL WINAPI TlsFree(DWORD);
BOOL WINAPI TlsSetValue(DWORD, void*);
void* WINAPI TlsGetValue(DWORD);
DWORD WINAPI FlsAlloc(void*);
BOOL WINAPI FlsFree(DWORD);
BOOL WINAPI FlsSetValue(DWORD, void*);
void* WINAPI FlsGetValue(DWORD);
DWORD WINAPI GetLastError();
void WINAPI SetLastError(DWORD);
BOOL WINAPI QueryPerformanceFrequency(std::int64_t*);
BOOL WINAPI QueryPerformanceCounter(std::int64_t*);
void WINAPI InitializeCriticalSection(void*);
void WINAPI EnterCriticalSection(void*);
void WINAPI LeaveCriticalSection(void*);
void WINAPI DeleteCriticalSection(void*);
BOOL WINAPI TryEnterCriticalSection(void*);
void WINAPI InitializeSRWLock(void*);
void WINAPI AcquireSRWLockExclusive(void*);
void WINAPI ReleaseSRWLockExclusive(void*);
void WINAPI AcquireSRWLockShared(void*);
void WINAPI ReleaseSRWLockShared(void*);
BOOL WINAPI TryAcquireSRWLockExclusive(void*);
BOOL WINAPI TryAcquireSRWLockShared(void*);
void WINAPI InitializeConditionVariable(void*);
BOOL WINAPI SleepConditionVariableSRW(void*, void*, DWORD, DWORD);
BOOL WINAPI SleepConditionVariableCS(void*, void*, DWORD);
void WINAPI WakeConditionVariable(void*);
void WINAPI WakeAllConditionVariable(void*);
HANDLE WINAPI CreateEventA(void*, BOOL, BOOL, const char*);
BOOL WINAPI SetEvent(HANDLE);
BOOL WINAPI ResetEvent(HANDLE);
DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
DWORD WINAPI WaitForMultipleObjects(DWORD, const void*, BOOL, DWORD);
HANDLE WINAPI CreateMutexA(void*, BOOL, const char*);
BOOL WINAPI ReleaseMutex(HANDLE);
HANDLE WINAPI CreateSemaphoreA(void*, std::int32_t, std::int32_t, const char*);
BOOL WINAPI ReleaseSemaphore(HANDLE, std::int32_t, std::int32_t*);
HANDLE WINAPI CreateWaitableTimerW(void*, BOOL, const std::uint16_t*);
BOOL WINAPI SetWaitableTimer(HANDLE, const std::int64_t*, std::int32_t, void*, void*, BOOL);
typedef DWORD(WINAPI* ThreadProc)(void*);
HANDLE WINAPI CreateThread(void*, std::size_t, ThreadProc, void*, DWORD, DWORD*);
BOOL WINAPI GetExitCodeThread(HANDLE, DWORD*);
void* WINAPI GetModuleHandleA(const char*);
void* WINAPI GetProcAddress(HANDLE, const char*);
int WINAPI MultiByteToWideChar(DWORD, DWORD, const char*, int, std::uint16_t*, int);
int WINAPI WideCharToMultiByte(DWORD, DWORD, const std::uint16_t*, int, char*, int, const char*,
                               BOOL*);
int wsprintfA(char*, const char*, ...);
int wsprintfW(std::uint16_t*, const std::uint16_t*, ...);
}

using SmokeWndProc = std::int32_t(WINAPI*)(void*, std::uint32_t, std::uintptr_t, std::int32_t);

struct SmokeWndClassA {
    std::uint32_t style = 0;
    SmokeWndProc proc = nullptr;
    std::int32_t clsExtra = 0;
    std::int32_t wndExtra = 0;
    void* instance = nullptr;
    void* icon = nullptr;
    void* cursor = nullptr;
    void* background = nullptr;
    const char* menuName = nullptr;
    const char* className = nullptr;
};

struct SmokeRect {
    std::int32_t left = 0, top = 0, right = 0, bottom = 0;
};

struct SmokeMsg {
    void* hwnd = nullptr;
    std::uint32_t message = 0;
    std::uintptr_t wParam = 0;
    std::intptr_t lParam = 0;
    std::uint32_t time = 0;
    struct {
        std::int32_t x = 0, y = 0;
    } pt;
};

extern "C" {
typedef std::int32_t LRESULT;
std::uint16_t WINAPI RegisterClassA(const SmokeWndClassA*);
void* WINAPI CreateWindowExA(DWORD, const char*, const char*, DWORD, int, int, int, int, void*,
                             void*, void*, void*);
BOOL WINAPI IsWindow(void*);
BOOL WINAPI SetWindowTextA(void*, const char*);
int WINAPI GetWindowTextA(void*, char*, int);
BOOL WINAPI GetClientRect(void*, SmokeRect*);
BOOL WINAPI ShowWindow(void*, int);
BOOL WINAPI IsWindowVisible(void*);
BOOL WINAPI PostMessageA(void*, std::uint32_t, std::uintptr_t, std::int32_t);
BOOL WINAPI PeekMessageA(SmokeMsg*, void*, std::uint32_t, std::uint32_t, DWORD);
LRESULT WINAPI DispatchMessageA(const SmokeMsg*);
void* WINAPI GetDC(void*);
int WINAPI ReleaseDC(void*, void*);
int WINAPI GetDeviceCaps(void*, int);
int WINAPI GetSystemMetrics(int);
BOOL WINAPI DestroyWindow(void*);
std::int32_t WINAPI RegCreateKeyExA(void*, const char*, DWORD, char*, DWORD, DWORD, void*, void**,
                                    DWORD*);
std::int32_t WINAPI RegSetValueExA(void*, const char*, DWORD, DWORD, const unsigned char*, DWORD);
std::int32_t WINAPI RegQueryValueExA(void*, const char*, DWORD*, DWORD*, unsigned char*, DWORD*);
std::int32_t WINAPI RegOpenKeyExA(void*, const char*, DWORD, DWORD, void**);
std::int32_t WINAPI RegCloseKey(void*);
std::int32_t WINAPI DirectSoundCreate8(const void*, void**, void*);
std::int32_t WINAPI WinVerifyTrust(void*, const void*, void*);
struct DataBlob {
    DWORD cbData;
    unsigned char* pbData;
};
BOOL WINAPI CryptProtectData(const DataBlob*, const char*, const DataBlob*, void*, void*, DWORD,
                             DataBlob*);
BOOL WINAPI CryptUnprotectData(const DataBlob*, char**, const DataBlob*, void*, void*, DWORD,
                               DataBlob*);
void* WINAPI LocalFree(void*);
typedef std::int32_t HRESULT;
HRESULT WINAPI SHGetFolderPathA(void*, int, void*, DWORD, char*);
int WINAPI SHCreateDirectoryExA(void*, const char*, void*);
BOOL WINAPI PathFileExistsA(const char*);
HRESULT WINAPI DirectDrawCreate(const void*, void**, void*);
}

linvx::win32::Teb32* g_mainTeb = nullptr;
bool g_threadTebOk = false;
std::atomic<int> g_flsCallbackCount{0};
std::atomic<void*> g_flsCallbackValue{nullptr};

extern "C" void WINAPI smokeFlsCallback(void* value) {
    g_flsCallbackCount.fetch_add(1, std::memory_order_relaxed);
    g_flsCallbackValue.store(value, std::memory_order_relaxed);
}

extern "C" LRESULT WINAPI smokeWndProc(void*, std::uint32_t message, std::uintptr_t, std::int32_t) {
    return message == 0x0401 ? 123 : 0;
}

void* g_wrappedProbe = nullptr;
std::uint32_t g_fakeTls = 0;
int g_probeValue = 0;
std::uint32_t g_runnerRc = 0;
std::atomic<int> g_fsGenerationCount{0};
std::atomic<bool> g_fsNestedOk{true};
linvx::win32::Teb32* g_fsExpectedTeb = nullptr;

std::uint16_t readFsSelector() {
    std::uint16_t selector = 0;
    __asm__ volatile("mov %%fs, %0" : "=r"(selector));
    return selector;
}

extern "C" DWORD WINAPI probeTarget(void* param) {
    linvx::win32::Teb32* teb = linvx::win32::currentTeb();
    *static_cast<int*>(param) = teb != nullptr ? 1 : 0;
    return 42;
}

// Runs with FS pointing at a Windows TEB. Verifies FS:0x18 resolves to the
// TEB registered for this thread even after several generations of threads.
extern "C" DWORD WINAPI nestedFsTitleEntry() {
    std::uint32_t self = 0;
    std::uint32_t tls = 0;
    __asm__ volatile("mov %%fs:0x18, %0" : "=r"(self));
    __asm__ volatile("mov %%fs:0x2c, %0" : "=r"(tls));
    if (self != static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(g_fsExpectedTeb)) ||
        tls == 0) {
        return 1;
    }
    return 42;
}

void runNestedFsGeneration(int generation) {
    const std::uint16_t hostFs = readFsSelector();
    linvx::win32::Teb32* teb = linvx::win32::beginWinThread();
    g_fsExpectedTeb = teb;
    const DWORD rc =
        linvx::win32::callTitleEntry(reinterpret_cast<void*>(&nestedFsTitleEntry));
    if (rc != 42 || readFsSelector() != hostFs) {
        g_fsNestedOk.store(false, std::memory_order_relaxed);
    }
    g_fsGenerationCount.fetch_add(1, std::memory_order_relaxed);
    if (generation + 1 < 4) {
        std::thread child([generation] { runNestedFsGeneration(generation + 1); });
        child.join();
    }
    linvx::win32::endWinThread(teb);
}

// Runs with FS pointing at a Windows TEB: only raw FS reads, globals, and a
// call through the wrapped probe (which switches FS for the native call).
extern "C" DWORD WINAPI fakeTitleEntry() {
    std::uint32_t tls = 0;
    __asm__ volatile("mov %%fs:0x2c, %0" : "=r"(tls));
    g_fakeTls = tls;
    using ProbeFn = DWORD(WINAPI*)(void*);
    auto* probe = reinterpret_cast<ProbeFn>(g_wrappedProbe);
    const DWORD rc = probe(&g_probeValue);
    std::uint32_t tlsAfter = 0;
    __asm__ volatile("mov %%fs:0x2c, %0" : "=r"(tlsAfter));
    return (tls != 0 && tlsAfter == tls && rc == 42 && g_probeValue == 1) ? 42 : 1;
}

struct SmokeDsEnumState {
    int count = 0;
    bool firstWasNull = false;
    bool secondHasGuid = false;
    bool namesOk = true;
    unsigned char secondGuid[16]{};
};

struct SmokeDiEnumState {
    int count = 0;
    bool foundVirtual = false;
    unsigned char instanceGuid[16]{};
};

extern "C" BOOL WINAPI smokeDiEnumCallback(const void* info, void* ref) {
    auto* state = static_cast<SmokeDiEnumState*>(ref);
    if (state == nullptr || info == nullptr) return 1; // DIENUM_CONTINUE
    ++state->count;
    const auto* bytes = static_cast<const unsigned char*>(info);
    const char* name = reinterpret_cast<const char*>(bytes + 40);
    if (std::strstr(name, "LInVx Virtual") != nullptr) {
        state->foundVirtual = true;
        std::memcpy(state->instanceGuid, bytes + 4, 16);
    }
    return 1;
}

extern "C" BOOL WINAPI smokeDsEnumCallback(const void* guid, const char16_t* desc,
                                           const char16_t* mod, void* ref) {
    auto* st = static_cast<SmokeDsEnumState*>(ref);
    if (st->count == 0) {
        st->firstWasNull = guid == nullptr;
    } else if (st->count == 1) {
        st->secondHasGuid = guid != nullptr;
        if (guid != nullptr) std::memcpy(st->secondGuid, guid, 16);
    }
    if (desc == nullptr || desc[0] == 0 || mod == nullptr || mod[0] == 0) {
        st->namesOk = false;
    }
    ++st->count;
    return 1;
}

extern "C" DWORD WINAPI smokeMutexOwner(void* param) {
    (void)WaitForSingleObject(static_cast<HANDLE>(param), 0);
    return 7;
}

extern "C" DWORD WINAPI smokeThread(void* param) {
    *static_cast<int*>(param) = 7;
    linvx::win32::Teb32* teb = linvx::win32::currentTeb();
    g_threadTebOk = teb != nullptr && teb != g_mainTeb && teb->self == teb &&
                    teb->threadLocalStoragePointer != nullptr && teb->stackBase != 0 &&
                    teb->stackLimit < teb->stackBase;
    return 42;
}

static int failures = 0;
#define CHECK(cond)                                                                            \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            ++failures;                                                                        \
        }                                                                                      \
    } while (0)

int main() {
    using namespace linvx;

    const std::string expectedInstallFolder = std::filesystem::current_path().string();
    win32::init(win32::Context{.loader = nullptr, .exePath = "smoke.exe", .commandLine = "smoke.exe"});
    win32::initProcess();
    g_mainTeb = win32::currentTeb();
    CHECK(g_mainTeb != nullptr);
    CHECK(g_mainTeb->self == g_mainTeb);
    CHECK(g_mainTeb->processEnvironmentBlock != nullptr);
    CHECK(g_mainTeb->processEnvironmentBlock->processParameters != nullptr);
    CHECK(g_mainTeb->processEnvironmentBlock->processHeap != nullptr);
    CHECK(g_mainTeb->threadLocalStoragePointer != nullptr);
    CHECK(g_mainTeb->stackBase != 0 && g_mainTeb->stackLimit < g_mainTeb->stackBase);
    CHECK(g_mainTeb->clientId.uniqueProcess == static_cast<std::uint32_t>(::getpid()));

    // Resolver: kernel32 answered, something unknown left null.
    ImportFunction sleepFn;
    sleepFn.name = "Sleep";
    CHECK(win32::resolve("kernel32.dll", sleepFn) != nullptr);
    ImportFunction bogus;
    bogus.name = "DefinitelyNotAFunction";
    CHECK(win32::resolve("kernel32.dll", bogus) == nullptr);
    CHECK(win32::resolve("nope.dll", sleepFn) == nullptr);

    // OLEAUT32 ordinal/name resolution and BSTR/VARIANT/SAFEARRAY behavior.
    {
        auto resolveOrdinal = [](std::uint16_t ordinal) -> void* {
            ImportFunction fn;
            fn.ordinal = ordinal;
            return win32::resolve("oleaut32.dll", fn);
        };
        for (const std::uint16_t ordinal : {2u, 6u, 8u, 9u, 23u, 24u, 27u, 77u, 411u}) {
            CHECK(resolveOrdinal(ordinal) != nullptr);
        }
        ImportFunction namedFn;
        namedFn.name = "VariantInit";
        CHECK(win32::resolve("oleaut32.dll", namedFn) != nullptr);
        namedFn.name = "SysStringByteLen";
        CHECK(win32::resolve("oleaut32.dll", namedFn) != nullptr);
        namedFn.name = "SafeArrayDestroy";
        CHECK(win32::resolve("oleaut32.dll", namedFn) != nullptr);

        using SysAllocStringFn = std::uint16_t*(WINAPI*)(const std::uint16_t*);
        using SysFreeStringFn = void(WINAPI*)(std::uint16_t*);
        using SysStringByteLenFn = std::uint32_t(WINAPI*)(const std::uint16_t*);
        using VariantInitFn = void(WINAPI*)(void*);
        using VariantClearFn = HRESULT(WINAPI*)(void*);
        using SafeArrayAccessFn = HRESULT(WINAPI*)(void*, void**);
        using SafeArrayUnaccessFn = HRESULT(WINAPI*)(void*);
        using SafeArrayCopyFn = HRESULT(WINAPI*)(void*, void**);
        using SafeArrayGetVartypeFn = HRESULT(WINAPI*)(void*, std::uint16_t*);
        using SafeArrayCreateVectorFn = void*(WINAPI*)(std::uint16_t, std::int32_t,
                                                       std::uint32_t);
        using SafeArrayDestroyFn = HRESULT(WINAPI*)(void*);

        auto sysAllocString =
            reinterpret_cast<SysAllocStringFn>(resolveOrdinal(2));
        auto sysFreeString = reinterpret_cast<SysFreeStringFn>(resolveOrdinal(6));
        auto variantInit = reinterpret_cast<VariantInitFn>(resolveOrdinal(8));
        auto variantClear = reinterpret_cast<VariantClearFn>(resolveOrdinal(9));
        auto safeArrayAccess = reinterpret_cast<SafeArrayAccessFn>(resolveOrdinal(23));
        auto safeArrayUnaccess = reinterpret_cast<SafeArrayUnaccessFn>(resolveOrdinal(24));
        auto safeArrayCopy = reinterpret_cast<SafeArrayCopyFn>(resolveOrdinal(27));
        auto safeArrayGetVartype = reinterpret_cast<SafeArrayGetVartypeFn>(resolveOrdinal(77));
        auto safeArrayCreateVector =
            reinterpret_cast<SafeArrayCreateVectorFn>(resolveOrdinal(411));
        namedFn.name = "SysStringByteLen";
        auto sysStringByteLen =
            reinterpret_cast<SysStringByteLenFn>(win32::resolve("oleaut32.dll", namedFn));
        namedFn.name = "SafeArrayDestroy";
        auto safeArrayDestroy =
            reinterpret_cast<SafeArrayDestroyFn>(win32::resolve("oleaut32.dll", namedFn));

        const std::uint16_t hello[] = {'H', 'i', 0};
        std::uint16_t* bstr = sysAllocString(hello);
        CHECK(bstr != nullptr);
        if (bstr != nullptr) {
            CHECK(std::memcmp(bstr, hello, sizeof(hello)) == 0);
            if (sysStringByteLen != nullptr) {
                CHECK(sysStringByteLen(bstr) == 4);
            }
            sysFreeString(bstr);
        }
        sysFreeString(nullptr);
        CHECK(sysAllocString(nullptr) == nullptr);

        alignas(16) unsigned char variant[16];
        std::memset(variant, 0xAA, sizeof(variant));
        variantInit(variant);
        for (const unsigned char byte : variant) CHECK(byte == 0);
        CHECK(variantClear(nullptr) == static_cast<HRESULT>(0x80070057u));

        const std::uint16_t text[] = {'O', 'K', 0};
        std::uint16_t* clearBstr = sysAllocString(text);
        CHECK(clearBstr != nullptr);
        std::memset(variant, 0, sizeof(variant));
        *reinterpret_cast<std::uint16_t*>(variant) = 8; // VT_BSTR
        *reinterpret_cast<std::uint16_t**>(variant + 8) = clearBstr;
        CHECK(variantClear(variant) == 0);
        for (const unsigned char byte : variant) CHECK(byte == 0);

        void* array = safeArrayCreateVector(3 /* VT_I4 */, 1, 4);
        CHECK(array != nullptr);
        if (array != nullptr) {
            std::uint16_t vartype = 0;
            CHECK(safeArrayGetVartype(array, &vartype) == 0 && vartype == 3);
            CHECK(safeArrayGetVartype(array, nullptr) != 0);
            void* data = nullptr;
            CHECK(safeArrayAccess(nullptr, &data) != 0);
            CHECK(safeArrayAccess(array, &data) == 0 && data != nullptr);
            if (data != nullptr) {
                auto* values = static_cast<std::int32_t*>(data);
                for (int i = 0; i < 4; ++i) values[i] = (i + 1) * 11;
            }
            CHECK(safeArrayUnaccess(array) == 0);
            void* copy = nullptr;
            CHECK(safeArrayCopy(array, &copy) == 0 && copy != nullptr);
            if (copy != nullptr) {
                void* copyData = nullptr;
                CHECK(safeArrayAccess(copy, &copyData) == 0 && copyData != nullptr);
                if (copyData != nullptr) {
                    const auto* values = static_cast<const std::int32_t*>(copyData);
                    for (int i = 0; i < 4; ++i) CHECK(values[i] == (i + 1) * 11);
                }
                CHECK(safeArrayUnaccess(copy) == 0);
            }
            // VariantClear destroys VT_ARRAY|VT_I4 arrays.
            std::memset(variant, 0, sizeof(variant));
            *reinterpret_cast<std::uint16_t*>(variant) = static_cast<std::uint16_t>(0x2000u | 3u);
            *reinterpret_cast<void**>(variant + 8) = array;
            CHECK(variantClear(variant) == 0);
            for (const unsigned char byte : variant) CHECK(byte == 0);
            if (copy != nullptr && safeArrayDestroy != nullptr) {
                CHECK(safeArrayDestroy(copy) == 0);
            }
        }
    }

    // Minimal WMI COM objects used by GTA IV's hardware-info benchmark.
    {
        using HResult = std::int32_t;
        using CoCreateInstanceFn = HResult(WINAPI*)(const void*, void*, DWORD, const void*, void**);
        using ConnectServerFn = HResult(WINAPI*)(void*, const char16_t*, const char16_t*,
                                                const char16_t*, const char16_t*, std::int32_t,
                                                const char16_t*, void*, void**);
        using ExecQueryFn = HResult(WINAPI*)(void*, const char16_t*, const char16_t*,
                                             std::int32_t, void*, void**);
        using EnumNextFn = HResult(WINAPI*)(void*, std::int32_t, std::uint32_t, void**, DWORD*);
        using ObjectGetFn = HResult(WINAPI*)(void*, const char16_t*, std::int32_t, void*,
                                             std::int32_t*, std::int32_t*);
        using RefFn = std::uint32_t(WINAPI*)(void*);
        ImportFunction coFn;
        coFn.name = "CoCreateInstance";
        auto coCreate = reinterpret_cast<CoCreateInstanceFn>(win32::resolve("ole32.dll", coFn));
        CHECK(coCreate != nullptr);
        const unsigned char wbemLocatorClsid[16] = {
            0x11, 0xf8, 0x90, 0x45, 0x3a, 0x1d, 0xd0, 0x11,
            0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24,
        };
        const unsigned char wbemLocatorIid[16] = {
            0x87, 0xa6, 0x12, 0xdc, 0x7f, 0x73, 0xcf, 0x11,
            0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24,
        };
        const unsigned char bogusIid[16]{1, 2, 3};
        void* badOut = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
        CHECK(coCreate != nullptr &&
              coCreate(wbemLocatorClsid, nullptr, 1, bogusIid, &badOut) ==
                  static_cast<HResult>(0x80004002u) &&
              badOut == nullptr);
        void* locator = nullptr;
        CHECK(coCreate != nullptr &&
              coCreate(wbemLocatorClsid, nullptr, 1, wbemLocatorIid, &locator) == 0 &&
              locator != nullptr);
        if (locator != nullptr) {
            auto** locatorVtable = *static_cast<void***>(locator);
            CHECK(locatorVtable != nullptr && locatorVtable[0] != nullptr &&
                  locatorVtable[1] != nullptr && locatorVtable[2] != nullptr &&
                  locatorVtable[3] != nullptr);
            auto connect =
                reinterpret_cast<ConnectServerFn>(locatorVtable[3]);
            void* services = nullptr;
            CHECK(connect(locator, u"ROOT\\CIMV2", nullptr, nullptr, nullptr, 0, nullptr,
                          nullptr, &services) == 0 &&
                  services != nullptr);
            if (services != nullptr) {
                auto** servicesVtable = *static_cast<void***>(services);
                CHECK(servicesVtable != nullptr && servicesVtable[18] != nullptr &&
                      servicesVtable[20] != nullptr);
                auto execQuery = reinterpret_cast<ExecQueryFn>(servicesVtable[20]);
                const char16_t* queries[] = {
                    u"SELECT * FROM Win32_OperatingSystem",
                    u"SELECT * FROM Win32_Processor",
                };
                for (const char16_t* query : queries) {
                    void* enumerator = nullptr;
                    CHECK(execQuery(services, u"WQL", query, 0x10, nullptr, &enumerator) == 0 &&
                          enumerator != nullptr);
                    if (enumerator == nullptr) continue;
                    auto** enumVtable = *static_cast<void***>(enumerator);
                    auto next = reinterpret_cast<EnumNextFn>(enumVtable[4]);
                    void* object = nullptr;
                    DWORD returned = 0;
                    CHECK(next(enumerator, -1, 1, &object, &returned) == 0 &&
                          returned == 1 && object != nullptr);
                    DWORD noneReturned = 99;
                    void* noObject = nullptr;
                    CHECK(next(enumerator, -1, 1, &noObject, &noneReturned) == 1 &&
                          noneReturned == 0);
                    if (object != nullptr) {
                        auto** objectVtable = *static_cast<void***>(object);
                        auto get = reinterpret_cast<ObjectGetFn>(objectVtable[4]);
                        const char16_t* field =
                            query == queries[0] ? u"Caption" : u"Name";
                        alignas(8) unsigned char variant[16]{};
                        std::int32_t type = 0;
                        std::int32_t flavor = 0;
                        CHECK(get(object, field, 0, variant, &type, &flavor) == 0);
                        CHECK(type == 8 && flavor == 0 &&
                              *reinterpret_cast<std::uint16_t*>(variant) == 8);
                        auto* text = *reinterpret_cast<std::uint16_t**>(variant + 8);
                        CHECK(text != nullptr && text[0] != 0);
                        std::memset(variant, 0, sizeof(variant));
                        CHECK(get(object, u"NotARealProperty", 0, variant, &type, &flavor) ==
                              static_cast<HResult>(0x80041002u));
                        auto release = reinterpret_cast<RefFn>(objectVtable[2]);
                        release(object);
                    }
                    auto enumRelease = reinterpret_cast<RefFn>(enumVtable[2]);
                    enumRelease(enumerator);
                }
                auto servicesRelease = reinterpret_cast<RefFn>(servicesVtable[2]);
                servicesRelease(services);
            }
            auto locatorRelease = reinterpret_cast<RefFn>(locatorVtable[2]);
            locatorRelease(locator);
        }
    }

    // Tick count advances.
    const DWORD t1 = GetTickCount();
    CHECK(GetTickCount() >= t1);

    // Heap.
    void* mem = HeapAlloc(GetProcessHeap(), 0, 64);
    CHECK(mem != nullptr);
    std::memcpy(mem, "heap-ok", 8);
    CHECK(std::strcmp(static_cast<const char*>(mem), "heap-ok") == 0);
    CHECK(HeapFree(GetProcessHeap(), 0, mem) == 1);

    // Virtual memory.
    void* region = VirtualAlloc(nullptr, 4096, 0x3000, 0x04); // RESERVE|COMMIT, READWRITE
    CHECK(region != nullptr);
    *static_cast<unsigned char*>(region) = 0x5a;
    CHECK(*static_cast<unsigned char*>(region) == 0x5a);
    CHECK(VirtualFree(region, 0, 0x8000) == 1); // MEM_RELEASE

    // Host path translation: absolute POSIX paths presented as Windows paths
    // (leading '\\') must stay absolute instead of becoming game-relative dirs.
    std::filesystem::remove_all("/tmp/linvx-smoke-hostpath");
    CHECK(SHCreateDirectoryExA(nullptr, "\\tmp\\linvx-smoke-hostpath\\nested", nullptr) == 0);
    CHECK(std::filesystem::is_directory("/tmp/linvx-smoke-hostpath/nested"));
    CHECK(!std::filesystem::exists("tmp/linvx-smoke-hostpath"));
    CHECK(PathFileExistsA("\\tmp\\linvx-smoke-hostpath\\nested") == 1);
    std::filesystem::remove_all("/tmp/linvx-smoke-hostpath");

    // DirectDraw VRAM query: GTA IV uses the free value as its VRAM budget;
    // it must be >384 MB but must not exceed the signed 32-bit limit.
    {
        void* dd = nullptr;
        CHECK(DirectDrawCreate(nullptr, &dd, nullptr) == 0 && dd != nullptr);
        struct SmokeIid { DWORD data[4]; };
        SmokeIid iid{{0x15e65ec0u, 0x11d23b9cu, 0x60002fb9u, 0x5bea9797u}};
        using QueryInterfaceFn = HRESULT(__attribute__((stdcall))*)(void*, const void*, void**);
        using GetVidMemFn = HRESULT(__attribute__((stdcall))*)(void*, const void*, DWORD*, DWORD*);
        void* dd7 = nullptr;
        auto** vtable = *static_cast<void***>(dd);
        CHECK(reinterpret_cast<QueryInterfaceFn>(vtable[0])(dd, &iid, &dd7) == 0 && dd7 != nullptr);
        vtable = *static_cast<void***>(dd7);
        DWORD total = 0, freeMem = 0;
        CHECK(reinterpret_cast<GetVidMemFn>(vtable[23])(dd7, nullptr, &total, &freeMem) == 0);
        CHECK(total > 512u * 1024u * 1024u && total <= 0x7FFFFFFFu);
        CHECK(freeMem > 0 && freeMem <= total);
    }

    // Files (round-trip through a temp file).
    const char* path = "/tmp/linvx-smoke.txt";
    HANDLE file = CreateFileA(path, 0x40000000u, 1, nullptr, 2, 0x80, nullptr); // GENERIC_WRITE, CREATE_ALWAYS
    CHECK(file != nullptr && file != reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(-1)));
    DWORD written = 0;
    CHECK(WriteFile(file, "hello", 5, &written, nullptr) == 1 && written == 5);
    CHECK(CloseHandle(file) == 1);

    file = CreateFileA(path, 0x80000000u, 1 | 2 | 4, nullptr, 3, 0x80, nullptr); // GENERIC_READ, OPEN_EXISTING
    char buffer[16]{};
    DWORD read = 0;
    CHECK(ReadFile(file, buffer, sizeof(buffer), &read, nullptr) == 1 && read == 5);
    CHECK(std::memcmp(buffer, "hello", 5) == 0);
    CHECK(CloseHandle(file) == 1);

    // Case-insensitive path lookup: on-disk names are lowercase, the
    // Windows-style request uses different case and backslashes.
    {
        std::error_code ec;
        const std::filesystem::path dir = "/tmp/linvx-case/sub";
        std::filesystem::remove_all("/tmp/linvx-case", ec);
        std::filesystem::create_directories(dir, ec);
        CHECK(!ec);
        FILE* raw = std::fopen((dir / "lower.txt").string().c_str(), "w");
        CHECK(raw != nullptr);
        std::fputs("case-ok", raw);
        std::fclose(raw);

        HANDLE ci = CreateFileA("/tmp/LINVX-CASE\\SUB\\LOWER.TXT", 0x80000000u, 1 | 2 | 4,
                                nullptr, 3, 0x80, nullptr); // GENERIC_READ, OPEN_EXISTING
        CHECK(ci != nullptr && ci != reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(-1)));
        CHECK(CloseHandle(ci) == 1);
        std::filesystem::remove_all("/tmp/linvx-case", ec);
    }

    // INI profile writes: update, create, delete, preserve comments/newlines, and wide round-trip.
    {
        const char* iniPath = "/tmp/linvx-smoke.ini";
        std::filesystem::remove(iniPath);
        FILE* raw = std::fopen(iniPath, "wb");
        CHECK(raw != nullptr);
        if (raw != nullptr) {
            std::fputs("; top comment\r\n[MAIN]\r\nSkipIntro = 1\r\nKeep = yes\r\n\r\n"
                       "[SHADOWS]\r\nShadow = 2\r\n",
                       raw);
            std::fclose(raw);
        }
        CHECK(WritePrivateProfileStringA("main", "SkipIntro", "0", iniPath) == 1);
        CHECK(WritePrivateProfileStringA("SHADOWS", "NewKey", "abc", iniPath) == 1);
        CHECK(WritePrivateProfileStringA("NEW", "X", "y", iniPath) == 1);
        char iniBuffer[64]{};
        GetPrivateProfileStringA("MAIN", "SkipIntro", "fallback", iniBuffer, sizeof(iniBuffer),
                                 iniPath);
        CHECK(std::string(iniBuffer) == "0");
        GetPrivateProfileStringA("MAIN", "Keep", "fallback", iniBuffer, sizeof(iniBuffer),
                                 iniPath);
        CHECK(std::string(iniBuffer) == "yes");
        GetPrivateProfileStringA("SHADOWS", "NewKey", "fallback", iniBuffer, sizeof(iniBuffer),
                                 iniPath);
        CHECK(std::string(iniBuffer) == "abc");
        CHECK(WritePrivateProfileStringA("MAIN", "Empty", "", iniPath) == 1);
        GetPrivateProfileStringA("MAIN", "Empty", "fallback", iniBuffer, sizeof(iniBuffer),
                                 iniPath);
        CHECK(iniBuffer[0] == '\0');
        CHECK(WritePrivateProfileStringA("SHADOWS", "NewKey", nullptr, iniPath) == 1);
        GetPrivateProfileStringA("SHADOWS", "NewKey", "fallback", iniBuffer,
                                 sizeof(iniBuffer), iniPath);
        CHECK(std::string(iniBuffer) == "fallback");
        CHECK(WritePrivateProfileStringA("NEW", nullptr, nullptr, iniPath) == 1);
        GetPrivateProfileStringA("NEW", "X", "fallback", iniBuffer, sizeof(iniBuffer), iniPath);
        CHECK(std::string(iniBuffer) == "fallback");

        FILE* verify = std::fopen(iniPath, "rb");
        CHECK(verify != nullptr);
        if (verify != nullptr) {
            std::string contents;
            char chunk[256];
            std::size_t n = 0;
            while ((n = std::fread(chunk, 1, sizeof(chunk), verify)) != 0) {
                contents.append(chunk, n);
            }
            std::fclose(verify);
            CHECK(contents.find("; top comment\r\n") != std::string::npos);
            CHECK(contents.find("[MAIN]\r\n") != std::string::npos);
            CHECK(contents.find("[NEW]") == std::string::npos);
            CHECK(contents.find("NewKey") == std::string::npos);
        }

        const char* widePath = "/tmp/linvx-smoke-wide.ini";
        std::filesystem::remove(widePath);
        CHECK(WritePrivateProfileStringW(
                  reinterpret_cast<const std::uint16_t*>(u"WIDE"),
                  reinterpret_cast<const std::uint16_t*>(u"Text"),
                  reinterpret_cast<const std::uint16_t*>(u"h\u00e9llo"),
                  reinterpret_cast<const std::uint16_t*>(u"/tmp/linvx-smoke-wide.ini")) == 1);
        std::uint16_t wideBuffer[32]{};
        GetPrivateProfileStringW(
            reinterpret_cast<const std::uint16_t*>(u"WIDE"),
            reinterpret_cast<const std::uint16_t*>(u"Text"),
            reinterpret_cast<const std::uint16_t*>(u"fallback"), wideBuffer, 32,
            reinterpret_cast<const std::uint16_t*>(u"/tmp/linvx-smoke-wide.ini"));
        CHECK(std::u16string(reinterpret_cast<const char16_t*>(wideBuffer)) == u"h\u00e9llo");
        std::filesystem::remove(widePath);
        std::filesystem::remove(iniPath);
    }

    // TLS: index 0 reserved, LastError cleared on read, generation checked.
    const DWORD slot = TlsAlloc();
    CHECK(slot != 0xffffffffu && slot != 0);
    CHECK(TlsSetValue(slot, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234))) == 1);
    SetLastError(999);
    CHECK(TlsGetValue(slot) == reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234)));
    CHECK(GetLastError() == 0);
    CHECK(TlsFree(0) == 0 && GetLastError() == 87);
    CHECK(TlsGetValue(0xffffffffu) == nullptr && GetLastError() == 87);

    // FLS: index 0 prohibited; callbacks run on FlsFree and thread exit.
    {
        const DWORD fls = FlsAlloc(reinterpret_cast<void*>(&smokeFlsCallback));
        CHECK(fls != 0xffffffffu && fls != 0);
        CHECK(FlsFree(0) == 0 && GetLastError() == 87);
        CHECK(FlsSetValue(0, reinterpret_cast<void*>(1)) == 0 && GetLastError() == 87);
        CHECK(FlsSetValue(fls, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x5678))) == 1);
        SetLastError(999);
        CHECK(FlsGetValue(fls) == reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x5678)));
        CHECK(GetLastError() == 0);
        std::atomic<int> threadSet{0};
        std::thread flsRunner([&] {
            linvx::win32::Teb32* teb = linvx::win32::beginWinThread();
            threadSet.store(FlsSetValue(fls, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1111))));
            linvx::win32::endWinThread(teb);
        });
        flsRunner.join();
        CHECK(threadSet.load() == 1);
        CHECK(g_flsCallbackCount.load() == 1);
        CHECK(g_flsCallbackValue.load() ==
              reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1111)));
        CHECK(FlsSetValue(fls, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2222))) == 1);
        CHECK(FlsFree(fls) == 1);
        CHECK(g_flsCallbackCount.load() == 2);
        CHECK(g_flsCallbackValue.load() ==
              reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2222)));
        CHECK(FlsFree(fls) == 0 && GetLastError() == 87);
    }

    // Critical section (recursive on the same thread).
    alignas(8) unsigned char crit[24]{};
    InitializeCriticalSection(crit);
    CHECK(*reinterpret_cast<std::uint32_t*>(crit + 16) == 0); // LockSemaphore untouched
    EnterCriticalSection(crit);
    CHECK(*reinterpret_cast<std::uint32_t*>(crit + 16) == 0);
    CHECK(TryEnterCriticalSection(crit) == 1);
#ifdef LINVX_FREEZE_DIAGNOSTICS
    {
        linvx::win32::HeldCritSection held[8]{};
        const int heldCount = linvx::win32::snapshotHeldCriticalSections(held, 8);
        bool found = false;
        for (int i = 0; i < heldCount; ++i) {
            if (held[i].cs == reinterpret_cast<std::uintptr_t>(crit) &&
                held[i].ownerTid == GetCurrentThreadId() && held[i].depth == 2) {
                found = true;
            }
        }
        CHECK(found);
    }
#endif
    LeaveCriticalSection(crit);
    CHECK(*reinterpret_cast<std::uint32_t*>(crit + 16) == 0);
    LeaveCriticalSection(crit);
    DeleteCriticalSection(crit);

    // Contended critical section and sharded allocation registry across threads.
    {
        alignas(8) unsigned char sharedCrit[24]{};
        InitializeCriticalSection(sharedCrit);
        std::atomic<int> counter{0};
        std::atomic<bool> allocOk{true};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < 1000; ++i) {
                    EnterCriticalSection(sharedCrit);
                    counter.fetch_add(1, std::memory_order_relaxed);
                    LeaveCriticalSection(sharedCrit);
                    void* p = HeapAlloc(GetProcessHeap(), 0, static_cast<std::size_t>(16 + t + i % 64));
                    if (p == nullptr || HeapFree(GetProcessHeap(), 0, p) != 1) {
                        allocOk.store(false);
                    }
                }
            });
        }
        for (auto& worker : workers) worker.join();
        CHECK(counter.load() == 4000);
        CHECK(allocOk.load());
        DeleteCriticalSection(sharedCrit);
    }

#ifdef LINVX_FREEZE_DIAGNOSTICS
    // Cross-thread critical-section ownership tracking (used by SIGUSR1 dumps).
    {
        alignas(8) unsigned char sharedCrit[24]{};
        InitializeCriticalSection(sharedCrit);
        std::atomic<bool> locked{false};
        std::atomic<bool> release{false};
        std::atomic<DWORD> ownerTid{0};
        std::thread holder([&] {
            EnterCriticalSection(sharedCrit);
            ownerTid.store(GetCurrentThreadId());
            locked.store(true);
            while (!release.load()) {
                Sleep(1);
            }
            LeaveCriticalSection(sharedCrit);
        });
        while (!locked.load()) {
            Sleep(1);
        }
        linvx::win32::HeldCritSection held[16]{};
        const int heldCount = linvx::win32::snapshotHeldCriticalSections(held, 16);
        bool found = false;
        for (int i = 0; i < heldCount; ++i) {
            if (held[i].cs == reinterpret_cast<std::uintptr_t>(sharedCrit) &&
                held[i].ownerTid == ownerTid.load() && held[i].depth == 1) {
                found = true;
            }
        }
        CHECK(found);
        release.store(true);
        holder.join();
        DeleteCriticalSection(sharedCrit);
    }
#endif

    // Event + wait.
    HANDLE event = CreateEventA(nullptr, 1, 0, nullptr);
    CHECK(event != nullptr);
    CHECK(WaitForSingleObject(event, 0) == 258); // WAIT_TIMEOUT
    const DWORD waitStart = GetTickCount();
    CHECK(WaitForSingleObject(event, 40) == 258); // timed wait must actually block
    CHECK(GetTickCount() - waitStart >= 25);
    CHECK(SetEvent(event) == 1);
    CHECK(WaitForSingleObject(event, 0) == 0); // WAIT_OBJECT_0
    CHECK(SetEvent(event) == 1);
    CHECK(ResetEvent(event) == 1);
    CHECK(WaitForSingleObject(event, 0) == 258);

    // Auto-reset events, wait-any/wait-all, validation and abandoned mutexes.
    HANDLE autoEvent = CreateEventA(nullptr, 0, 1, nullptr);
    CHECK(autoEvent != nullptr);
    CHECK(WaitForSingleObject(autoEvent, 0) == 0);
    CHECK(WaitForSingleObject(autoEvent, 0) == 258);
    CHECK(SetEvent(event) == 1);
    CHECK(SetEvent(autoEvent) == 1);
    HANDLE multiHandles[2] = {autoEvent, event};
    CHECK(WaitForMultipleObjects(2, multiHandles, 1, 0) == 0);
    CHECK(WaitForSingleObject(autoEvent, 0) == 258);
    CHECK(WaitForSingleObject(event, 0) == 0);
    CHECK(SetEvent(autoEvent) == 1);
    CHECK(WaitForMultipleObjects(2, multiHandles, 0, 0) == 0);
    CHECK(WaitForSingleObject(autoEvent, 0) == 258);
    HANDLE manyHandles[65]{};
    CHECK(WaitForMultipleObjects(0, multiHandles, 0, 0) == 0xffffffffu && GetLastError() == 87);
    CHECK(WaitForMultipleObjects(65, manyHandles, 0, 0) == 0xffffffffu && GetLastError() == 87);
    HANDLE invalidHandle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x123456));
    CHECK(WaitForSingleObject(invalidHandle, 0) == 0xffffffffu && GetLastError() == 6);
    CHECK(WaitForMultipleObjects(1, &invalidHandle, 0, 0) == 0xffffffffu && GetLastError() == 6);
    CHECK(CloseHandle(autoEvent) == 1);
    CHECK(CloseHandle(event) == 1);

    HANDLE mutex = CreateMutexA(nullptr, 0, nullptr);
    CHECK(mutex != nullptr);
    CHECK(WaitForSingleObject(mutex, 0) == 0);
    CHECK(WaitForSingleObject(mutex, 0) == 0); // recursive
    CHECK(ReleaseMutex(mutex) == 1);
    CHECK(ReleaseMutex(mutex) == 1);
    CHECK(ReleaseMutex(mutex) == 0 && GetLastError() == 288);
    {
        // A thread exiting while owning a mutex leaves it abandoned once.
        HANDLE abandonedMutex = CreateMutexA(nullptr, 0, nullptr);
        CHECK(abandonedMutex != nullptr);
        DWORD ownerTid = 0;
        HANDLE ownerThread = CreateThread(nullptr, 0, &smokeMutexOwner, abandonedMutex, 0,
                                          &ownerTid);
        CHECK(ownerThread != nullptr && ownerTid != 0);
        CHECK(WaitForSingleObject(ownerThread, 0xffffffffu) == 0);
        CHECK(CloseHandle(ownerThread) == 1);
        CHECK(WaitForSingleObject(abandonedMutex, 0) == 0x80); // WAIT_ABANDONED
        CHECK(ReleaseMutex(abandonedMutex) == 1);
        CHECK(CloseHandle(abandonedMutex) == 1);
    }
    CHECK(CloseHandle(mutex) == 1);

    HANDLE semaphore = CreateSemaphoreA(nullptr, 1, 2, nullptr);
    CHECK(semaphore != nullptr);
    CHECK(WaitForSingleObject(semaphore, 0) == 0);
    CHECK(WaitForSingleObject(semaphore, 0) == 258);
    std::int32_t previousCount = -1;
    CHECK(ReleaseSemaphore(semaphore, 2, &previousCount) == 1 && previousCount == 0);
    CHECK(ReleaseSemaphore(semaphore, 1, &previousCount) == 0 && GetLastError() == 298);
    CHECK(WaitForSingleObject(semaphore, 0) == 0);
    CHECK(WaitForSingleObject(semaphore, 0) == 0);
    CHECK(WaitForSingleObject(semaphore, 0) == 258);
    CHECK(CloseHandle(semaphore) == 1);

    // SRW shared/exclusive locks and condition variables.
    {
        std::uintptr_t srw = 0;
        InitializeSRWLock(&srw);
        CHECK(TryAcquireSRWLockExclusive(&srw) == 1);
        CHECK(TryAcquireSRWLockExclusive(&srw) == 0);
        CHECK(TryAcquireSRWLockShared(&srw) == 0);
        ReleaseSRWLockExclusive(&srw);
        CHECK(TryAcquireSRWLockShared(&srw) == 1);
        CHECK(TryAcquireSRWLockShared(&srw) == 1);
        CHECK(TryAcquireSRWLockExclusive(&srw) == 0);
        ReleaseSRWLockShared(&srw);
        ReleaseSRWLockShared(&srw);
        CHECK(TryAcquireSRWLockExclusive(&srw) == 1);
        ReleaseSRWLockExclusive(&srw);

        std::uintptr_t cv = 0;
        InitializeConditionVariable(&cv);
        std::uintptr_t cvSrw = 0;
        InitializeSRWLock(&cvSrw);
        AcquireSRWLockShared(&cvSrw);
        const DWORD cvStart = GetTickCount();
        CHECK(SleepConditionVariableSRW(&cv, &cvSrw, 25, 1) == 0 && GetLastError() == 1460);
        CHECK(GetTickCount() - cvStart >= 10);
        CHECK(TryAcquireSRWLockExclusive(&cvSrw) == 0); // shared mode reacquired
        CHECK(TryAcquireSRWLockShared(&cvSrw) == 1);
        ReleaseSRWLockShared(&cvSrw);
        ReleaseSRWLockShared(&cvSrw);

        std::uintptr_t cv2 = 0;
        std::uintptr_t cvSrw2 = 0;
        InitializeConditionVariable(&cv2);
        InitializeSRWLock(&cvSrw2);
        AcquireSRWLockExclusive(&cvSrw2);
        std::atomic<bool> helperEntered{false};
        std::thread waker([&] {
            AcquireSRWLockExclusive(&cvSrw2);
            helperEntered.store(true);
            WakeConditionVariable(&cv2);
            ReleaseSRWLockExclusive(&cvSrw2);
        });
        Sleep(5);
        CHECK(SleepConditionVariableSRW(&cv2, &cvSrw2, 1000, 0) == 1);
        CHECK(helperEntered.load());
        CHECK(TryAcquireSRWLockExclusive(&cvSrw2) == 0);
        ReleaseSRWLockExclusive(&cvSrw2);
        waker.join();
    }
    {
        alignas(8) unsigned char cvCrit[24]{};
        InitializeCriticalSection(cvCrit);
        std::uintptr_t cv = 0;
        InitializeConditionVariable(&cv);
        EnterCriticalSection(cvCrit);
        const DWORD start = GetTickCount();
        CHECK(SleepConditionVariableCS(&cv, cvCrit, 25) == 0 && GetLastError() == 1460);
        CHECK(GetTickCount() - start >= 10);
        std::atomic<bool> helperEntered{false};
        std::thread waker([&] {
            EnterCriticalSection(cvCrit);
            helperEntered.store(true);
            WakeAllConditionVariable(&cv);
            LeaveCriticalSection(cvCrit);
        });
        Sleep(5);
        CHECK(SleepConditionVariableCS(&cv, cvCrit, 1000) == 1);
        CHECK(helperEntered.load());
        LeaveCriticalSection(cvCrit);
        waker.join();
        DeleteCriticalSection(cvCrit);
    }

    // Waitable timer and Windows 10 MHz performance counter.
    {
        HANDLE timer = CreateWaitableTimerW(nullptr, 1, nullptr);
        CHECK(timer != nullptr);
        std::int64_t due = -30'0000; // relative -30 ms
        CHECK(SetWaitableTimer(timer, &due, 0, nullptr, nullptr, 0) == 1);
        const DWORD timerStart = GetTickCount();
        CHECK(WaitForSingleObject(timer, 1000) == 0);
        CHECK(GetTickCount() - timerStart >= 15);
        CHECK(CloseHandle(timer) == 1);
        std::int64_t frequency = 0, first = 0, second = 0;
        CHECK(QueryPerformanceFrequency(&frequency) == 1 && frequency == 10'000'000);
        CHECK(QueryPerformanceCounter(&first) == 1);
        Sleep(10);
        CHECK(QueryPerformanceCounter(&second) == 1 && second > first);
    }

    // Thread.
    int value = 0;
    DWORD tid = 0;
    HANDLE thread = CreateThread(nullptr, 0, &smokeThread, &value, 0, &tid);
    CHECK(thread != nullptr);
    CHECK(WaitForSingleObject(thread, 0xffffffffu) == 0);
    DWORD exitCode = 0;
    CHECK(GetExitCodeThread(thread, &exitCode) == 1 && exitCode == 42 && value == 7);
    CHECK(g_threadTebOk);
    CHECK(CloseHandle(thread) == 1);

    // Module handles / GetProcAddress.
    void* kernel32 = GetModuleHandleA("kernel32.dll");
    CHECK(kernel32 != nullptr);
    CHECK(GetProcAddress(static_cast<HANDLE>(kernel32), "Sleep") != nullptr);
    CHECK(GetProcAddress(static_cast<HANDLE>(kernel32), "Sleep") ==
          win32::resolve("kernel32.dll", sleepFn));

    // USER32/GDI32 (headless): classes, windows, text, messages, DCs.
    {
        ImportFunction createFn;
        createFn.name = "CreateWindowExA";
        CHECK(win32::resolve("user32.dll", createFn) != nullptr);
        ImportFunction capsFn;
        capsFn.name = "GetDeviceCaps";
        CHECK(win32::resolve("gdi32.dll", capsFn) != nullptr);

        SmokeWndClassA wc{};
        wc.proc = &smokeWndProc;
        wc.className = "SmokeClass";
        CHECK(RegisterClassA(&wc) != 0);

        void* hwnd = CreateWindowExA(0, "SmokeClass", "Title", 0x80000000u, 0, 0, 640, 480,
                                     nullptr, nullptr, nullptr, nullptr);
        CHECK(hwnd != nullptr && IsWindow(hwnd) == 1);
        CHECK(SetWindowTextA(hwnd, "Hello") == 1);
        char text[32]{};
        CHECK(GetWindowTextA(hwnd, text, sizeof(text)) == 5 && std::strcmp(text, "Hello") == 0);
        SmokeRect client{};
        CHECK(GetClientRect(hwnd, &client) == 1 && client.right == 640 && client.bottom == 480);
        CHECK(ShowWindow(hwnd, 5) == 0 && IsWindowVisible(hwnd) == 1); // SW_SHOW
        SmokeMsg queued{};
        while (PeekMessageA(&queued, nullptr, 0, 0, 1) == 1) {} // drain WM_SHOWWINDOW/WM_SIZE

        CHECK(PostMessageA(hwnd, 0x0401, 0, 0) == 1);
        SmokeMsg msg{};
        CHECK(PeekMessageA(&msg, nullptr, 0, 0, 0) == 1 && msg.message == 0x0401); // no remove
        CHECK(DispatchMessageA(&msg) == 123);
        CHECK(PeekMessageA(&msg, nullptr, 0, 0, 1) == 1);  // PM_REMOVE
        CHECK(PeekMessageA(&msg, nullptr, 0, 0, 1) == 0);  // queue empty now

        void* dc = GetDC(hwnd);
        CHECK(dc != nullptr && GetDeviceCaps(dc, 12) == 32); // BITSPIXEL
        CHECK(ReleaseDC(hwnd, dc) == 1);
        CHECK(GetSystemMetrics(0) == 1920); // SM_CXSCREEN

        CHECK(DestroyWindow(hwnd) == 1);
        CHECK(IsWindow(hwnd) == 0);

        // DXVK-native resolver: d3d9's only GTA IV import comes from the
        // vendored 32-bit libdxvk_d3d9.so.
        ImportFunction d3dFn;
        d3dFn.name = "Direct3DCreate9";
        CHECK(win32::resolve("d3d9.dll", d3dFn) != nullptr);

        // SDL windows: with useSdlWindows on, CreateWindowEx makes a real
        // SDL window (HWND == SDL_Window* for DXVK) when a display exists,
        // and silently stays headless otherwise. Either way it must work.
        win32::init(win32::Context{.loader = nullptr,
                                   .exePath = "smoke.exe",
                                   .commandLine = "smoke.exe",
                                   .wrapNative = false,
                                   .useSdlWindows = true,
                                   .windowed = true});
        void* sdlHwnd = CreateWindowExA(0, "SmokeClass", "SDL", 0x80000000u, 0, 0, 320, 200,
                                        nullptr, nullptr, nullptr, nullptr);
        CHECK(sdlHwnd != nullptr && IsWindow(sdlHwnd) == 1);
#ifdef LINVX_HAVE_SDL2
        if (SDL_WasInit(SDL_INIT_VIDEO) != 0) {
            SDL_Window* sdlWindow = static_cast<SDL_Window*>(sdlHwnd);
            const Uint32 sdlWindowId = SDL_GetWindowID(sdlWindow);
            CHECK(sdlWindowId != 0);
            auto drainMessages = [&]() {
                SmokeMsg queued{};
                while (PeekMessageA(&queued, nullptr, 0, 0, 1) == 1) {}
            };
            auto pushKey = [&](SDL_Scancode scancode, bool down, bool repeat = false) {
                SDL_Event ev{};
                ev.type = down ? SDL_KEYDOWN : SDL_KEYUP;
                ev.key.timestamp = SDL_GetTicks();
                ev.key.windowID = sdlWindowId;
                ev.key.state = down ? SDL_PRESSED : SDL_RELEASED;
                ev.key.repeat = repeat ? 1 : 0;
                ev.key.keysym.scancode = scancode;
                ev.key.keysym.sym = SDL_GetKeyFromScancode(scancode);
                CHECK(SDL_PushEvent(&ev) == 1);
            };
            auto waitMessage = [&](DWORD expected, SmokeMsg* out) -> bool {
                SmokeMsg msg{};
                for (int i = 0; i < 32; ++i) {
                    if (PeekMessageA(&msg, nullptr, 0, 0, 1) != 1) break;
                    if (msg.message == expected) {
                        if (out != nullptr) *out = msg;
                        return true;
                    }
                }
                return false;
            };
            auto user32Proc = [](const char* name) -> void* {
                ImportFunction fn;
                fn.name = name;
                return win32::resolve("user32.dll", fn);
            };

            drainMessages();
            pushKey(SDL_SCANCODE_UP, true);
            pushKey(SDL_SCANCODE_UP, false);
            SmokeMsg upDown{};
            SmokeMsg upUp{};
            CHECK(waitMessage(0x0100u, &upDown));
            CHECK(upDown.wParam == 0x26);
            std::uint32_t lp = static_cast<std::uint32_t>(upDown.lParam);
            CHECK(((lp >> 16) & 0xFFu) == 0x48u);
            CHECK((lp & (1u << 24)) != 0);
            CHECK((lp & ((1u << 30) | (1u << 31))) == 0);
            CHECK(waitMessage(0x0101u, &upUp));
            lp = static_cast<std::uint32_t>(upUp.lParam);
            CHECK(upUp.wParam == 0x26 && ((lp >> 16) & 0xFFu) == 0x48u);
            CHECK((lp & ((1u << 30) | (1u << 31))) == ((1u << 30) | (1u << 31)));

            pushKey(SDL_SCANCODE_RETURN, true);
            pushKey(SDL_SCANCODE_RETURN, false);
            SmokeMsg keyMsg{};
            CHECK(waitMessage(0x0100u, &keyMsg));
            lp = static_cast<std::uint32_t>(keyMsg.lParam);
            CHECK(keyMsg.wParam == 0x0D && ((lp >> 16) & 0xFFu) == 0x1Cu &&
                  (lp & (1u << 24)) == 0);
            drainMessages();
            pushKey(SDL_SCANCODE_LCTRL, true);
            pushKey(SDL_SCANCODE_LCTRL, false);
            CHECK(waitMessage(0x0100u, &keyMsg));
            lp = static_cast<std::uint32_t>(keyMsg.lParam);
            CHECK(keyMsg.wParam == 0xA2 && ((lp >> 16) & 0xFFu) == 0x1Du &&
                  (lp & (1u << 24)) == 0);
            drainMessages();
            pushKey(SDL_SCANCODE_RCTRL, true);
            pushKey(SDL_SCANCODE_RCTRL, false);
            CHECK(waitMessage(0x0100u, &keyMsg));
            lp = static_cast<std::uint32_t>(keyMsg.lParam);
            CHECK(keyMsg.wParam == 0xA3 && ((lp >> 16) & 0xFFu) == 0x1Du &&
                  (lp & (1u << 24)) != 0);
            drainMessages();
            pushKey(SDL_SCANCODE_KP_DIVIDE, true);
            pushKey(SDL_SCANCODE_KP_DIVIDE, false);
            CHECK(waitMessage(0x0100u, &keyMsg));
            lp = static_cast<std::uint32_t>(keyMsg.lParam);
            CHECK(keyMsg.wParam == 0x6F && ((lp >> 16) & 0xFFu) == 0x35u &&
                  (lp & (1u << 24)) != 0);
            drainMessages();
            pushKey(SDL_SCANCODE_F24, true);
            pushKey(SDL_SCANCODE_F24, false);
            CHECK(waitMessage(0x0100u, &keyMsg));
            lp = static_cast<std::uint32_t>(keyMsg.lParam);
            CHECK(keyMsg.wParam == 0x87 && ((lp >> 16) & 0xFFu) == 0x76u &&
                  (lp & (1u << 24)) == 0);
            drainMessages();

            pushKey(SDL_SCANCODE_LALT, true);
            CHECK(waitMessage(0x0104u, &keyMsg) && keyMsg.wParam == 0xA4);
            pushKey(SDL_SCANCODE_LALT, false);
            CHECK(waitMessage(0x0105u, &keyMsg) && keyMsg.wParam == 0xA4);
            pushKey(SDL_SCANCODE_F10, true);
            CHECK(waitMessage(0x0104u, &keyMsg) && keyMsg.wParam == 0x79);
            pushKey(SDL_SCANCODE_F10, false);
            CHECK(waitMessage(0x0105u, &keyMsg) && keyMsg.wParam == 0x79);
            drainMessages();

            pushKey(SDL_SCANCODE_A, true);
            auto getAsyncKeyState =
                reinterpret_cast<short(WINAPI*)(int)>(user32Proc("GetAsyncKeyState"));
            CHECK(getAsyncKeyState != nullptr && (getAsyncKeyState('A') & 0x8000) != 0);
            drainMessages();
            pushKey(SDL_SCANCODE_A, false);
            // Repress so the queued message is a fresh WM_KEYDOWN for translation.
            pushKey(SDL_SCANCODE_A, true);
            SmokeMsg aDown{};
            CHECK(waitMessage(0x0100u, &aDown) && aDown.wParam == 'A');
            auto translateMessage =
                reinterpret_cast<BOOL(WINAPI*)(const SmokeMsg*)>(user32Proc("TranslateMessage"));
            CHECK(translateMessage != nullptr && translateMessage(&aDown) == 1);
            SmokeMsg charMsg{};
            CHECK(waitMessage(0x0102u, &charMsg) && charMsg.wParam == 'a');
            pushKey(SDL_SCANCODE_A, false);
            drainMessages();

            // Keypad comma shares the base scan code but is an extended key.
            pushKey(SDL_SCANCODE_KP_COMMA, true);
            pushKey(SDL_SCANCODE_KP_COMMA, false);
            CHECK(waitMessage(0x0100u, &keyMsg));
            lp = static_cast<std::uint32_t>(keyMsg.lParam);
            CHECK(keyMsg.wParam == 0xBC && ((lp >> 16) & 0xFFu) == 0x33u &&
                  (lp & (1u << 24)) != 0);
            drainMessages();

            SDL_Event wheel{};
            wheel.type = SDL_MOUSEWHEEL;
            wheel.wheel.timestamp = SDL_GetTicks();
            wheel.wheel.windowID = sdlWindowId;
            wheel.wheel.y = 1;
            wheel.wheel.x = 0;
            wheel.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
            wheel.wheel.preciseY = 1.0f;
            CHECK(SDL_PushEvent(&wheel) == 1);
            SmokeMsg wheelMsg{};
            CHECK(waitMessage(0x020Au, &wheelMsg));
            CHECK(static_cast<std::int16_t>((wheelMsg.wParam >> 16) & 0xFFFFu) == 120);
            wheel.wheel.y = 0;
            wheel.wheel.x = 1;
            wheel.wheel.preciseX = 1.0f;
            CHECK(SDL_PushEvent(&wheel) == 1);
            CHECK(waitMessage(0x020Eu, &wheelMsg));
            CHECK(static_cast<std::int16_t>((wheelMsg.wParam >> 16) & 0xFFFFu) == 120);
            drainMessages();

            const SDL_JoystickGUID virtualGuid =
                SDL_JoystickGetGUIDFromString("03000000deadbeef0000000000000000");
            char guidString[64]{};
            SDL_GUIDToString(virtualGuid, guidString, sizeof(guidString));
            char mapping[1024]{};
            std::snprintf(
                mapping, sizeof(mapping),
                "%s,LInVx Virtual,a:b0,b:b1,x:b2,y:b3,back:b4,guide:b5,start:b6,"
                "leftstick:b7,rightstick:b8,leftshoulder:b9,rightshoulder:b10,"
                "dpup:b11,dpdown:b12,dpleft:b13,dpright:b14,misc1:b15,paddle1:b16,"
                "paddle2:b17,paddle3:b18,paddle4:b19,touchpad:b20,leftx:a0,lefty:a1,"
                "rightx:a2,righty:a3,lefttrigger:a4,righttrigger:a5,",
                guidString);
            CHECK(SDL_GameControllerAddMapping(mapping) >= 0);
            SDL_VirtualJoystickDesc desc{};
            desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
            desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
            desc.naxes = 6;
            desc.nbuttons = 21;
            desc.nhats = 0;
            desc.vendor_id = 0xdead;
            desc.product_id = 0xbeef;
            desc.name = "LInVx Virtual";
            desc.button_mask = 0xFFFFFFFFu;
            desc.axis_mask = (1u << 6) - 1u;
            const int virtualIndex = SDL_JoystickAttachVirtualEx(&desc);
            CHECK(virtualIndex >= 0);
            win32::pumpSdlInput();
            win32::HostControllerInfo controllerInfo{};
            bool foundVirtual = false;
            for (std::size_t i = 0; i < win32::hostControllerCount(); ++i) {
                win32::HostControllerInfo info{};
                if (win32::hostControllerRead(i, &info, nullptr) &&
                    std::strstr(info.name, "LInVx Virtual") != nullptr) {
                    controllerInfo = info;
                    foundVirtual = true;
                    break;
                }
            }
            CHECK(foundVirtual && controllerInfo.xinputSlot < 4);

            auto pushControllerAxis = [&](Uint8 axis, Sint16 value) {
                SDL_Event ev{};
                ev.type = SDL_CONTROLLERAXISMOTION;
                ev.caxis.timestamp = SDL_GetTicks();
                ev.caxis.which = static_cast<SDL_JoystickID>(controllerInfo.instanceId);
                ev.caxis.axis = axis;
                ev.caxis.value = value;
                CHECK(SDL_PushEvent(&ev) == 1);
            };
            auto pushControllerButton = [&](Uint8 button, bool down) {
                SDL_Event ev{};
                ev.type = down ? SDL_CONTROLLERBUTTONDOWN : SDL_CONTROLLERBUTTONUP;
                ev.cbutton.timestamp = SDL_GetTicks();
                ev.cbutton.which = static_cast<SDL_JoystickID>(controllerInfo.instanceId);
                ev.cbutton.button = button;
                ev.cbutton.state = down ? SDL_PRESSED : SDL_RELEASED;
                CHECK(SDL_PushEvent(&ev) == 1);
            };
            pushControllerAxis(SDL_CONTROLLER_AXIS_LEFTX, 16384);
            pushControllerAxis(SDL_CONTROLLER_AXIS_LEFTY, -16384);
            pushControllerAxis(SDL_CONTROLLER_AXIS_TRIGGERLEFT, 32767);
            pushControllerButton(SDL_CONTROLLER_BUTTON_A, true);
            win32::pumpSdlInput();
            win32::HostControllerState controllerState{};
            CHECK(win32::hostControllerReadByInstance(controllerInfo.instanceId, nullptr,
                                                       &controllerState));
            CHECK(controllerState.axes[win32::kHostAxisLeftX] == 16384);
            CHECK(controllerState.axes[win32::kHostAxisLeftY] == -16384);
            CHECK(controllerState.axes[win32::kHostAxisLeftTrigger] == 32767);
            CHECK((controllerState.buttons &
                   win32::hostControllerButtonBit(win32::kHostButtonA)) != 0);

            // DirectInput controller enumeration, state, properties, and buffering.
            ImportFunction diFn;
            diFn.name = "DirectInput8Create";
            auto directInputCreate =
                reinterpret_cast<HRESULT(WINAPI*)(void*, DWORD, const void*, void**, void*)>(
                    win32::resolve("dinput8.dll", diFn));
            CHECK(directInputCreate != nullptr);
            const unsigned char iidDirectInput8A[16] = {
                0x30, 0x80, 0x79, 0xbf, 0x3a, 0x48, 0xa2, 0x4d,
                0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00,
            };
            void* directInput = nullptr;
            CHECK(directInputCreate(nullptr, 0x0800, iidDirectInput8A, &directInput, nullptr) == 0 &&
                  directInput != nullptr);
            auto** diVtable = *static_cast<void***>(directInput);
            using DiEnumDevicesFn = HRESULT(WINAPI*)(void*, DWORD, void*, void*, DWORD);
            using DiCreateDeviceFn = HRESULT(WINAPI*)(void*, const void*, void**, void*);
            using DiAcquireFn = HRESULT(WINAPI*)(void*);
            using DiSetDataFormatFn = HRESULT(WINAPI*)(void*, const void*);
            using DiGetStateFn = HRESULT(WINAPI*)(void*, DWORD, void*);
            using DiGetDataFn = HRESULT(WINAPI*)(void*, DWORD, void*, DWORD*, DWORD);
            using DiPropertyFn = HRESULT(WINAPI*)(void*, const void*, void*);
            auto enumDevices = reinterpret_cast<DiEnumDevicesFn>(diVtable[4]);
            SmokeDiEnumState enumState{};
            CHECK(enumDevices(directInput, 4, reinterpret_cast<void*>(&smokeDiEnumCallback),
                              &enumState, 0) == 0);
            CHECK(enumState.foundVirtual);
            auto createDevice = reinterpret_cast<DiCreateDeviceFn>(diVtable[3]);
            void* diDevice = nullptr;
            CHECK(createDevice(directInput, enumState.instanceGuid, &diDevice, nullptr) == 0 &&
                  diDevice != nullptr);
            auto** deviceVtable = *static_cast<void***>(diDevice);

            struct SmokeDiGuid { unsigned char data[16]; };
            const SmokeDiGuid guidXAxis{{
                0xe0, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
                0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
            }};
            const SmokeDiGuid guidButton{{
                0xf0, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
                0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
            }};
            struct SmokeObjectFormat {
                const void* guid;
                DWORD offset;
                DWORD type;
                DWORD flags;
            };
            struct SmokeDataFormat {
                DWORD size;
                DWORD objectSize;
                DWORD flags;
                DWORD dataSize;
                DWORD objectCount;
                const SmokeObjectFormat* objects;
            };
            const SmokeObjectFormat objectFormats[2] = {
                {&guidXAxis, 0, 0x80000002u, 0},
                {&guidButton, 4, 0x8000000Cu, 0},
            };
            const SmokeDataFormat dataFormat{24, 16, 1, 8, 2, objectFormats};
            auto setDataFormat = reinterpret_cast<DiSetDataFormatFn>(deviceVtable[11]);
            auto acquire = reinterpret_cast<DiAcquireFn>(deviceVtable[7]);
            auto getDeviceState = reinterpret_cast<DiGetStateFn>(deviceVtable[9]);
            auto getDeviceData = reinterpret_cast<DiGetDataFn>(deviceVtable[10]);
            auto setProperty = reinterpret_cast<DiPropertyFn>(deviceVtable[6]);
            auto getProperty = reinterpret_cast<DiPropertyFn>(deviceVtable[5]);
            CHECK(setDataFormat(diDevice, &dataFormat) == 0);
            CHECK(acquire(diDevice) == 0);
            struct SmokeControllerState {
                DWORD axis;
                std::uint8_t button;
                std::uint8_t padding[3];
            };
            SmokeControllerState diState{};
            CHECK(getDeviceState(diDevice, sizeof(diState), &diState) == 0);
            CHECK(diState.axis == 49152u && diState.button == 0x80u);

            struct SmokePropHeader {
                DWORD size;
                DWORD headerSize;
                DWORD object;
                DWORD how;
            };
            struct SmokePropRange {
                SmokePropHeader header;
                std::int32_t minimum;
                std::int32_t maximum;
            };
            struct SmokePropDword {
                SmokePropHeader header;
                DWORD data;
            };
            const void* rangeProperty = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(4));
            SmokePropRange range{{24, 16, 0, 1}, -1000, 1000};
            CHECK(setProperty(diDevice, rangeProperty, &range) == 0);
            SmokePropRange queriedRange{{24, 16, 0, 1}, 0, 0};
            CHECK(getProperty(diDevice, rangeProperty, &queriedRange) == 0);
            CHECK(queriedRange.minimum == -1000 && queriedRange.maximum == 1000);
            SmokeControllerState rangedState{};
            CHECK(getDeviceState(diDevice, sizeof(rangedState), &rangedState) == 0);
            CHECK(rangedState.axis == 500u);

            const void* bufferProperty =
                reinterpret_cast<const void*>(static_cast<std::uintptr_t>(1));
            SmokePropDword bufferDword{{20, 16, 0, 0}, 8};
            CHECK(setProperty(diDevice, bufferProperty, &bufferDword) == 0);
            SmokePropDword queriedBuffer{{20, 16, 0, 0}, 0};
            CHECK(getProperty(diDevice, bufferProperty, &queriedBuffer) == 0 &&
                  queriedBuffer.data == 8);
            pushControllerButton(SDL_CONTROLLER_BUTTON_A, false);
            win32::pumpSdlInput();
            CHECK(acquire(diDevice) == 0);
            pushControllerButton(SDL_CONTROLLER_BUTTON_A, true);
            struct SmokeObjectData {
                DWORD offset;
                DWORD data;
                DWORD timestamp;
                DWORD sequence;
                std::uintptr_t appData;
            };
            static_assert(sizeof(SmokeObjectData) == 20);
            SmokeObjectData buffered[4]{};
            DWORD bufferedCount = 4;
            CHECK(getDeviceData(diDevice, sizeof(SmokeObjectData), buffered, &bufferedCount, 0) == 0);
            CHECK(bufferedCount >= 1 && buffered[0].offset == 4 && (buffered[0].data & 0x80u) != 0);
            bufferedCount = 4;
            CHECK(getDeviceData(diDevice, sizeof(SmokeObjectData), buffered, &bufferedCount, 0) == 0);
            CHECK(bufferedCount == 0);

            auto releaseDevice =
                reinterpret_cast<std::uint32_t(WINAPI*)(void*)>(deviceVtable[2]);
            CHECK(releaseDevice(diDevice) == 0);

            // Standard-style mouse format uses DIDFT_ANYINSTANCE for button arrays.
            const SmokeDiGuid guidYAxis{{
                0xe1, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
                0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
            }};
            const SmokeDiGuid guidZAxis{{
                0xe2, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
                0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
            }};
            const SmokeDiGuid guidSysMouse{{
                0x60, 0x2b, 0x1d, 0x6f, 0xa0, 0xd5, 0xcf, 0x11,
                0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
            }};
            const SmokeObjectFormat mouseObjects[11] = {
                {&guidXAxis, 0, 0x80000002u, 0},
                {&guidYAxis, 4, 0x80000002u, 0},
                {&guidZAxis, 8, 0x80000002u, 0},
                {&guidButton, 12, 0x80FFFF0Cu, 0},
                {&guidButton, 13, 0x80FFFF0Cu, 0},
                {&guidButton, 14, 0x80FFFF0Cu, 0},
                {&guidButton, 15, 0x80FFFF0Cu, 0},
                {&guidButton, 16, 0x80FFFF0Cu, 0},
                {&guidButton, 17, 0x80FFFF0Cu, 0},
                {&guidButton, 18, 0x80FFFF0Cu, 0},
                {&guidButton, 19, 0x80FFFF0Cu, 0},
            };
            const SmokeDataFormat mouseFormat{24, 16, 1, 20, 11, mouseObjects};
            void* diMouse = nullptr;
            CHECK(createDevice(directInput, guidSysMouse.data, &diMouse, nullptr) == 0 &&
                  diMouse != nullptr);
            auto** mouseVtable = *static_cast<void***>(diMouse);
            auto mouseSetFormat = reinterpret_cast<DiSetDataFormatFn>(mouseVtable[11]);
            auto mouseAcquire = reinterpret_cast<DiAcquireFn>(mouseVtable[7]);
            auto mouseGetState = reinterpret_cast<DiGetStateFn>(mouseVtable[9]);
            auto mouseGetData = reinterpret_cast<DiGetDataFn>(mouseVtable[10]);
            auto mouseSetProperty = reinterpret_cast<DiPropertyFn>(mouseVtable[6]);
            CHECK(mouseSetFormat(diMouse, &mouseFormat) == 0);
            CHECK(mouseAcquire(diMouse) == 0);
            auto pushMouseButton = [&](Uint8 button, bool down) {
                SDL_Event ev{};
                ev.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
                ev.button.timestamp = SDL_GetTicks();
                ev.button.windowID = sdlWindowId;
                ev.button.which = 0;
                ev.button.button = button;
                ev.button.state = down ? SDL_PRESSED : SDL_RELEASED;
                ev.button.clicks = down ? 1 : 0;
                ev.button.x = 10;
                ev.button.y = 10;
                CHECK(SDL_PushEvent(&ev) == 1);
            };
            struct SmokeMouseState {
                std::int32_t dx;
                std::int32_t dy;
                std::int32_t dz;
                std::uint8_t buttons[8];
            };
            static_assert(sizeof(SmokeMouseState) == 20);
            pushMouseButton(SDL_BUTTON_LEFT, true);
            pushMouseButton(SDL_BUTTON_RIGHT, true);
            pushMouseButton(SDL_BUTTON_MIDDLE, true);
            SmokeMouseState mouseState{};
            CHECK(mouseGetState(diMouse, sizeof(mouseState), &mouseState) == 0);
            CHECK(mouseState.buttons[0] == 0x80u);
            CHECK(mouseState.buttons[1] == 0x80u);
            CHECK(mouseState.buttons[2] == 0x80u);
            CHECK(mouseState.buttons[3] == 0x00u);

            SmokePropDword mouseBufferDword{{20, 16, 0, 0}, 8};
            CHECK(mouseSetProperty(diMouse, bufferProperty, &mouseBufferDword) == 0);
            pushMouseButton(SDL_BUTTON_LEFT, false);
            pushMouseButton(SDL_BUTTON_RIGHT, false);
            pushMouseButton(SDL_BUTTON_MIDDLE, false);
            win32::pumpSdlInput();
            CHECK(mouseAcquire(diMouse) == 0);
            pushMouseButton(SDL_BUTTON_LEFT, true);
            bufferedCount = 4;
            CHECK(mouseGetData(diMouse, sizeof(SmokeObjectData), buffered, &bufferedCount, 0) == 0);
            CHECK(bufferedCount >= 1 && buffered[0].offset == 12 &&
                  (buffered[0].data & 0x80u) != 0);
            pushMouseButton(SDL_BUTTON_LEFT, false);
            win32::pumpSdlInput();
            drainMessages();
            CHECK(releaseDevice(diMouse) == 0);

            auto releaseInput =
                reinterpret_cast<std::uint32_t(WINAPI*)(void*)>(diVtable[2]);
            CHECK(releaseInput(directInput) == 0);

            // XInput exposes the same SDL controller through its assigned slot.
            ImportFunction xiGet;
            xiGet.name = "XInputGetState";
            auto xinputGetState = reinterpret_cast<DWORD(WINAPI*)(DWORD, void*)>(
                win32::resolve("xinput1_3.dll", xiGet));
            CHECK(xinputGetState != nullptr);
            struct SmokeXInputGamepad {
                std::uint16_t buttons;
                std::uint8_t leftTrigger;
                std::uint8_t rightTrigger;
                std::int16_t thumbLX;
                std::int16_t thumbLY;
                std::int16_t thumbRX;
                std::int16_t thumbRY;
            };
            struct SmokeXInputState {
                DWORD packetNumber;
                SmokeXInputGamepad gamepad;
            };
            static_assert(sizeof(SmokeXInputState) == 16);
            SmokeXInputState xinputState{};
            CHECK(xinputGetState(controllerInfo.xinputSlot, &xinputState) == 0);
            CHECK((xinputState.gamepad.buttons & 0x1000u) != 0);
            CHECK(xinputState.gamepad.thumbLX == 16384);
            CHECK(xinputState.gamepad.thumbLY == 16384);
            CHECK(xinputState.gamepad.leftTrigger == 255);
            (void)virtualIndex;
        }
#endif
        CHECK(DestroyWindow(sdlHwnd) == 1);

        // Registry: create a key, set/read a string value, miss cleanly.
        void* hkcu = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x80000001));
        void* hklm = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x80000002));
        void* key = nullptr;
        DWORD disposition = 0;
        CHECK(RegCreateKeyExA(hkcu, "Software\\LInVxSmoke", 0, nullptr, 0, 0, nullptr, &key,
                              &disposition) == 0 &&
              key != nullptr && disposition == 1);
        const unsigned char hello[] = "hello";
        CHECK(RegSetValueExA(key, "Greeting", 0, 1, hello, sizeof(hello)) == 0);
        unsigned char buffer[32]{};
        DWORD type = 0, size = sizeof(buffer);
        CHECK(RegQueryValueExA(key, "Greeting", nullptr, &type, buffer, &size) == 0 &&
              type == 1 && size == sizeof(hello) && std::memcmp(buffer, hello, sizeof(hello)) == 0);
        CHECK(RegCloseKey(key) == 0);
        void* missing = nullptr;
        CHECK(RegOpenKeyExA(hklm, "SOFTWARE\\NoSuchKey\\Ever", 0, 0, &missing) == 2 &&
              missing == nullptr);
        void* eflcKey = nullptr;
        CHECK(RegOpenKeyExA(hklm, "SOFTWARE\\Rockstar Games\\EFLC", 0, 0, &eflcKey) == 0 &&
              eflcKey != nullptr);
        if (eflcKey != nullptr) {
            char installFolder[1024]{};
            DWORD folderType = 0, folderSize = sizeof(installFolder);
            CHECK(RegQueryValueExA(eflcKey, "InstallFolder", nullptr, &folderType,
                                   reinterpret_cast<unsigned char*>(installFolder),
                                   &folderSize) == 0 &&
                  folderType == 1 &&
                  std::string(installFolder) == expectedInstallFolder);
            CHECK(RegCloseKey(eflcKey) == 0);
        }

        // WinTrust reports a successful trust result.
        ImportFunction wtFn;
        wtFn.name = "WinVerifyTrust";
        CHECK(win32::resolve("wintrust.dll", wtFn) != nullptr);
        CHECK(WinVerifyTrust(nullptr, nullptr, nullptr) == 0);

        // DPAPI identity round-trip.
        unsigned char secret[] = "s3cret";
        DataBlob plain{6, secret};
        DataBlob protectedBlob{};
        CHECK(CryptProtectData(&plain, "desc", nullptr, nullptr, nullptr, 0, &protectedBlob) == 1);
        CHECK(protectedBlob.cbData == 6 && protectedBlob.pbData != nullptr &&
              std::memcmp(protectedBlob.pbData, secret, 6) == 0);
        DataBlob recovered{};
        CHECK(CryptUnprotectData(&protectedBlob, nullptr, nullptr, nullptr, nullptr, 0,
                                   &recovered) == 1);
        CHECK(recovered.cbData == 6 && std::memcmp(recovered.pbData, secret, 6) == 0);
        LocalFree(protectedBlob.pbData);
        LocalFree(recovered.pbData);

        // Freeing pointers we never handed out must fail gracefully.
        int bogus = 0;
        CHECK(LocalFree(&bogus) == &bogus);
        CHECK(HeapFree(GetProcessHeap(), 0, &bogus) == 0);
        void* tracked = HeapAlloc(GetProcessHeap(), 0, 32);
        CHECK(tracked != nullptr);
        CHECK(HeapFree(GetProcessHeap(), 0, tracked) == 1);
        CHECK(HeapFree(GetProcessHeap(), 0, tracked) == 0); // double free rejected

        // DirectSound: interface validation, primary+secondary buffers, locks,
        // notifications, playback state, and lifetime/reference handling.
        {
            using DSHR = std::int32_t;
            constexpr DSHR kDsOk = 0;
            constexpr DSHR kDsInvalid = static_cast<DSHR>(0x80070057u);
            constexpr DSHR kDsNoInterface = static_cast<DSHR>(0x80004002u);
            constexpr DSHR kDsControlUnavailable = static_cast<DSHR>(0x8878001eu);
            constexpr DSHR kDsInvalidCall = static_cast<DSHR>(0x88780032u);
            constexpr DSHR kDsPrioLevelNeeded = static_cast<DSHR>(0x88780046u);

            ImportFunction dsFn;
            dsFn.ordinal = 11; // DirectSoundCreate8
            CHECK(win32::resolve("dsound.dll", dsFn) != nullptr);
            void* dsound = nullptr;
            CHECK(DirectSoundCreate8(nullptr, &dsound, nullptr) == kDsOk && dsound != nullptr);
            CHECK(DirectSoundCreate8(nullptr, nullptr, nullptr) == kDsInvalid);
            void* badOut = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
            CHECK(DirectSoundCreate8(nullptr, &badOut,
                                     reinterpret_cast<void*>(static_cast<std::uintptr_t>(1))) ==
                      kDsInvalid &&
                  badOut == nullptr);

            using QIFn = DSHR(__attribute__((stdcall)) *)(void*, const void*, void**);
            using RefFn = std::uint32_t(__attribute__((stdcall)) *)(void*);
            using CreateBufferFn = DSHR(__attribute__((stdcall)) *)(void*, const void*, void**,
                                                                     void*);
            using SetCoopFn = DSHR(__attribute__((stdcall)) *)(void*, void*, DWORD);
            using GetCapsFn = DSHR(__attribute__((stdcall)) *)(void*, void*);
            using GetFormatFn = DSHR(__attribute__((stdcall)) *)(void*, void*, DWORD, DWORD*);
            using SetFormatFn = DSHR(__attribute__((stdcall)) *)(void*, const void*);
            using LockFn = DSHR(__attribute__((stdcall)) *)(void*, DWORD, DWORD, void**, DWORD*,
                                                             void**, DWORD*, DWORD);
            using UnlockFn = DSHR(__attribute__((stdcall)) *)(void*, void*, DWORD, void*, DWORD);
            using PlayFn = DSHR(__attribute__((stdcall)) *)(void*, DWORD, DWORD, DWORD);
            using StopFn = DSHR(__attribute__((stdcall)) *)(void*);
            using GetCurrentPosFn = DSHR(__attribute__((stdcall)) *)(void*, DWORD*, DWORD*);
            using SetCurrentPosFn = DSHR(__attribute__((stdcall)) *)(void*, DWORD);
            using GetStatusFn = DSHR(__attribute__((stdcall)) *)(void*, DWORD*);
            using GetVolumeFn = DSHR(__attribute__((stdcall)) *)(void*, std::int32_t*);
            using SetVolumeFn = DSHR(__attribute__((stdcall)) *)(void*, std::int32_t);
            using GetSpeakerFn = DSHR(__attribute__((stdcall)) *)(void*, DWORD*);
            using NotifySetFn = DSHR(__attribute__((stdcall)) *)(void*, DWORD, const void*);

            struct SmokeBufferDesc {
                DWORD dwSize;
                DWORD dwFlags;
                DWORD dwBufferBytes;
                DWORD dwReserved;
                const void* lpwfxFormat;
                unsigned char guid3DAlgorithm[16];
            };
            struct SmokeWaveFormatExt {
                std::uint16_t tag;
                std::uint16_t channels;
                std::uint32_t rate;
                std::uint32_t avg;
                std::uint16_t align;
                std::uint16_t bits;
                std::uint16_t cbSize;
                std::uint16_t validBits;
                std::uint32_t channelMask;
                unsigned char subFormat[16];
            };
            static_assert(sizeof(SmokeBufferDesc) == 36);
            static_assert(sizeof(SmokeWaveFormatExt) == 40);
            struct SmokeCaps {
                DWORD size, flags, bufferBytes, unlockRate, playOverhead;
            };
            struct SmokePositionNotify {
                DWORD offset;
                void* event;
            };

            const unsigned char pcmSubFormat[16] = {
                0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71,
            };
            SmokeWaveFormatExt fmt{};
            fmt.tag = 0xfffe;
            fmt.channels = 2;
            fmt.rate = 44100;
            fmt.avg = 176400;
            fmt.align = 4;
            fmt.bits = 16;
            fmt.cbSize = 22;
            fmt.validBits = 16;
            fmt.channelMask = 3;
            std::memcpy(fmt.subFormat, pcmSubFormat, sizeof(pcmSubFormat));

            void** dsVtable = *static_cast<void***>(dsound);
            auto dsQI = reinterpret_cast<QIFn>(dsVtable[0]);
            auto dsRelease = reinterpret_cast<RefFn>(dsVtable[2]);
            auto createBuffer = reinterpret_cast<CreateBufferFn>(dsVtable[3]);
            auto dsGetCaps = reinterpret_cast<GetCapsFn>(dsVtable[4]);
            auto setCoop = reinterpret_cast<SetCoopFn>(dsVtable[6]);
            auto getSpeaker = reinterpret_cast<GetSpeakerFn>(dsVtable[8]);

            const unsigned char bogusIid[16] = {
                0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x11, 0x22,
                0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x00,
            };
            void* qiResult = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
            CHECK(dsQI(dsound, bogusIid, &qiResult) == kDsNoInterface && qiResult == nullptr);
            CHECK(dsQI(dsound, bogusIid, nullptr) == kDsInvalid);
            DWORD speaker = 0;
            CHECK(getSpeaker(dsound, nullptr) == kDsInvalid);
            CHECK(getSpeaker(dsound, &speaker) == kDsOk && speaker == 0x00140004u);
            DWORD dscaps[24]{};
            dscaps[0] = 4;
            CHECK(dsGetCaps(dsound, dscaps) == kDsInvalid);
            dscaps[0] = 96;
            CHECK(dsGetCaps(dsound, dscaps) == kDsOk && dscaps[0] == 96 &&
                  (dscaps[1] & 0x20u) != 0);
            CHECK(setCoop(dsound, nullptr, 0) == kDsInvalid);
            CHECK(setCoop(dsound, nullptr, 2) == kDsOk);

            void* primary = nullptr;
            SmokeBufferDesc primaryDesc{};
            primaryDesc.dwSize = 36;
            primaryDesc.dwFlags = 1;
            primaryDesc.dwBufferBytes = 0;
            CHECK(createBuffer(dsound, nullptr, &primary, nullptr) == kDsInvalid && primary == nullptr);
            primaryDesc.dwSize = 12;
            CHECK(createBuffer(dsound, &primaryDesc, &primary, nullptr) == kDsInvalid &&
                  primary == nullptr);
            primaryDesc.dwSize = 36;
            primaryDesc.lpwfxFormat = &fmt;
            CHECK(createBuffer(dsound, &primaryDesc, &primary, nullptr) == kDsInvalid);
            primaryDesc.lpwfxFormat = nullptr;
            CHECK(createBuffer(dsound, &primaryDesc, &primary, nullptr) == kDsOk && primary != nullptr);
            void** primaryVtable = *static_cast<void***>(primary);
            auto primaryGetCaps = reinterpret_cast<GetCapsFn>(primaryVtable[3]);
            auto primarySetFormat = reinterpret_cast<SetFormatFn>(primaryVtable[14]);
            SmokeCaps primaryCaps{};
            primaryCaps.size = sizeof(primaryCaps);
            CHECK(primaryGetCaps(primary, &primaryCaps) == kDsOk &&
                  (primaryCaps.flags & 0x1u) != 0 && (primaryCaps.flags & 0x8u) != 0 &&
                  primaryCaps.bufferBytes == 0x4000);
            CHECK(primarySetFormat(primary, &fmt) == kDsOk);

            SmokeBufferDesc desc{};
            desc.dwSize = 36;
            desc.dwFlags = 0x10100; // GETCURRENTPOSITION2 | CTRLPOSITIONNOTIFY
            desc.dwBufferBytes = 14336;
            desc.lpwfxFormat = nullptr;
            void* bufferObj = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
            CHECK(createBuffer(dsound, &desc, &bufferObj, nullptr) == kDsInvalid &&
                  bufferObj == nullptr);
            SmokeWaveFormatExt badFmt = fmt;
            badFmt.align = 2;
            desc.lpwfxFormat = &badFmt;
            CHECK(createBuffer(dsound, &desc, &bufferObj, nullptr) == kDsInvalid);
            desc.lpwfxFormat = &fmt;
            CHECK(createBuffer(dsound, &desc, &bufferObj, nullptr) == kDsOk && bufferObj != nullptr);

            void** bufferVtable = *static_cast<void***>(bufferObj);
            auto bufferQI = reinterpret_cast<QIFn>(bufferVtable[0]);
            auto bufferRelease = reinterpret_cast<RefFn>(bufferVtable[2]);
            auto bufferGetCaps = reinterpret_cast<GetCapsFn>(bufferVtable[3]);
            auto bufferGetPos = reinterpret_cast<GetCurrentPosFn>(bufferVtable[4]);
            auto bufferGetFormat = reinterpret_cast<GetFormatFn>(bufferVtable[5]);
            auto bufferGetVolume = reinterpret_cast<GetVolumeFn>(bufferVtable[6]);
            auto bufferGetStatus = reinterpret_cast<GetStatusFn>(bufferVtable[9]);
            auto lock = reinterpret_cast<LockFn>(bufferVtable[11]);
            auto play = reinterpret_cast<PlayFn>(bufferVtable[12]);
            auto setCurrentPos = reinterpret_cast<SetCurrentPosFn>(bufferVtable[13]);
            auto secondarySetFormat = reinterpret_cast<SetFormatFn>(bufferVtable[14]);
            auto bufferSetVolume = reinterpret_cast<SetVolumeFn>(bufferVtable[15]);
            auto stop = reinterpret_cast<StopFn>(bufferVtable[18]);
            auto unlock = reinterpret_cast<UnlockFn>(bufferVtable[19]);
            auto primarySetPos = reinterpret_cast<SetCurrentPosFn>(primaryVtable[13]);

            SmokeCaps caps{};
            caps.size = 4;
            CHECK(bufferGetCaps(bufferObj, &caps) == kDsInvalid && caps.size == 4);
            caps.size = sizeof(caps);
            CHECK(bufferGetCaps(bufferObj, &caps) == kDsOk &&
                  (caps.flags & 0x8u) != 0 && (caps.flags & 0x100u) != 0 &&
                  caps.bufferBytes == 14336);
            CHECK(secondarySetFormat(bufferObj, &fmt) == kDsInvalidCall);
            CHECK(primarySetPos(primary, 0) == kDsInvalidCall);

            DWORD written = 0;
            CHECK(bufferGetFormat(bufferObj, nullptr, 0, &written) == kDsOk && written == 40);
            CHECK(bufferGetFormat(bufferObj, nullptr, 0, nullptr) == kDsInvalid);
            unsigned char smallFormat[8]{};
            written = 999;
            CHECK(bufferGetFormat(bufferObj, smallFormat, sizeof(smallFormat), &written) ==
                      kDsInvalid &&
                  written == sizeof(smallFormat));
            SmokeWaveFormatExt gotFormat{};
            written = 0;
            CHECK(bufferGetFormat(bufferObj, &gotFormat, sizeof(gotFormat), &written) == kDsOk &&
                  written == sizeof(gotFormat) && gotFormat.tag == 0xfffe &&
                  gotFormat.channels == 2 && gotFormat.rate == 44100 && gotFormat.cbSize == 22);

            std::int32_t volume = 123;
            CHECK(bufferGetVolume(bufferObj, &volume) == kDsControlUnavailable);
            CHECK(bufferSetVolume(bufferObj, 0) == kDsControlUnavailable);

            void* audio = nullptr;
            DWORD audioSize = 0;
            void* audio2 = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
            DWORD size2 = 99;
            CHECK(lock(bufferObj, 14336, 16, &audio, &audioSize, &audio2, &size2, 0) ==
                      kDsInvalid &&
                  audio == nullptr && audioSize == 0 && audio2 == nullptr && size2 == 0);
            size2 = 99;
            CHECK(lock(bufferObj, 9999, 14336, &audio, &audioSize, &audio2, &size2, 1) == kDsOk &&
                  audio != nullptr && audioSize == 14336 && audio2 == nullptr && size2 == 0);
            static_cast<unsigned char*>(audio)[0] = 0xab;
            CHECK(unlock(bufferObj, audio, audioSize, nullptr, 0) == kDsOk);
            CHECK(lock(bufferObj, 14328, 16, &audio, &audioSize, &audio2, &size2, 0) == kDsOk &&
                  audioSize == 8 && audio2 != nullptr && size2 == 8);
            CHECK(unlock(bufferObj, audio, audioSize, audio2, size2) == kDsOk);
            CHECK(lock(bufferObj, 0, 0, &audio, &audioSize, &audio2, &size2, 0) == kDsOk &&
                  audio != nullptr && audioSize == 0 && audio2 == nullptr && size2 == 0);
            CHECK(unlock(bufferObj, audio, 0, nullptr, 0) == kDsOk);
            std::uint32_t bogusWord = 0;
            CHECK(unlock(bufferObj, &bogusWord, 4, nullptr, 0) == kDsInvalid);

            CHECK(setCurrentPos(bufferObj, 14336) == kDsInvalid);
            CHECK(setCurrentPos(bufferObj, 14334) == kDsOk);
            DWORD playPos = 1, writePos = 1;
            CHECK(bufferGetPos(bufferObj, &playPos, &writePos) == kDsOk && playPos == 14332 &&
                  writePos == 14332);
            CHECK(setCurrentPos(bufferObj, 0) == kDsOk);
            CHECK(bufferGetStatus(bufferObj, nullptr) == kDsInvalid);
            DWORD status = 1;
            CHECK(bufferGetStatus(bufferObj, &status) == kDsOk && status == 0);
            CHECK(bufferGetStatus(bufferObj, nullptr) == kDsInvalid);

            qiResult = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
            CHECK(bufferQI(bufferObj, bogusIid, &qiResult) == kDsNoInterface &&
                  qiResult == nullptr);
            const unsigned char notifyIid[16] = {
                0x83, 0x07, 0x21, 0xb0, 0xcd, 0x89, 0xd0, 0x11,
                0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16,
            };
            void* notify = nullptr;
            CHECK(bufferQI(bufferObj, notifyIid, &notify) == kDsOk && notify != nullptr);
            void** notifyVtable = *static_cast<void***>(notify);
            auto notifySet = reinterpret_cast<NotifySetFn>(notifyVtable[3]);
            auto notifyRelease = reinterpret_cast<RefFn>(notifyVtable[2]);
            CHECK(notifySet(notify, 1, nullptr) == kDsInvalid);
            SmokePositionNotify badNotify{0, nullptr};
            CHECK(notifySet(notify, 1, &badNotify) == kDsInvalid);
            badNotify.event = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234));
            badNotify.offset = 14336;
            CHECK(notifySet(notify, 1, &badNotify) == kDsInvalid);
            badNotify.offset = 0xffffffffu;
            CHECK(notifySet(notify, 1, &badNotify) == kDsOk);
            SmokePositionNotify validNotify[2]{{0, badNotify.event}, {2048, badNotify.event}};
            CHECK(notifySet(notify, 2, validNotify) == kDsOk);

            // Stop notifications fire when stopping an active buffer.
            void* stopEvent = CreateEventA(nullptr, 0, 0, nullptr);
            CHECK(stopEvent != nullptr);
            SmokePositionNotify stopNotify{0xffffffffu, stopEvent};
            CHECK(notifySet(notify, 1, &stopNotify) == kDsOk);
            CHECK(play(bufferObj, 0, 0, 1) == kDsOk);
            CHECK(play(bufferObj, 1, 0, 1) == kDsInvalid);
            status = 0;
            CHECK(bufferGetStatus(bufferObj, &status) == kDsOk &&
                  (status & 1u) != 0 && (status & 4u) != 0);
            CHECK(stop(bufferObj) == kDsOk);
            CHECK(WaitForSingleObject(stopEvent, 0) == 0);
            CHECK(stop(bufferObj) == kDsOk);
            CHECK(WaitForSingleObject(stopEvent, 0) == 258);
            status = 1;
            CHECK(bufferGetStatus(bufferObj, &status) == kDsOk && status == 0);
            CHECK(CloseHandle(stopEvent) == 1);

            // Notify wrapper keeps the buffer alive until released.
            CHECK(bufferRelease(bufferObj) == 1);
            CHECK(notifyRelease(notify) == 0);
            CHECK(reinterpret_cast<RefFn>(primaryVtable[2])(primary) == 0);
            CHECK(dsRelease(dsound) == 0);
        }
    }

    // DirectSound device enumeration feeds GTA IV's audio adapter field.
    {
        using DsHResult = std::int32_t;
        using EnumerateFn = DsHResult(WINAPI*)(void*, void*);
        using CallbackFn = BOOL(WINAPI*)(const void*, const char16_t*, const char16_t*, void*);
        using GetDeviceIdFn = DsHResult(WINAPI*)(const void*, void*);
        SmokeDsEnumState state;
        ImportFunction enumFn;
        enumFn.name = "DirectSoundEnumerateW";
        auto enumerate =
            reinterpret_cast<EnumerateFn>(win32::resolve("dsound.dll", enumFn));
        CHECK(enumerate != nullptr);
        auto callback = reinterpret_cast<CallbackFn>(&smokeDsEnumCallback);
        if (enumerate != nullptr) {
            CHECK(enumerate(reinterpret_cast<void*>(callback), &state) == 0);
            CHECK(state.count == 2 && state.firstWasNull && state.secondHasGuid &&
                  state.namesOk);
            const unsigned char defaultPlaybackGuid[16] = {
                0x00, 0x00, 0xf0, 0xde, 0x6d, 0x9c, 0xed, 0x47,
                0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03,
            };
            ImportFunction idFn;
            idFn.name = "GetDeviceID";
            auto getDeviceId =
                reinterpret_cast<GetDeviceIdFn>(win32::resolve("dsound.dll", idFn));
            CHECK(getDeviceId != nullptr);
            if (getDeviceId != nullptr) {
                unsigned char deviceId[16]{};
                CHECK(getDeviceId(defaultPlaybackGuid, deviceId) == 0);
                bool nonZero = false;
                for (unsigned char b : deviceId) nonZero = nonZero || b != 0;
                CHECK(nonZero);
                CHECK(std::memcmp(deviceId, state.secondGuid, 16) == 0);
            }
        }
    }

    // FS switching: run a fake title entry on a thread with FS = its TEB;
    // its call into a native function goes through a generated trampoline.
    {
        g_wrappedProbe = win32::makeNativeTrampoline(reinterpret_cast<void*>(&probeTarget));
        CHECK(g_wrappedProbe != nullptr);
        std::thread runner([] {
            linvx::win32::Teb32* teb = linvx::win32::beginWinThread();
            g_runnerRc = linvx::win32::callTitleEntry(reinterpret_cast<void*>(&fakeTitleEntry));
            linvx::win32::endWinThread(teb);
        });
        runner.join();
        CHECK(g_runnerRc == 42);
        CHECK(g_fakeTls != 0);
        CHECK(g_probeValue == 1);
    }

    // FS/TLS regression: nested guest thread generations must each get their
    // own GDT TLS entry and restore the host FS (including selector 0).
    {
        g_fsGenerationCount.store(0, std::memory_order_relaxed);
        g_fsNestedOk.store(true, std::memory_order_relaxed);
        std::thread runner([] { runNestedFsGeneration(0); });
        runner.join();
        CHECK(g_fsNestedOk.load(std::memory_order_relaxed));
        CHECK(g_fsGenerationCount.load(std::memory_order_relaxed) == 4);
    }

    // wsprintfA/W (cdecl, bounded formatter).
    {
        char text[128]{};
        const int written = wsprintfA(text, "%s %d %08x %p %c %%", "hi", -42, 0x1234u,
                                      reinterpret_cast<void*>(0xdeadbeefu), 'X');
        CHECK(written == static_cast<int>(std::strlen(text)));
        CHECK(std::string(text) == "hi -42 00001234 0xdeadbeef X %");
        const char16_t wideFormat[] = u"%s %d %x";
        const char16_t name[] = u"wide";
        std::uint16_t wide[64]{};
        wsprintfW(wide, reinterpret_cast<const std::uint16_t*>(wideFormat),
                  reinterpret_cast<const std::uint16_t*>(name), 7, 0xab);
        CHECK(std::u16string(reinterpret_cast<char16_t*>(wide)) == u"wide 7 ab");
    }

    // Codepage conversion (UTF-8 "héllo" <-> UTF-16).
    const char utf8[] = "h\xc3\xa9llo"; // h, é, l, l, o
    std::uint16_t wide[16]{};
    const int wideLen = MultiByteToWideChar(65001, 0, utf8, -1, wide, 16);
    CHECK(wideLen == 6); // 5 chars + NUL
    CHECK(wide[1] == 0xe9);
    char back[16]{};
    const int backLen = WideCharToMultiByte(65001, 0, wide, -1, back, 16, nullptr, nullptr);
    CHECK(backLen == 7); // 6 bytes + NUL
    CHECK(std::memcmp(back, utf8, 6) == 0);

    if (failures == 0) {
        std::printf("win32-smoke: all checks passed\n");
        return 0;
    }
    std::printf("win32-smoke: %d failure(s)\n", failures);
    return 1;
}
