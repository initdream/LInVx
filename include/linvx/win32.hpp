#pragma once

#include "linvx/loader.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace linvx::win32 {

enum class DxvkBackend {
    Upstream,
    Sarek,
};

struct Context {
    Loader* loader = nullptr;
    std::filesystem::path exePath;
    std::string commandLine; // as passed to linvx, ANSI
    bool wrapNative = false; // bind imports through FS-switching trampolines
    bool useSdlWindows = false; // CreateWindowEx makes a real SDL window (HWND)
    bool windowed = false; // --windowed: normal SDL window instead of borderless desktop fullscreen
    bool updateOverlay = false; // serve read-only files from <exe dir>/update over the game tree
    std::vector<std::filesystem::path> overlayRoots; // higher priority first
    // TODO: Re-enable --launch support (fake Launch<exe>.exe parent process)
    // once the launcher-compatibility path is revisited.
    // bool fakeLauncher = false; // --launch: report a Launch<exe>.exe parent process
    DxvkBackend dxvkBackend = DxvkBackend::Upstream;
};

void init(Context context);
void configureAsiLoader(Loader& loader, const std::filesystem::path& exePath, bool requested,
                        const std::vector<std::filesystem::path>& extraDirs);
std::size_t asiPluginCount();
void asiOnThreadReady();
void asiNotifyApiCall(const char* apiName);
std::uint32_t currentTitleReturnAddress();
void setOverlayFolders(std::vector<std::filesystem::path> roots);

// Shared access to the active context (used by teb.cpp).
Context* contextPtr();

// Resolver plugged into Loader: answers kernel32 (and a few winmm) imports
// with native stdcall implementations; nullptr leaves the loader's stub.
void* resolve(std::string_view dll, const ImportFunction& function);

// USER32/GDI32 minimal (headless) implementations, in user32.cpp.
void* resolveUser32(const ImportFunction& function);
void* resolveGdi32(const ImportFunction& function);

// DXVK-native (vendored in third_party/dxvk-native, built by
// scripts/build-dxvk-native.sh): tail-jump trampolines to real exports of
// libdxvk_d3d9/d3d11/dxgi.so, dlopened on demand.
void* resolveDxvkNative(std::string_view dll, const ImportFunction& function);

// ADVAPI32 in-memory registry + crypto stubs (advapi.cpp).
void* resolveAdvapi32(const ImportFunction& function);
// DirectSound (dsound.cpp): fake IDirectSound/IDirectSoundBuffer objects.
void* resolveDsound(const ImportFunction& function);

#ifdef LINVX_FREEZE_DIAGNOSTICS
// Diagnostic helpers for freeze stack dumps (safe to call from a signal
// handler on the target thread; fixed-size lock-free snapshots).
int snapshotSavedFrames(std::uint32_t tid, std::uint32_t* outRetAddrs, int maxFrames);
struct HeldCritSection {
    std::uintptr_t cs = 0;
    std::uint32_t ownerTid = 0;
    std::uint32_t depth = 0;
};
int snapshotHeldCriticalSections(HeldCritSection* out, int maxCount);
void getCriticalSectionRegistryStats(int* trackedCount, int* overflowCount);
struct CritSecDebugInfo {
    std::uintptr_t cs = 0;
    std::uintptr_t state = 0;
    std::uint32_t lock = 0;
    std::uint32_t recursion = 0;
    std::uint32_t mutexOwner = 0;
    std::uint32_t kind = 0;
    std::uint32_t ownerTid = 0;
    std::uint32_t depth = 0;
};
int snapshotCritSecDebug(CritSecDebugInfo* out, int maxCount);
struct CritEventInfo {
    std::uint32_t seq = 0;
    std::uint32_t cs = 0;
    std::uint32_t tid = 0;
    std::uint32_t op = 0;
    std::uint32_t depth = 0;
    std::uint32_t lock = 0;
    std::uint32_t owner = 0;
    std::uint32_t state = 0;
    std::uint32_t gret = 0;
};
int snapshotCritEvents(CritEventInfo* out, int maxCount);
#endif
// SHLWAPI path helpers (shlwapi.cpp).
void* resolveShlwapi(const ImportFunction& function);
// SHELL32 folder/execute helpers (shell32.cpp).
void* resolveShell32(const ImportFunction& function);
// OLE/COM entry points (ole32.cpp).
void* resolveOle32(const ImportFunction& function);
// OLEAUT32 BSTR/VARIANT/SAFEARRAY helpers (oleaut32.cpp).
void* resolveOleaut32(const ImportFunction& function);
// Minimal WMI COM objects (wbem.cpp) used by title system-information queries.
void* createWbemInstance(const void* clsid, const void* iid);
// WINTRUST signature verification (wintrust.cpp).
void* resolveWinTrust(const ImportFunction& function);
// CRYPT32 certificate/DPAPI stubs (crypt32.cpp).
void* resolveCrypt32(const ImportFunction& function);

// Title-visible allocation registry: allocations handed to title code
// through malloc-based APIs are tracked so free-by-title can validate.
void* trackTitleAlloc(void* ptr);
bool releaseTitleAlloc(void* ptr);

// MSCOREE (.NET) stub (mscoree.cpp).
void* resolveMscoree(const ImportFunction& function);
// DirectDraw display enumeration (ddraw.cpp).
void* resolveDdraw(const ImportFunction& function);
// POWRPROF power information (powrprof.cpp).
void* resolvePowrprof(const ImportFunction& function);
// DINPUT8 input (dinput8.cpp): fake DirectInput COM objects.
void* resolveDinput8(const ImportFunction& function);
// Populates HKLM\SOFTWARE\Rockstar Games\Grand Theft Auto IV and EFLC install
// values (InstallFolder, launcher path) under exeDir.
void seedInstallRegistry(const std::string& exeDir);

// Synthetic SMS window used to answer the title's in-process SMS messages.
// The SMS file mapping advertises this HWND; SendMessage dispatches these
// messages here instead of to a real USER32 window.
constexpr std::uint32_t kSmsLauncherWindow = 0x534d5301u;
std::int32_t dispatchSmsLauncherMessage(std::uint32_t message, std::uint32_t wParam,
                                        std::uint32_t lParam);

// Module-handle bookkeeping shared by GetModuleHandle/GetModuleFileName/
// GetProcAddress: loaded images by basename, pseudo handles for system DLLs.
void* moduleHandleFor(std::string_view dllLowerOrEmpty);
std::string dllNameForModule(void* handle);
std::string modulePathForHandle(void* handle);
std::vector<void*> loadedModuleBases();
void* processHeapHandle();

// Translates a title-visible path to the host filesystem. Absolute POSIX paths
// embedded as Windows paths (e.g. "\home\user\Documents") stay absolute;
// drive-prefixed paths ("C:\...") are relative to the executable directory.
std::string hostPathForWindows(std::string_view path);

// --- TEB / PEB (32-bit layouts, offsets that matter) ------------------------

struct UnicodeString32 {
    std::uint16_t length = 0;
    std::uint16_t maximumLength = 0;
    std::uint16_t* buffer = nullptr;
};

struct CurDir32 {
    UnicodeString32 dosPath;
    void* handle = nullptr;
};

struct UserProcessParameters32 {
    std::uint32_t maximumLength = 0; // 0x00
    std::uint32_t length = 0;        // 0x04
    std::uint32_t flags = 0;         // 0x08
    std::uint32_t debugFlags = 0;    // 0x0C
    void* consoleHandle = nullptr;   // 0x10
    std::uint32_t consoleFlags = 0;  // 0x14
    void* standardInput = nullptr;   // 0x18
    void* standardOutput = nullptr;  // 0x1C
    void* standardError = nullptr;   // 0x20
    CurDir32 currentDirectory;       // 0x24
    UnicodeString32 dllPath;         // 0x30
    UnicodeString32 imagePathName;   // 0x38
    UnicodeString32 commandLine;     // 0x40
    UnicodeString32 environment;     // 0x48
    void* startingAddress = nullptr; // 0x50
    void* loaderData = nullptr;      // 0x54
    UnicodeString32 shellInfo;       // 0x58
    std::uint16_t* dllBuffer = nullptr; // 0x60
    std::uint8_t reserved[0x100 - 0x64]{};
};

struct ListEntry32 {
    ListEntry32* flink = nullptr;
    ListEntry32* blink = nullptr;
};

struct PebLdrData32 {
    std::uint32_t length = 0;             // 0x00
    std::uint8_t initialized = 0;         // 0x04
    std::uint8_t reserved1[3]{};
    void* ssHandle = nullptr;             // 0x08
    ListEntry32 inLoadOrderModuleList;    // 0x0C
    ListEntry32 inMemoryOrderModuleList;  // 0x14
    ListEntry32 inInitializationOrderModuleList; // 0x1C
    void* entryInProgress = nullptr;      // 0x24
    std::uint8_t shutdownInProgress = 0;  // 0x28
    std::uint8_t reserved2[3]{};
    void* shutdownThreadId = nullptr;     // 0x2C
};

struct LdrDataTableEntry32 {
    ListEntry32 inLoadOrderLinks;         // 0x00
    ListEntry32 inMemoryOrderLinks;       // 0x08
    ListEntry32 inInitializationOrderLinks; // 0x10
    void* dllBase = nullptr;              // 0x18
    void* entryPoint = nullptr;           // 0x1C
    std::uint32_t sizeOfImage = 0;        // 0x20
    UnicodeString32 fullDllName;          // 0x24
    UnicodeString32 baseDllName;          // 0x2C
    std::uint32_t flags = 0;              // 0x34
    std::uint16_t loadCount = 0;          // 0x38
    std::uint16_t tlsIndex = 0;           // 0x3A
    ListEntry32 hashLinks;                // 0x3C
    std::uint32_t timeDateStamp = 0;      // 0x44
    std::uint32_t entryPointActivationContext = 0; // 0x48
    void* patchInformation = nullptr;     // 0x4C
    ListEntry32 forwarderLinks;           // 0x50
    ListEntry32 serviceTagLinks;          // 0x58
    ListEntry32 staticLinks;              // 0x60
    void* contextInformation = nullptr;   // 0x68
    std::uint32_t originalBase = 0;       // 0x6C
    std::uint64_t loadTime = 0;           // 0x70
};

struct Peb32 {
    std::uint8_t inheritedAddressSpace = 0; // 0x00
    std::uint8_t readImageFileExecOptions = 0;
    std::uint8_t beingDebugged = 0;
    std::uint8_t spareBool = 0;
    void* mutant = nullptr;                          // 0x04
    void* imageBaseAddress = nullptr;                // 0x08
    PebLdrData32* ldr = nullptr;                     // 0x0C
    UserProcessParameters32* processParameters = nullptr; // 0x10
    void* subSystemData = nullptr;                   // 0x14
    void* processHeap = nullptr;                     // 0x18
    std::uint8_t reserved[0x210 - 0x1C]{};
    Peb32() = default;
    Peb32(const Peb32&) = delete;
    Peb32& operator=(const Peb32&) = delete;
};

struct Teb32 {
    std::uint32_t exceptionList = 0;    // 0x00
    std::uint32_t stackBase = 0;        // 0x04
    std::uint32_t stackLimit = 0;       // 0x08
    std::uint32_t subSystemTib = 0;     // 0x0C
    std::uint32_t fiberData = 0;        // 0x10
    std::uint32_t arbitraryUserPointer = 0; // 0x14
    void* self = nullptr;               // 0x18
    std::uint32_t environmentPointer = 0;   // 0x1C
    struct {
        std::uint32_t uniqueProcess = 0;    // 0x20
        std::uint32_t uniqueThread = 0;     // 0x24
    } clientId;
    std::uint32_t activeRpcHandle = 0;      // 0x28
    void** threadLocalStoragePointer = nullptr; // 0x2C
    Peb32* processEnvironmentBlock = nullptr;   // 0x30
    std::uint32_t lastErrorValue = 0;     // 0x34
    std::uint32_t countOfOwnedCriticalSections = 0; // 0x38
    std::uint32_t csrClientThread = 0;    // 0x3C
    std::uint8_t reserved[0x1000 - 0x40]{};
};

static_assert(offsetof(Teb32, self) == 0x18);
static_assert(offsetof(Teb32, clientId) == 0x20);
static_assert(offsetof(Teb32, threadLocalStoragePointer) == 0x2C);
static_assert(offsetof(Teb32, processEnvironmentBlock) == 0x30);
static_assert(offsetof(UserProcessParameters32, currentDirectory) == 0x24);
static_assert(offsetof(UserProcessParameters32, imagePathName) == 0x38);
static_assert(offsetof(UserProcessParameters32, commandLine) == 0x40);
static_assert(offsetof(UserProcessParameters32, environment) == 0x48);
static_assert(offsetof(Peb32, imageBaseAddress) == 0x08);
static_assert(offsetof(Peb32, ldr) == 0x0C);
static_assert(offsetof(Peb32, processParameters) == 0x10);
static_assert(offsetof(Peb32, processHeap) == 0x18);
static_assert(offsetof(PebLdrData32, inLoadOrderModuleList) == 0x0C);
static_assert(offsetof(PebLdrData32, inMemoryOrderModuleList) == 0x14);
static_assert(offsetof(PebLdrData32, inInitializationOrderModuleList) == 0x1C);
static_assert(offsetof(LdrDataTableEntry32, inMemoryOrderLinks) == 0x08);
static_assert(offsetof(LdrDataTableEntry32, inInitializationOrderLinks) == 0x10);
static_assert(offsetof(LdrDataTableEntry32, dllBase) == 0x18);
static_assert(offsetof(LdrDataTableEntry32, entryPoint) == 0x1C);
static_assert(offsetof(LdrDataTableEntry32, sizeOfImage) == 0x20);
static_assert(offsetof(LdrDataTableEntry32, fullDllName) == 0x24);
static_assert(offsetof(LdrDataTableEntry32, baseDllName) == 0x2C);
static_assert(offsetof(LdrDataTableEntry32, flags) == 0x34);
static_assert(offsetof(LdrDataTableEntry32, loadCount) == 0x38);
static_assert(offsetof(LdrDataTableEntry32, tlsIndex) == 0x3A);

// Keeps the PEB loader module lists in sync with Loader. Called by Loader
// after each image is mapped, linked and before DllMain runs. Does nothing
// before initProcess() has created the PEB.
void notifyModuleLoaded(const LoadedImage& image);
void forgetModule(const LoadedImage& image);

// Build PEB + main-thread TEB and register TLS modules from the loaded
// images (writing each module's TLS index where its TLS directory points).
// Call after Loader::load. Safe to call once.
void initProcess();
void runThreadFlsCleanup();
// Bias the calling thread toward low latency with a short Linux fair slice.
void preferCurrentThreadLatency();

// Builds a TEB for the current thread. top/limit of 0 means "discover the
// host stack bounds" (used for the host main thread).
Teb32* beginWinThreadWithStack(std::uintptr_t stackTop, std::uintptr_t stackLimit);
Teb32* beginWinThread();
void endWinThread(Teb32* teb);

// A dedicated stack for a title thread: usable range plus a guard page at
// the bottom. Intentionally leaked for the process lifetime (a thread
// cannot safely munmap the stack it is running on).
struct TitleStack {
    void* top = nullptr;   // one past the highest usable byte
    void* limit = nullptr; // lowest usable address
    void* allocation = nullptr;
    std::size_t allocationSize = 0;
};
TitleStack allocateTitleStack(std::size_t requestedBytes);

Teb32* currentTeb();
Peb32* processEnvironmentBlock();

// Read-only diagnostic snapshot of a per-thread TLS word at offset 0x70
// for every live TEB, paired with the Windows thread id.
std::vector<std::pair<std::uint32_t, std::uint32_t>> snapshotThreadTlsWord70(
    std::uint32_t moduleIndex);

struct HostDisplayMode {
    int width = 0;
    int height = 0;
    int refresh = 0;
};

// Host display modes (user32.cpp, SDL-backed); used by USER32 metrics and the
// DirectDraw compatibility layer.
HostDisplayMode hostDesktopDisplayMode();
std::vector<HostDisplayMode> hostDisplayModes();

// Shared SDL-backed input state (user32.cpp) consumed by user32, dinput8 and
// the XInput entry points.
void ensureSdlVideo();
void pumpSdlInput();
void readSdlKeyboardDik(std::uint8_t* dik256);
void consumeSdlMouseState(std::int32_t* dx, std::int32_t* dy, std::int32_t* dz,
                          std::uint8_t* buttons8);
void readSdlKeyboardVk(std::uint8_t* vk256);
void setSdlRelativeMouseMode(bool enabled);

enum HostControllerAxis : std::uint32_t {
    kHostAxisLeftX = 0,
    kHostAxisLeftY,
    kHostAxisRightX,
    kHostAxisRightY,
    kHostAxisLeftTrigger,
    kHostAxisRightTrigger,
    kHostAxisCount,
};

enum HostControllerButton : std::uint32_t {
    kHostButtonA = 0,
    kHostButtonB,
    kHostButtonX,
    kHostButtonY,
    kHostButtonBack,
    kHostButtonGuide,
    kHostButtonStart,
    kHostButtonLeftStick,
    kHostButtonRightStick,
    kHostButtonLeftShoulder,
    kHostButtonRightShoulder,
    kHostButtonDpadUp,
    kHostButtonDpadDown,
    kHostButtonDpadLeft,
    kHostButtonDpadRight,
    kHostButtonMisc1,
    kHostButtonPaddle1,
    kHostButtonPaddle2,
    kHostButtonPaddle3,
    kHostButtonPaddle4,
    kHostButtonTouchpad,
    kHostButtonCount,
};

inline constexpr std::uint32_t hostControllerButtonBit(HostControllerButton button) {
    return 1u << static_cast<unsigned>(button);
}

struct HostControllerInfo {
    std::uint32_t instanceId = 0;
    std::uint32_t xinputSlot = 0xFFFFFFFFu;
    bool attached = false;
    std::uint8_t instanceGuid[16]{};
    std::uint8_t productGuid[16]{};
    char name[128]{};
};

struct HostControllerState {
    bool attached = false;
    // Sticks use -32768..32767; triggers use 0..32767.
    std::int32_t axes[kHostAxisCount]{};
    std::uint32_t buttons = 0; // bits from HostControllerButton
};

enum class HostInputEventType : std::uint32_t {
    KeyDown,
    KeyUp,
    MouseMove,
    MouseButtonDown,
    MouseButtonUp,
    MouseWheel,
    ControllerAxis,
    ControllerButtonDown,
    ControllerButtonUp,
};

struct HostInputEvent {
    HostInputEventType type = HostInputEventType::KeyDown;
    std::uint32_t which = 0; // key: SDL scancode; controller: instance id
    std::int32_t a = 0;      // mouse dx / controller axis / wheel vertical delta
    std::int32_t b = 0;      // mouse dy / controller button / wheel horizontal delta
    std::uint32_t timeMs = 0;
};

// Implemented in dinput8.cpp; user32 forwards raw SDL input transitions here.
void notifyHostInputEvent(const HostInputEvent& event);

// Controller snapshots for DirectInput/XInput consumers.
std::size_t hostControllerCount();
bool hostControllerRead(std::size_t index, HostControllerInfo* info,
                        HostControllerState* state);
bool hostControllerReadByInstance(std::uint32_t instanceId, HostControllerInfo* info,
                                  HostControllerState* state);
bool hostControllerReadBySlot(std::uint32_t slot, HostControllerInfo* info,
                              HostControllerState* state);
bool hostControllerSetRumble(std::uint32_t slot, std::uint16_t low, std::uint16_t high,
                             std::uint32_t durationMs);

// FS switching (fs_switch.cpp): title code runs with FS = its Windows TEB;
// generated trampolines switch back to the host FS around native calls.
void prepareHostThreadFs();
void registerThreadFs(void* winFsBase);
void* makeNativeTrampoline(void* target);
std::uint32_t callTitleEntry(void* entryPoint);
// Calls a loaded DLL's entry point (DllMain) with FS on the current
// thread's Windows TEB. Returns the entry's result.
std::uint32_t callDllMain(void* entry, void* imageBase, std::uint32_t reason, void* reserved);
// Calls a thread procedure (stdcall, one argument) with FS on the current
// thread's Windows TEB.
std::uint32_t callThreadProc(void* entry, void* parameter);
// Calls a title stdcall function with four 32-bit arguments with FS = Windows TEB.
std::uint32_t callTitleProc4(void* proc, std::uint32_t a, std::uint32_t b, std::uint32_t c,
                             std::uint32_t d);
// General form: calls title stdcall function with `count` args from args[].
std::uint32_t callTitleStdcall(void* proc, const std::uint32_t* args, std::uint32_t count);

} // namespace linvx::win32
