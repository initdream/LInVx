#include "linvx/keymap.hpp"
#include "linvx/win32.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef LINVX_HAVE_SDL2
#include <SDL.h>
#endif

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using BOOL = int;
using DWORD = std::uint32_t;
using UINT = std::uint32_t;
using HANDLE = void*;
using HWND = void*;
using HDC = void*;
using LRESULT = std::int32_t;
using WndProc = LRESULT(WINAPI*)(HWND, std::uint32_t, std::uintptr_t, std::int32_t);
extern "C" BOOL WINAPI PostMessageA(HWND, std::uint32_t, std::uintptr_t, std::int32_t);

constexpr BOOL kTrue = 1;
constexpr BOOL kFalse = 0;
constexpr DWORD kErrorInvalidParameter = 87;

thread_local DWORD g_lastError = 0;
void setError(DWORD e) { g_lastError = e; }

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string toUtf8(const std::uint16_t* text) {
    if (text == nullptr) return {};
    std::string out;
    for (std::size_t i = 0; text[i] != 0; ++i) {
        std::uint32_t cp = text[i];
        if (cp >= 0xd800 && cp <= 0xdbff && text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff) {
            cp = 0x10000 + ((cp - 0xd800) << 10) + (static_cast<std::uint32_t>(text[++i]) - 0xdc00);
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
    }
    return out;
}

std::u16string toWide(const std::string& text) {
    std::u16string out;
    for (unsigned char c : text) {
        out.push_back(c);
    }
    return out;
}

DWORD copyToBuffer(char* buffer, DWORD size, const std::string& text) {
    const DWORD needed = static_cast<DWORD>(text.size()) + 1;
    if (buffer != nullptr && size > 0) {
        const std::size_t n = std::min<std::size_t>(text.size(), size - 1);
        std::memcpy(buffer, text.data(), n);
        buffer[n] = '\0';
    }
    return needed;
}

DWORD copyToWideBuffer(std::uint16_t* buffer, DWORD chars, const std::u16string& text) {
    const DWORD needed = static_cast<DWORD>(text.size()) + 1;
    if (buffer != nullptr && chars > 0) {
        const std::size_t n = std::min<std::size_t>(text.size(), chars - 1);
        std::memcpy(buffer, text.data(), n * sizeof(char16_t));
        buffer[n] = 0;
    }
    return needed;
}

struct Rect {
    std::int32_t left = 0, top = 0, right = 0, bottom = 0;
};

struct MonitorInfo {
    DWORD cbSize = 0;
    Rect rcMonitor{};
    Rect rcWork{};
    DWORD dwFlags = 0;
};

struct WndClassInfo {
    std::uint16_t atom = 0;
    std::string name;
    WndProc proc = nullptr;
    std::uint32_t style = 0;
    void* instance = nullptr;
};

struct Window {
    WndClassInfo* cls = nullptr;
    WndProc proc = nullptr;
    std::string title;
    std::int32_t x = 0, y = 0, width = 640, height = 480;
    bool visible = false;
    bool enabled = true;
    bool unicode = false;
    void* parent = nullptr;
    void* sdlWindow = nullptr; // SDL_Window* when created through SDL (the HWND then)
    std::int32_t style = 0;
    std::int32_t exStyle = 0;
    std::intptr_t userData = 0;
    bool fullscreen = false;
    bool maximized = false;
    bool minimized = false;
};

std::mutex g_mu;
std::vector<std::unique_ptr<WndClassInfo>> g_classes;
std::vector<Window*> g_windows;
Window* g_desktop = nullptr;
Window* g_active = nullptr;
Window* g_focus = nullptr;
Window* g_capture = nullptr;
Window* g_foreground = nullptr;
std::unordered_map<void*, Window*> g_sdlWindows; // SDL_Window* -> Window
std::atomic<bool> g_sdlReady{false};
std::once_flag g_sdlOnce;
std::mutex g_sdlEventMu;

struct SdlInputState {
    std::uint8_t dik[256]{};
    std::uint8_t vk[256]{};
    std::int32_t mouseDx = 0;
    std::int32_t mouseDy = 0;
    std::int32_t mouseDz = 0;
    std::uint8_t mouseButtons[8]{};
    bool capsLock = false;
    bool numLock = false;
    bool scrollLock = false;
    float wheelRemainderY = 0.0f;
    float wheelRemainderX = 0.0f;
};
std::mutex g_inputMu;
SdlInputState g_inputState;
std::atomic<bool> g_relativeMouse{false};

struct SdlControllerEntry {
    HostControllerInfo info;
    HostControllerState state;
#ifdef LINVX_HAVE_SDL2
    SDL_GameController* handle = nullptr;
#endif
};
std::vector<SdlControllerEntry> g_controllers;

void addSdlControllerByIndex(int deviceIndex);
void closeSdlControllers();

struct DialogState {
    int result = 0;
    bool ended = false;
};
std::unordered_map<Window*, DialogState> g_dialogStates;

HWND handleFor(Window* window) {
    if (window == nullptr) {
        return nullptr;
    }
    return window->sdlWindow != nullptr ? static_cast<HWND>(window->sdlWindow)
                                        : static_cast<HWND>(window);
}

bool initSdl() {
#ifdef LINVX_HAVE_SDL2
    const Context* ctx = contextPtr();
    if (ctx == nullptr || !ctx->useSdlWindows) {
        return g_sdlReady.load();
    }
    std::call_once(g_sdlOnce, [] {
        g_sdlReady.store(::SDL_Init(SDL_INIT_VIDEO) == 0);
        if (!g_sdlReady.load()) {
            std::fprintf(stderr, "linvx: SDL_Init failed: %s (windows stay headless)\n",
                         ::SDL_GetError());
            return;
        }
        if (::SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
            std::fprintf(stderr,
                         "linvx: SDL controller init failed: %s (controllers disabled)\n",
                         ::SDL_GetError());
            return;
        }
        ::SDL_GameControllerEventState(SDL_ENABLE);
        const int joystickCount = ::SDL_NumJoysticks();
        for (int i = 0; i < joystickCount; ++i) {
            if (::SDL_IsGameController(i)) {
                addSdlControllerByIndex(i);
            }
        }
    });
    return g_sdlReady.load();
#else
    return false;
#endif
}

bool isWindowHandle(HWND handle) {
    if (reinterpret_cast<std::uintptr_t>(handle) == kSmsLauncherWindow) {
        return true;
    }
    std::lock_guard lock(g_mu);
    if (std::find(g_windows.begin(), g_windows.end(), static_cast<Window*>(handle)) !=
        g_windows.end()) {
        return true;
    }
    return g_sdlWindows.contains(handle);
}

Window* asWindow(HWND handle) {
    if (handle == nullptr) {
        return nullptr;
    }
    std::lock_guard lock(g_mu);
    if (std::find(g_windows.begin(), g_windows.end(), static_cast<Window*>(handle)) !=
        g_windows.end()) {
        return static_cast<Window*>(handle);
    }
    if (auto it = g_sdlWindows.find(handle); it != g_sdlWindows.end()) {
        return it->second;
    }
    return nullptr;
}

HostDisplayMode hostDesktopDisplayModeImpl();

Window* desktopWindow() {
    std::lock_guard lock(g_mu);
    if (g_desktop == nullptr) {
        g_desktop = new Window();
        const HostDisplayMode mode = hostDesktopDisplayModeImpl();
        g_desktop->width = mode.width;
        g_desktop->height = mode.height;
        g_desktop->visible = true;
        g_windows.push_back(g_desktop);
    }
    return g_desktop;
}

void syncWindowGeometry(Window* window) {
#ifdef LINVX_HAVE_SDL2
    if (window == nullptr || window->sdlWindow == nullptr) {
        return;
    }
    auto* sdl = static_cast<SDL_Window*>(window->sdlWindow);
    int x = window->x, y = window->y, width = window->width, height = window->height;
    ::SDL_GetWindowPosition(sdl, &x, &y);
    ::SDL_GetWindowSize(sdl, &width, &height);
    window->x = x;
    window->y = y;
    if (width > 0) window->width = width;
    if (height > 0) window->height = height;
    const std::uint32_t sdlFlags = ::SDL_GetWindowFlags(sdl);
    window->minimized = (sdlFlags & SDL_WINDOW_MINIMIZED) != 0;
    window->maximized = (sdlFlags & SDL_WINDOW_MAXIMIZED) != 0;
#endif
}

void applyWindowStyle(Window* window) {
#ifdef LINVX_HAVE_SDL2
    if (window == nullptr || window->sdlWindow == nullptr) {
        return;
    }
    auto* sdl = static_cast<SDL_Window*>(window->sdlWindow);
    if ((::SDL_GetWindowFlags(sdl) & SDL_WINDOW_FULLSCREEN) != 0) {
        return;
    }
    const auto style = static_cast<std::uint32_t>(window->style);
    const bool popup = (style & 0x80000000u) != 0;      // WS_POPUP
    const bool caption = (style & 0x00c00000u) != 0;    // WS_CAPTION
    const bool thick = (style & 0x00040000u) != 0;      // WS_THICKFRAME
    const bool bordered = caption && !popup;
    ::SDL_SetWindowBordered(sdl, bordered ? SDL_TRUE : SDL_FALSE);
    ::SDL_SetWindowResizable(sdl, (thick || bordered) ? SDL_TRUE : SDL_FALSE);
#endif
}

void postWindowGeometry(Window* window) {
    if (window == nullptr) return;
    HWND hwnd = handleFor(window);
    if (hwnd == nullptr) return;
    const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, window->width)) & 0xffffu;
    const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, window->height)) & 0xffffu;
    const std::int32_t sizeLparam = static_cast<std::int32_t>((h << 16) | w);
    PostMessageA(hwnd, 0x0005u, 0, sizeLparam); // WM_SIZE
    const std::uint32_t x = static_cast<std::uint32_t>(window->x) & 0xffffu;
    const std::uint32_t y = static_cast<std::uint32_t>(window->y) & 0xffffu;
    const std::int32_t moveLparam = static_cast<std::int32_t>((y << 16) | x);
    PostMessageA(hwnd, 0x0003u, 0, moveLparam); // WM_MOVE
}

WndClassInfo* findClassByName(std::string_view name) {
    const std::string key = lower(name);
    for (auto& cls : g_classes) {
        if (lower(cls->name) == key) {
            return cls.get();
        }
    }
    return nullptr;
}

struct Msg {
    HWND hwnd = nullptr;
    std::uint32_t message = 0;
    std::uintptr_t wParam = 0;
    std::intptr_t lParam = 0;
    DWORD time = 0;
    struct {
        std::int32_t x = 0, y = 0;
    } pt;
};

std::deque<Msg> g_queue;
std::condition_variable g_queueCv;

bool msgMatches(const Msg& msg, HWND hwnd, std::uint32_t min, std::uint32_t max) {
    if (hwnd != nullptr && msg.hwnd != hwnd) {
        return false;
    }
    if (min == 0 && max == 0) {
        return true;
    }
    return msg.message >= min && msg.message <= max;
}

struct HdcObject {
    Window* window = nullptr;
};
std::unordered_set<HDC> g_hdcs;

HDC makeDc(Window* window) {
    auto* dc = new HdcObject{window};
    std::lock_guard lock(g_mu);
    g_hdcs.insert(dc);
    return dc;
}

bool releaseDcObject(HDC dc) {
    bool known = false;
    {
        std::lock_guard lock(g_mu);
        known = g_hdcs.erase(dc) > 0;
    }
    if (known) {
        delete static_cast<HdcObject*>(dc);
    }
    return known;
}

struct HookObject {
    int type = 0;
    void* proc = nullptr;
};
std::unordered_set<void*> g_hooks;

LRESULT callProc(Window* window, std::uint32_t msg, std::uintptr_t w, std::int32_t l);

// --- window classes -------------------------------------------------------------

struct WndClassA {
    std::uint32_t style = 0;
    WndProc proc = nullptr;
    std::int32_t clsExtra = 0;
    std::int32_t wndExtra = 0;
    void* instance = nullptr;
    void* icon = nullptr;
    void* cursor = nullptr;
    void* background = nullptr;
    const char* menuName = nullptr;
    const char* className = nullptr;
};
struct WndClassW {
    std::uint32_t style = 0;
    WndProc proc = nullptr;
    std::int32_t clsExtra = 0;
    std::int32_t wndExtra = 0;
    void* instance = nullptr;
    void* icon = nullptr;
    void* cursor = nullptr;
    void* background = nullptr;
    const std::uint16_t* menuName = nullptr;
    const std::uint16_t* className = nullptr;
};
static_assert(sizeof(WndClassA) == 40);

std::uint16_t registerClass(const std::string& name, WndProc proc, std::uint32_t style,
                            void* instance) {
    std::lock_guard lock(g_mu);
    if (auto* existing = findClassByName(name)) {
        existing->proc = proc;
        existing->style = style;
        existing->instance = instance;
        return existing->atom;
    }
    auto info = std::make_unique<WndClassInfo>();
    info->atom = static_cast<std::uint16_t>(0xC000 + g_classes.size());
    info->name = name;
    info->proc = proc;
    info->style = style;
    info->instance = instance;
    const std::uint16_t atom = info->atom;
    g_classes.push_back(std::move(info));
    return atom;
}

extern "C" std::uint16_t WINAPI RegisterClassA(const WndClassA* wc) {
    if (wc == nullptr || wc->className == nullptr) {
        setError(87);
        return 0;
    }
    return registerClass(wc->className, wc->proc, wc->style, wc->instance);
}

extern "C" std::uint16_t WINAPI RegisterClassW(const WndClassW* wc) {
    if (wc == nullptr || wc->className == nullptr) {
        setError(87);
        return 0;
    }
    return registerClass(toUtf8(wc->className), wc->proc, wc->style, wc->instance);
}

struct WndClassExA {
    std::uint32_t cbSize = 0;
    std::uint32_t style = 0;
    WndProc proc = nullptr;
    std::int32_t clsExtra = 0;
    std::int32_t wndExtra = 0;
    void* instance = nullptr;
    void* icon = nullptr;
    void* cursor = nullptr;
    void* background = nullptr;
    const char* menuName = nullptr;
    const char* className = nullptr;
    void* iconSm = nullptr;
};
struct WndClassExW {
    std::uint32_t cbSize = 0;
    std::uint32_t style = 0;
    WndProc proc = nullptr;
    std::int32_t clsExtra = 0;
    std::int32_t wndExtra = 0;
    void* instance = nullptr;
    void* icon = nullptr;
    void* cursor = nullptr;
    void* background = nullptr;
    const std::uint16_t* menuName = nullptr;
    const std::uint16_t* className = nullptr;
    void* iconSm = nullptr;
};
extern "C" std::uint16_t WINAPI RegisterClassExA(const WndClassExA* wc) {
    if (wc == nullptr || wc->className == nullptr) {
        setError(87);
        return 0;
    }
    return registerClass(wc->className, wc->proc, wc->style, wc->instance);
}
extern "C" std::uint16_t WINAPI RegisterClassExW(const WndClassExW* wc) {
    if (wc == nullptr || wc->className == nullptr) {
        setError(87);
        return 0;
    }
    return registerClass(toUtf8(wc->className), wc->proc, wc->style, wc->instance);
}

extern "C" BOOL WINAPI UnregisterClassA(const char* name, void* instance) {
    (void)instance;
    std::lock_guard lock(g_mu);
    for (auto it = g_classes.begin(); it != g_classes.end(); ++it) {
        if (lower((*it)->name) == lower(name == nullptr ? "" : name)) {
            g_classes.erase(it);
            return kTrue;
        }
    }
    setError(1408); // ERROR_CLASS_DOES_NOT_EXIST
    return kFalse;
}
extern "C" BOOL WINAPI UnregisterClassW(const std::uint16_t* name, void* instance) {
    return UnregisterClassA(toUtf8(name).c_str(), instance);
}

// --- window creation / lifecycle --------------------------------------------------

constexpr std::uint32_t kWmDestroy = 2;
constexpr std::uint32_t kWmCreate = 1;
constexpr std::uint32_t kWmPaint = 0x000f;

HWND createWindow(const std::string& className, const std::string& title, bool unicode,
                  std::int32_t style, std::int32_t exStyle, std::int32_t x, std::int32_t y,
                  std::int32_t width, std::int32_t height, HWND parent, void* param) {
    WndClassInfo* cls = nullptr;
    {
        std::lock_guard lock(g_mu);
        const auto focusedAtom = reinterpret_cast<std::uintptr_t>(className.c_str());
        (void)focusedAtom;
        cls = findClassByName(className);
    }
    if (cls == nullptr) {
        setError(1407); // ERROR_CLASS_NOT_FOUND
        return nullptr;
    }
    auto* window = new Window();
    window->cls = cls;
    window->proc = cls->proc;
    window->title = title;
    window->unicode = unicode;
    window->style = style;
    window->exStyle = exStyle;
    window->x = x == static_cast<std::int32_t>(0x80000000u) ? 0 : x;
    window->y = y == static_cast<std::int32_t>(0x80000000u) ? 0 : y;
    window->width = width == static_cast<std::int32_t>(0x80000000u) || width == 0 ? 640 : width;
    window->height = height == static_cast<std::int32_t>(0x80000000u) || height == 0 ? 480 : height;
    window->parent = parent;
#ifdef LINVX_HAVE_SDL2
    if (initSdl()) {
        const Context* ctx = contextPtr();
        const bool startWindowed = ctx != nullptr && ctx->windowed;
        const bool borderlessFullscreen = parent == nullptr && !startWindowed;
        Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN;
        if (borderlessFullscreen) {
            flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        } else if (parent == nullptr) {
            flags |= SDL_WINDOW_RESIZABLE;
        }
        SDL_Window* sdl = ::SDL_CreateWindow(
            title.empty() ? "LInVx" : title.c_str(), window->x, window->y, window->width,
            window->height, flags);
        if (sdl != nullptr) {
            window->sdlWindow = sdl;
            window->fullscreen = borderlessFullscreen;
            syncWindowGeometry(window);
            if (startWindowed && parent == nullptr) {
                applyWindowStyle(window);
            }
        } else {
            std::fprintf(stderr, "linvx: SDL_CreateWindow failed: %s (headless window)\n",
                         ::SDL_GetError());
        }
    }
#endif
    {
        std::lock_guard lock(g_mu);
        g_windows.push_back(window);
        if (window->sdlWindow != nullptr) {
            g_sdlWindows.emplace(window->sdlWindow, window);
        }
    }
    if (window->proc != nullptr) {
        const LRESULT created =
            window->proc(handleFor(window), kWmCreate, 0, reinterpret_cast<std::intptr_t>(param));
        if (created == -1) {
            std::lock_guard lock(g_mu);
            g_windows.erase(std::remove(g_windows.begin(), g_windows.end(), window), g_windows.end());
            g_sdlWindows.erase(window->sdlWindow);
#ifdef LINVX_HAVE_SDL2
            if (window->sdlWindow != nullptr) {
                ::SDL_DestroyWindow(static_cast<SDL_Window*>(window->sdlWindow));
            }
#endif
            delete window;
            return nullptr;
        }
    }
    return handleFor(window);
}

extern "C" HWND WINAPI CreateWindowExA(DWORD exStyle, const char* className, const char* title,
                                       DWORD style, int x, int y, int width, int height, HWND parent,
                                       void*, void*, void* param) {
    if (className == nullptr) {
        setError(1407);
        return nullptr;
    }
    // ATOM form: a small integer in place of a name pointer.
    std::string name;
    if (reinterpret_cast<std::uintptr_t>(className) < 0x10000) {
        const auto atom = static_cast<std::uint16_t>(reinterpret_cast<std::uintptr_t>(className));
        std::lock_guard lock(g_mu);
        for (const auto& cls : g_classes) {
            if (cls->atom == atom) {
                name = cls->name;
                break;
            }
        }
        if (name.empty()) {
            setError(1407);
            return nullptr;
        }
    } else {
        name = className;
    }
    return createWindow(name, title == nullptr ? "" : title, false, static_cast<std::int32_t>(style),
                        static_cast<std::int32_t>(exStyle), x, y, width, height, parent, param);
}

extern "C" HWND WINAPI CreateWindowExW(DWORD exStyle, const std::uint16_t* className,
                                       const std::uint16_t* title, DWORD style, int x, int y,
                                       int width, int height, HWND parent, void*, void*,
                                       void* param) {
    if (className == nullptr) {
        setError(1407);
        return nullptr;
    }
    return createWindow(toUtf8(className), toUtf8(title), true, static_cast<std::int32_t>(style),
                        static_cast<std::int32_t>(exStyle), x, y, width, height, parent, param);
}

extern "C" BOOL WINAPI DestroyWindow(HWND handle) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400); // ERROR_INVALID_WINDOW_HANDLE
        return kFalse;
    }
    if (window->proc != nullptr) {
        (void)window->proc(handle, kWmDestroy, 0, 0);
    }
    {
        std::lock_guard lock(g_mu);
        g_windows.erase(std::remove(g_windows.begin(), g_windows.end(), window), g_windows.end());
        g_sdlWindows.erase(window->sdlWindow);
        if (g_active == window) g_active = nullptr;
        if (g_focus == window) g_focus = nullptr;
        if (g_capture == window) g_capture = nullptr;
        if (g_foreground == window) g_foreground = nullptr;
    }
#ifdef LINVX_HAVE_SDL2
    if (window->sdlWindow != nullptr) {
        ::SDL_DestroyWindow(static_cast<SDL_Window*>(window->sdlWindow));
    }
#endif
    delete window;
    return kTrue;
}

extern "C" BOOL WINAPI IsWindow(HWND handle) { return isWindowHandle(handle) ? kTrue : kFalse; }

extern "C" BOOL WINAPI ShowWindow(HWND handle, int command) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return kFalse;
    }
    const bool wasVisible = window->visible;
    window->visible = command != 0; // SW_HIDE unless maximized/minimized/restore below
#ifdef LINVX_HAVE_SDL2
    if (window->sdlWindow != nullptr) {
        auto* sdl = static_cast<SDL_Window*>(window->sdlWindow);
        switch (command) {
        case 0: // SW_HIDE
            window->visible = false;
            ::SDL_HideWindow(sdl);
            break;
        case 3: // SW_MAXIMIZE / SW_SHOWMAXIMIZED
            window->visible = true;
            window->maximized = true;
            window->minimized = false;
            ::SDL_MaximizeWindow(sdl);
            ::SDL_ShowWindow(sdl);
            break;
        case 2: // SW_SHOWMINIMIZED
        case 6: // SW_MINIMIZE
            window->visible = true;
            window->minimized = true;
            window->maximized = false;
            ::SDL_MinimizeWindow(sdl);
            ::SDL_ShowWindow(sdl);
            break;
        case 9: // SW_RESTORE
            window->visible = true;
            window->minimized = false;
            window->maximized = false;
            ::SDL_RestoreWindow(sdl);
            ::SDL_ShowWindow(sdl);
            break;
        default:
            window->visible = true;
            ::SDL_ShowWindow(sdl);
            break;
        }
    }
#endif
    if (window->visible && window->parent == nullptr) {
        std::lock_guard lock(g_mu);
        g_foreground = window;
        g_active = window;
    }
    if (window->sdlWindow != nullptr) {
        syncWindowGeometry(window);
    }
    PostMessageA(handle, 0x0018u, window->visible ? 1u : 0u, 0); // WM_SHOWWINDOW
    if (window->visible) {
        postWindowGeometry(window);
    }
    return wasVisible ? kTrue : kFalse;
}

extern "C" BOOL WINAPI UpdateWindow(HWND handle) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return kFalse;
    }
    if (window->visible && window->proc != nullptr) {
        (void)window->proc(handle, kWmPaint, 0, 0);
    }
    return kTrue;
}

extern "C" BOOL WINAPI MoveWindow(HWND handle, int x, int y, int width, int height, BOOL) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return kFalse;
    }
    window->x = x;
    window->y = y;
    window->width = width;
    window->height = height;
#ifdef LINVX_HAVE_SDL2
    if (window->sdlWindow != nullptr) {
        auto* sdl = static_cast<SDL_Window*>(window->sdlWindow);
        ::SDL_SetWindowPosition(sdl, x, y);
        ::SDL_SetWindowSize(sdl, width, height);
        syncWindowGeometry(window);
    }
#endif
    postWindowGeometry(window);
    return kTrue;
}

extern "C" BOOL WINAPI SetWindowPos(HWND handle, void*, int x, int y, int width, int height,
                                    DWORD flags) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return kFalse;
    }
    if ((flags & 0x0002u) == 0) { // SWP_NOMOVE
        window->x = x;
        window->y = y;
    }
    if ((flags & 0x0001u) == 0) { // SWP_NOSIZE
        window->width = width;
        window->height = height;
    }
#ifdef LINVX_HAVE_SDL2
    if (window->sdlWindow != nullptr) {
        auto* sdl = static_cast<SDL_Window*>(window->sdlWindow);
        if ((flags & 0x0002u) == 0) {
            ::SDL_SetWindowPosition(sdl, x, y);
        }
        if ((flags & 0x0001u) == 0) {
            ::SDL_SetWindowSize(sdl, width, height);
        }
        syncWindowGeometry(window);
    }
#endif
    if ((flags & 0x0040u) != 0) { // SWP_SHOWWINDOW
        ShowWindow(handle, 5); // SW_SHOW
    } else if ((flags & 0x0080u) != 0) { // SWP_HIDEWINDOW
        ShowWindow(handle, 0); // SW_HIDE
    } else {
        postWindowGeometry(window);
    }
    return kTrue;
}

extern "C" BOOL WINAPI GetWindowRect(HWND handle, Rect* rect) {
    Window* window = asWindow(handle);
    if (window == nullptr || rect == nullptr) {
        setError(1400);
        return kFalse;
    }
    if (handle != handleFor(desktopWindow())) {
        syncWindowGeometry(window);
    }
    *rect = {window->x, window->y, window->x + window->width, window->y + window->height};
    return kTrue;
}

extern "C" void* WINAPI MonitorFromWindow(HWND, DWORD) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
}

extern "C" BOOL WINAPI GetMonitorInfoA(void* monitor, MonitorInfo* info) {
    if (monitor == nullptr || info == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const HostDisplayMode mode = hostDesktopDisplayModeImpl();
    info->rcMonitor = {0, 0, mode.width, mode.height};
    info->rcWork = info->rcMonitor;
    info->dwFlags = 1; // MONITORINFOF_PRIMARY
    return kTrue;
}

extern "C" BOOL WINAPI GetMonitorInfoW(void* monitor, MonitorInfo* info) {
    return GetMonitorInfoA(monitor, info);
}

extern "C" BOOL WINAPI GetClientRect(HWND handle, Rect* rect) {
    Window* window = asWindow(handle);
    if (window == nullptr || rect == nullptr) {
        setError(1400);
        return kFalse;
    }
    if (handle != handleFor(desktopWindow())) {
        syncWindowGeometry(window);
    }
    *rect = {0, 0, window->width, window->height};
    return kTrue;
}

struct WindowPlacement {
    DWORD length = 0;
    DWORD flags = 0;
    DWORD showCmd = 0;
    struct { std::int32_t x = 0, y = 0; } ptMinPosition{};
    struct { std::int32_t x = 0, y = 0; } ptMaxPosition{};
    Rect rcNormalPosition{};
};
static_assert(sizeof(WindowPlacement) == 44);

extern "C" BOOL WINAPI GetWindowPlacement(HWND handle, WindowPlacement* placement) {
    Window* window = asWindow(handle);
    if (window == nullptr || placement == nullptr ||
        placement->length < sizeof(WindowPlacement)) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    syncWindowGeometry(window);
    placement->length = sizeof(WindowPlacement);
    placement->flags = 0;
    placement->showCmd = window->minimized ? 6u : (window->maximized ? 3u : 1u);
    placement->ptMinPosition = {0, 0};
    placement->ptMaxPosition = {0, 0};
    placement->rcNormalPosition = {window->x, window->y, window->x + window->width,
                                   window->y + window->height};
    return kTrue;
}

extern "C" BOOL WINAPI SetWindowPlacement(HWND handle, const WindowPlacement* placement) {
    Window* window = asWindow(handle);
    if (window == nullptr || placement == nullptr ||
        placement->length < sizeof(WindowPlacement)) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    const Rect& normal = placement->rcNormalPosition;
    if (normal.right > normal.left && normal.bottom > normal.top) {
        window->x = normal.left;
        window->y = normal.top;
        window->width = normal.right - normal.left;
        window->height = normal.bottom - normal.top;
#ifdef LINVX_HAVE_SDL2
        if (window->sdlWindow != nullptr) {
            auto* sdl = static_cast<SDL_Window*>(window->sdlWindow);
            ::SDL_SetWindowPosition(sdl, window->x, window->y);
            ::SDL_SetWindowSize(sdl, window->width, window->height);
        }
#endif
    }
    if (placement->showCmd == 0) {
        window->visible = true;
    } else {
        ShowWindow(handle, static_cast<int>(placement->showCmd));
    }
#ifdef LINVX_HAVE_SDL2
    if (window->sdlWindow != nullptr) {
        syncWindowGeometry(window);
    }
#endif
    postWindowGeometry(window);
    return kTrue;
}

extern "C" BOOL WINAPI AdjustWindowRect(Rect* rect, DWORD style, BOOL) {
    if (rect == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    constexpr std::int32_t frame = 8;
    const bool caption = (style & 0x00c00000u) != 0; // WS_CAPTION
    rect->left -= frame;
    rect->right += frame;
    rect->bottom += frame;
    rect->top -= frame + (caption ? 23 : 0);
    return kTrue;
}

extern "C" void WINAPI SetRect(Rect* rect, int x1, int y1, int x2, int y2) {
    if (rect != nullptr) {
        *rect = {x1, y1, x2, y2};
    }
}

extern "C" BOOL WINAPI EnableWindow(HWND handle, BOOL enable) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return kFalse;
    }
    const bool was = window->enabled;
    window->enabled = enable != 0;
    return was ? kTrue : kFalse;
}

extern "C" BOOL WINAPI IsWindowVisible(HWND handle) {
    Window* window = asWindow(handle);
    return window != nullptr && window->visible ? kTrue : kFalse;
}
extern "C" BOOL WINAPI IsWindowEnabled(HWND handle) {
    Window* window = asWindow(handle);
    return window != nullptr && window->enabled ? kTrue : kFalse;
}
extern "C" BOOL WINAPI IsWindowUnicode(HWND handle) {
    Window* window = asWindow(handle);
    return window != nullptr && window->unicode ? kTrue : kFalse;
}
extern "C" BOOL WINAPI IsIconic(HWND) { return kFalse; }

extern "C" HWND WINAPI GetParent(HWND handle) {
    Window* window = asWindow(handle);
    return window == nullptr ? nullptr : static_cast<HWND>(window->parent);
}

extern "C" HWND WINAPI GetWindow(HWND handle, DWORD command) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return nullptr;
    }
    std::lock_guard lock(g_mu);
    if (command == 4) { // GW_OWNER: top-level windows own themselves here
        return window->parent == nullptr ? handle : static_cast<HWND>(window->parent);
    }
    if (command == 5) { // GW_CHILD
        for (Window* candidate : g_windows) {
            if (candidate->parent == handle) {
                return handleFor(candidate);
            }
        }
        return nullptr;
    }
    if (command == 2) { // GW_HWNDNEXT
        for (std::size_t i = 0; i + 1 < g_windows.size(); ++i) {
            if (g_windows[i] == window) {
                return handleFor(g_windows[i + 1]);
            }
        }
        return nullptr;
    }
    if (command == 3) { // GW_HWNDPREV
        for (std::size_t i = 1; i < g_windows.size(); ++i) {
            if (g_windows[i] == window) {
                return handleFor(g_windows[i - 1]);
            }
        }
        return nullptr;
    }
    return handle; // FIRST/LAST: approximate with self
}

extern "C" HWND WINAPI GetTopWindow(HWND handle) {
    if (handle == nullptr) {
        std::lock_guard lock(g_mu);
        return g_windows.empty() ? nullptr : handleFor(g_windows.front());
    }
    return GetWindow(handle, 5);
}

extern "C" HWND WINAPI GetDesktopWindow() { return desktopWindow(); }

extern "C" HWND WINAPI GetActiveWindow() {
    std::lock_guard lock(g_mu);
    return handleFor(g_active);
}
extern "C" HWND WINAPI SetActiveWindow(HWND handle) {
    Window* window = asWindow(handle);
    std::lock_guard lock(g_mu);
    HWND previous = handleFor(g_active);
    g_active = window;
    return previous;
}
extern "C" HWND WINAPI GetForegroundWindow() {
    std::lock_guard lock(g_mu);
    return handleFor(g_foreground);
}
extern "C" BOOL WINAPI SetForegroundWindow(HWND handle) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        return kFalse;
    }
    std::lock_guard lock(g_mu);
    g_foreground = window;
    g_active = window;
    return kTrue;
}
extern "C" HWND WINAPI GetFocus() {
    std::lock_guard lock(g_mu);
    return handleFor(g_focus);
}
extern "C" HWND WINAPI SetFocus(HWND handle) {
    Window* window = asWindow(handle);
    std::lock_guard lock(g_mu);
    HWND previous = handleFor(g_focus);
    g_focus = window;
    if (window != nullptr) {
        g_active = window;
    }
    return previous;
}
extern "C" HWND WINAPI GetCapture() {
    std::lock_guard lock(g_mu);
    return handleFor(g_capture);
}
extern "C" HWND WINAPI SetCapture(HWND handle) {
    Window* window = asWindow(handle);
    std::lock_guard lock(g_mu);
    HWND previous = handleFor(g_capture);
    g_capture = window;
    return previous;
}
extern "C" BOOL WINAPI ReleaseCapture() {
    std::lock_guard lock(g_mu);
    g_capture = nullptr;
    return kTrue;
}

extern "C" BOOL WINAPI SetWindowTextA(HWND handle, const char* text) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return kFalse;
    }
    window->title = text == nullptr ? "" : text;
    return kTrue;
}
extern "C" BOOL WINAPI SetWindowTextW(HWND handle, const std::uint16_t* text) {
    return SetWindowTextA(handle, toUtf8(text).c_str());
}

extern "C" int WINAPI GetWindowTextA(HWND handle, char* buffer, int maxChars) {
    Window* window = asWindow(handle);
    if (window == nullptr || buffer == nullptr || maxChars <= 0) {
        return 0;
    }
    const DWORD written = copyToBuffer(buffer, static_cast<DWORD>(maxChars), window->title);
    return static_cast<int>(std::min<DWORD>(written - 1, static_cast<DWORD>(maxChars - 1)));
}
extern "C" int WINAPI GetWindowTextW(HWND handle, std::uint16_t* buffer, int maxChars) {
    Window* window = asWindow(handle);
    if (window == nullptr || buffer == nullptr || maxChars <= 0) {
        return 0;
    }
    const DWORD written = copyToWideBuffer(buffer, static_cast<DWORD>(maxChars), toWide(window->title));
    return static_cast<int>(std::min<DWORD>(written - 1, static_cast<DWORD>(maxChars - 1)));
}

extern "C" int WINAPI GetWindowTextLengthA(HWND handle) {
    Window* window = asWindow(handle);
    return window == nullptr ? 0 : static_cast<int>(window->title.size());
}
extern "C" int WINAPI GetWindowTextLengthW(HWND handle) { return GetWindowTextLengthA(handle); }

extern "C" std::intptr_t WINAPI GetWindowLongA(HWND handle, int index) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return 0;
    }
    switch (index) {
    case -4: return reinterpret_cast<std::intptr_t>(window->proc);
    case -6: return reinterpret_cast<std::intptr_t>(window->cls != nullptr ? window->cls->instance : nullptr);
    case -16: return window->style;
    case -20: return window->exStyle;
    case -21: return static_cast<std::intptr_t>(window->userData);
    default: return 0;
    }
}
extern "C" std::intptr_t WINAPI GetWindowLongW(HWND handle, int index) { return GetWindowLongA(handle, index); }

extern "C" std::intptr_t WINAPI SetWindowLongA(HWND handle, int index, std::int32_t value) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        setError(1400);
        return 0;
    }
    switch (index) {
    case -4: {
        auto* previous = window->proc;
        window->proc = reinterpret_cast<WndProc>(static_cast<std::uintptr_t>(value));
        return reinterpret_cast<std::intptr_t>(previous);
    }
    case -16: {
        const std::int32_t old = window->style;
        window->style = value;
        applyWindowStyle(window);
        return old;
    }
    case -20: {
        const std::int32_t old = window->exStyle;
        window->exStyle = value;
        return old;
    }
    case -21: {
        const std::intptr_t old = window->userData;
        window->userData = value;
        return old;
    }
    default:
        return 0;
    }
}
extern "C" std::intptr_t WINAPI SetWindowLongW(HWND handle, int index, std::int32_t value) {
    return SetWindowLongA(handle, index, value);
}

extern "C" std::uintptr_t WINAPI GetClassLongA(HWND handle, int index) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        return 0;
    }
    if (index == -4) {
        return reinterpret_cast<std::uintptr_t>(window->proc);
    }
    if (index == -6) {
        return reinterpret_cast<std::uintptr_t>(window->cls != nullptr ? window->cls->instance : nullptr);
    }
    return 0;
}
extern "C" std::uintptr_t WINAPI GetClassLongW(HWND handle, int index) { return GetClassLongA(handle, index); }

extern "C" BOOL WINAPI GetWindowInfo(HWND handle, void* info) {
    Window* window = asWindow(handle);
    if (window == nullptr || info == nullptr) {
        setError(1400);
        return kFalse;
    }
    auto* out = static_cast<unsigned char*>(info);
    const DWORD cbSize = *reinterpret_cast<DWORD*>(out);
    if (cbSize < 60) {
        return kFalse;
    }
    syncWindowGeometry(window);
    std::memset(out, 0, std::min<DWORD>(cbSize, 60));
    *reinterpret_cast<DWORD*>(out) = cbSize;
    auto* rectWindow = reinterpret_cast<Rect*>(out + 4);
    auto* rectClient = reinterpret_cast<Rect*>(out + 20);
    *rectWindow = {window->x, window->y, window->x + window->width, window->y + window->height};
    *rectClient = {0, 0, window->width, window->height};
    *reinterpret_cast<DWORD*>(out + 36) = static_cast<DWORD>(window->style);
    *reinterpret_cast<DWORD*>(out + 40) = static_cast<DWORD>(window->exStyle);
    return kTrue;
}

extern "C" BOOL WINAPI GetTitleBarInfo(HWND handle, void* info) {
    Window* window = asWindow(handle);
    if (window == nullptr || info == nullptr) {
        setError(1400);
        return kFalse;
    }
    auto* out = static_cast<unsigned char*>(info);
    const DWORD cbSize = *reinterpret_cast<DWORD*>(out);
    if (cbSize < 84) {
        return kFalse;
    }
    std::memset(out, 0, std::min<DWORD>(cbSize, 84));
    *reinterpret_cast<DWORD*>(out) = cbSize;
    auto* rect = reinterpret_cast<Rect*>(out + 4);
    *rect = {window->x + 4, window->y + 4, window->x + window->width - 4, window->y + 27};
    return kTrue;
}

// --- messages ----------------------------------------------------------------------

LRESULT callProc(Window* window, std::uint32_t msg, std::uintptr_t w, std::int32_t l) {
    if (window != nullptr && window->proc != nullptr) {
        return static_cast<LRESULT>(callTitleProc4(
            reinterpret_cast<void*>(window->proc),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(handleFor(window))),
            msg, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(l)));
    }
    return 0;
}

extern "C" LRESULT WINAPI DefWindowProcA(HWND, std::uint32_t, std::uintptr_t, std::int32_t) { return 0; }
extern "C" LRESULT WINAPI DefWindowProcW(HWND, std::uint32_t, std::uintptr_t, std::int32_t) { return 0; }

extern "C" BOOL WINAPI PostMessageA(HWND handle, std::uint32_t message, std::uintptr_t w,
                                    std::int32_t l) {
    {
        std::lock_guard lock(g_mu);
        g_queue.push_back(Msg{handle, message, w, l, 0, {0, 0}});
    }
    g_queueCv.notify_one();
    return kTrue;
}
extern "C" BOOL WINAPI PostMessageW(HWND handle, std::uint32_t message, std::uintptr_t w,
                                    std::int32_t l) {
    return PostMessageA(handle, message, w, l);
}

extern "C" void WINAPI PostQuitMessage(int exitCode) {
    {
        std::lock_guard lock(g_mu);
        g_queue.push_back(Msg{nullptr, 0x0012, static_cast<std::uintptr_t>(exitCode), 0, 0, {0, 0}});
    }
    g_queueCv.notify_all();
}

Window* windowForSdlId(std::uint32_t id) {
#ifdef LINVX_HAVE_SDL2
    SDL_Window* sdl = ::SDL_GetWindowFromID(id);
    if (sdl == nullptr) return nullptr;
    std::lock_guard lock(g_mu);
    auto it = g_sdlWindows.find(sdl);
    return it == g_sdlWindows.end() ? nullptr : it->second;
#else
    (void)id;
    return nullptr;
#endif
}

#ifdef LINVX_HAVE_SDL2
bool traceSdlInputEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE") != nullptr;
    return enabled;
}

std::uint32_t hostButtonBitForSdl(int button) {
    switch (button) {
    case SDL_CONTROLLER_BUTTON_A: return hostControllerButtonBit(kHostButtonA);
    case SDL_CONTROLLER_BUTTON_B: return hostControllerButtonBit(kHostButtonB);
    case SDL_CONTROLLER_BUTTON_X: return hostControllerButtonBit(kHostButtonX);
    case SDL_CONTROLLER_BUTTON_Y: return hostControllerButtonBit(kHostButtonY);
    case SDL_CONTROLLER_BUTTON_BACK: return hostControllerButtonBit(kHostButtonBack);
    case SDL_CONTROLLER_BUTTON_GUIDE: return hostControllerButtonBit(kHostButtonGuide);
    case SDL_CONTROLLER_BUTTON_START: return hostControllerButtonBit(kHostButtonStart);
    case SDL_CONTROLLER_BUTTON_LEFTSTICK: return hostControllerButtonBit(kHostButtonLeftStick);
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return hostControllerButtonBit(kHostButtonRightStick);
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
        return hostControllerButtonBit(kHostButtonLeftShoulder);
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
        return hostControllerButtonBit(kHostButtonRightShoulder);
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return hostControllerButtonBit(kHostButtonDpadUp);
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return hostControllerButtonBit(kHostButtonDpadDown);
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return hostControllerButtonBit(kHostButtonDpadLeft);
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return hostControllerButtonBit(kHostButtonDpadRight);
    case SDL_CONTROLLER_BUTTON_MISC1: return hostControllerButtonBit(kHostButtonMisc1);
    case SDL_CONTROLLER_BUTTON_PADDLE1: return hostControllerButtonBit(kHostButtonPaddle1);
    case SDL_CONTROLLER_BUTTON_PADDLE2: return hostControllerButtonBit(kHostButtonPaddle2);
    case SDL_CONTROLLER_BUTTON_PADDLE3: return hostControllerButtonBit(kHostButtonPaddle3);
    case SDL_CONTROLLER_BUTTON_PADDLE4: return hostControllerButtonBit(kHostButtonPaddle4);
    case SDL_CONTROLLER_BUTTON_TOUCHPAD: return hostControllerButtonBit(kHostButtonTouchpad);
    default: return 0;
    }
}

int hostAxisForSdl(int axis) {
    switch (axis) {
    case SDL_CONTROLLER_AXIS_LEFTX: return static_cast<int>(kHostAxisLeftX);
    case SDL_CONTROLLER_AXIS_LEFTY: return static_cast<int>(kHostAxisLeftY);
    case SDL_CONTROLLER_AXIS_RIGHTX: return static_cast<int>(kHostAxisRightX);
    case SDL_CONTROLLER_AXIS_RIGHTY: return static_cast<int>(kHostAxisRightY);
    case SDL_CONTROLLER_AXIS_TRIGGERLEFT: return static_cast<int>(kHostAxisLeftTrigger);
    case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: return static_cast<int>(kHostAxisRightTrigger);
    default: return -1;
    }
}

std::int32_t clampStickValue(int value) {
    return std::clamp(value, -32768, 32767);
}

std::int32_t clampTriggerValue(int value) {
    return std::clamp(value, 0, 32767);
}

HostControllerState readCurrentControllerState(SDL_GameController* handle) {
    HostControllerState state;
    state.attached = true;
    if (handle == nullptr) return state;
    state.axes[kHostAxisLeftX] = clampStickValue(
        ::SDL_GameControllerGetAxis(handle, SDL_CONTROLLER_AXIS_LEFTX));
    state.axes[kHostAxisLeftY] = clampStickValue(
        ::SDL_GameControllerGetAxis(handle, SDL_CONTROLLER_AXIS_LEFTY));
    state.axes[kHostAxisRightX] = clampStickValue(
        ::SDL_GameControllerGetAxis(handle, SDL_CONTROLLER_AXIS_RIGHTX));
    state.axes[kHostAxisRightY] = clampStickValue(
        ::SDL_GameControllerGetAxis(handle, SDL_CONTROLLER_AXIS_RIGHTY));
    state.axes[kHostAxisLeftTrigger] = clampTriggerValue(
        ::SDL_GameControllerGetAxis(handle, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
    state.axes[kHostAxisRightTrigger] = clampTriggerValue(
        ::SDL_GameControllerGetAxis(handle, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
    for (int button = 0; button < SDL_CONTROLLER_BUTTON_MAX; ++button) {
        if (::SDL_GameControllerGetButton(handle, static_cast<SDL_GameControllerButton>(button)) != 0) {
            state.buttons |= hostButtonBitForSdl(button);
        }
    }
    return state;
}

void addSdlControllerByIndex(int deviceIndex) {
    if (deviceIndex < 0 || ::SDL_IsGameController(deviceIndex) == SDL_FALSE) {
        return;
    }
    SDL_GameController* handle = ::SDL_GameControllerOpen(deviceIndex);
    if (handle == nullptr) {
        return;
    }
    SDL_Joystick* joystick = ::SDL_GameControllerGetJoystick(handle);
    const SDL_JoystickID instanceId = joystick != nullptr ? ::SDL_JoystickInstanceID(joystick) : -1;
    if (instanceId < 0) {
        ::SDL_GameControllerClose(handle);
        return;
    }

    const char* rawName = ::SDL_GameControllerName(handle);
    if (rawName == nullptr || rawName[0] == '\0') {
        rawName = joystick != nullptr ? ::SDL_JoystickName(joystick) : nullptr;
    }
    if (rawName == nullptr || rawName[0] == '\0') {
        rawName = "Game Controller";
    }
    const SDL_JoystickGUID sdlGuid = joystick != nullptr
        ? ::SDL_JoystickGetGUID(joystick)
        : SDL_JoystickGUID{};
    HostControllerInfo info;
    info.instanceId = static_cast<std::uint32_t>(instanceId);
    info.attached = true;
    std::strncpy(info.name, rawName, sizeof(info.name) - 1);
    info.name[sizeof(info.name) - 1] = '\0';
    std::memcpy(info.productGuid, sdlGuid.data, sizeof(info.productGuid));
    std::memcpy(info.instanceGuid, sdlGuid.data, sizeof(info.instanceGuid));

    std::uint32_t guidHash = 2166136261u;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(info.name); *p != 0; ++p) {
        guidHash ^= *p;
        guidHash *= 16777619u;
    }
    const HostControllerState state = readCurrentControllerState(handle);

    SDL_GameController* toClose = nullptr;
    {
        std::lock_guard lock(g_inputMu);
        for (const SdlControllerEntry& entry : g_controllers) {
            if (entry.info.instanceId == info.instanceId) {
                toClose = handle;
                break;
            }
        }
        if (toClose == nullptr) {
            std::uint32_t slot = 0xFFFFFFFFu;
            for (std::uint32_t candidate = 0; candidate < 4; ++candidate) {
                bool used = false;
                for (const SdlControllerEntry& entry : g_controllers) {
                    if (entry.info.xinputSlot == candidate) {
                        used = true;
                        break;
                    }
                }
                if (!used) {
                    slot = candidate;
                    break;
                }
            }
            info.xinputSlot = slot;
            guidHash ^= slot + 0x9e3779b9u;
            info.instanceGuid[12] = static_cast<std::uint8_t>(guidHash);
            info.instanceGuid[13] = static_cast<std::uint8_t>(guidHash >> 8);
            info.instanceGuid[14] = static_cast<std::uint8_t>(guidHash >> 16);
            info.instanceGuid[15] = static_cast<std::uint8_t>(guidHash >> 24);
            g_controllers.push_back(SdlControllerEntry{info, state, handle});
            if (traceSdlInputEnabled()) {
                std::fprintf(stderr, "linvx: controller added: %s (instance=%u slot=%u)\n",
                             info.name, info.instanceId, info.xinputSlot);
            }
        }
    }
    if (toClose != nullptr) {
        ::SDL_GameControllerClose(toClose);
    }
}

void removeSdlControllerByInstance(std::uint32_t instanceId) {
    SDL_GameController* handle = nullptr;
    {
        std::lock_guard lock(g_inputMu);
        for (auto it = g_controllers.begin(); it != g_controllers.end(); ++it) {
            if (it->info.instanceId == instanceId) {
                handle = it->handle;
                if (traceSdlInputEnabled()) {
                    std::fprintf(stderr, "linvx: controller removed: %s (instance=%u)\n",
                                 it->info.name, it->info.instanceId);
                }
                g_controllers.erase(it);
                break;
            }
        }
    }
    if (handle != nullptr) {
        ::SDL_GameControllerClose(handle);
    }
}

void closeSdlControllers() {
    std::vector<SDL_GameController*> handles;
    {
        std::lock_guard lock(g_inputMu);
        for (SdlControllerEntry& entry : g_controllers) {
            if (entry.handle != nullptr) {
                handles.push_back(entry.handle);
            }
        }
        g_controllers.clear();
    }
    for (SDL_GameController* handle : handles) {
        ::SDL_GameControllerClose(handle);
    }
}
#else
void addSdlControllerByIndex(int) {}
void removeSdlControllerByInstance(std::uint32_t) {}
void closeSdlControllers() {}
#endif

HWND inputTargetWindow(std::uint32_t sdlWindowId) {
    if (Window* w = windowForSdlId(sdlWindowId)) {
        return handleFor(w);
    }
    std::lock_guard lock(g_mu);
    Window* w = g_foreground != nullptr ? g_foreground : g_active;
    if (w != nullptr) return handleFor(w);
    for (Window* candidate : g_windows) {
        if (candidate != nullptr && candidate->visible && candidate->sdlWindow != nullptr) {
            return handleFor(candidate);
        }
    }
    return nullptr;
}

std::uintptr_t mouseButtonWParamLocked() {
    std::uintptr_t w = 0;
    if (g_inputState.mouseButtons[0] & 0x80) w |= 0x0001; // MK_LBUTTON
    if (g_inputState.mouseButtons[1] & 0x80) w |= 0x0002; // MK_RBUTTON
    if (g_inputState.mouseButtons[2] & 0x80) w |= 0x0010; // MK_MBUTTON
    if (g_inputState.mouseButtons[3] & 0x80) w |= 0x0020; // MK_XBUTTON1
    if (g_inputState.mouseButtons[4] & 0x80) w |= 0x0040; // MK_XBUTTON2
    if ((g_inputState.vk[0x10] & 0x80) != 0) w |= 0x0004; // MK_SHIFT
    if ((g_inputState.vk[0x11] & 0x80) != 0) w |= 0x0008; // MK_CONTROL
    return w;
}

std::int32_t mouseLParam(int x, int y) {
    return static_cast<std::int32_t>((static_cast<std::uint16_t>(x) & 0xffffu) |
                                     (static_cast<std::uint32_t>(static_cast<std::uint16_t>(y)) << 16));
}

void pollSdlEvents() {
#ifdef LINVX_HAVE_SDL2
    if (!g_sdlReady.load()) {
        return;
    }
    std::lock_guard eventLock(g_sdlEventMu);
    SDL_Event ev{};
    while (::SDL_PollEvent(&ev) != 0) {
        if (ev.type == SDL_QUIT) {
            closeSdlControllers();
            PostQuitMessage(0);
        } else if (ev.type == SDL_WINDOWEVENT) {
            Window* window = windowForSdlId(ev.window.windowID);
            HWND hwnd = window != nullptr ? handleFor(window) : nullptr;
            if (ev.window.event == SDL_WINDOWEVENT_CLOSE) {
                if (hwnd != nullptr) {
                    PostMessageA(hwnd, 0x0010, 0, 0); // WM_CLOSE
                }
            } else if (window != nullptr && hwnd != nullptr) {
                switch (ev.window.event) {
                case SDL_WINDOWEVENT_SIZE_CHANGED:
                case SDL_WINDOWEVENT_RESIZED: {
                    syncWindowGeometry(window);
                    const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, window->width)) & 0xffffu;
                    const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, window->height)) & 0xffffu;
                    PostMessageA(hwnd, 0x0005u, 0, static_cast<std::int32_t>((h << 16) | w));
                    break;
                }
                case SDL_WINDOWEVENT_MOVED: {
                    syncWindowGeometry(window);
                    const std::uint32_t x = static_cast<std::uint32_t>(window->x) & 0xffffu;
                    const std::uint32_t y = static_cast<std::uint32_t>(window->y) & 0xffffu;
                    PostMessageA(hwnd, 0x0003u, 0, static_cast<std::int32_t>((y << 16) | x));
                    break;
                }
                case SDL_WINDOWEVENT_SHOWN:
                    window->visible = true;
                    PostMessageA(hwnd, 0x0018u, 1, 0);
                    break;
                case SDL_WINDOWEVENT_HIDDEN:
                    window->visible = false;
                    PostMessageA(hwnd, 0x0018u, 0, 0);
                    break;
                case SDL_WINDOWEVENT_FOCUS_GAINED: {
                    {
                        std::lock_guard lock(g_mu);
                        g_foreground = window;
                        g_active = window;
                    }
                    PostMessageA(hwnd, 0x0006u, 1, 0); // WM_ACTIVATE WA_ACTIVE
                    PostMessageA(hwnd, 0x0007u, reinterpret_cast<std::uintptr_t>(hwnd), 0); // WM_SETFOCUS
                    break;
                }
                case SDL_WINDOWEVENT_FOCUS_LOST: {
                    {
                        std::lock_guard lock(g_inputMu);
                        std::memset(g_inputState.dik, 0, sizeof(g_inputState.dik));
                        std::memset(g_inputState.vk, 0, sizeof(g_inputState.vk));
                        if (g_inputState.capsLock) g_inputState.vk[0x14] |= 0x01;
                        if (g_inputState.numLock) g_inputState.vk[0x90] |= 0x01;
                        if (g_inputState.scrollLock) g_inputState.vk[0x91] |= 0x01;
                        g_inputState.mouseDx = 0;
                        g_inputState.mouseDy = 0;
                        g_inputState.mouseDz = 0;
                        std::memset(g_inputState.mouseButtons, 0, sizeof(g_inputState.mouseButtons));
                        g_inputState.wheelRemainderX = 0.0f;
                        g_inputState.wheelRemainderY = 0.0f;
                    }
                    PostMessageA(hwnd, 0x0006u, 0, 0); // WM_ACTIVATE WA_INACTIVE
                    PostMessageA(hwnd, 0x0008u, reinterpret_cast<std::uintptr_t>(hwnd), 0); // WM_KILLFOCUS
                    break;
                }
                case SDL_WINDOWEVENT_MAXIMIZED:
                    window->maximized = true;
                    window->minimized = false;
                    syncWindowGeometry(window);
                    PostMessageA(hwnd, 0x0005u, 2, 0);
                    break;
                case SDL_WINDOWEVENT_MINIMIZED:
                    window->minimized = true;
                    PostMessageA(hwnd, 0x0005u, 1, 0);
                    break;
                case SDL_WINDOWEVENT_RESTORED:
                    window->minimized = false;
                    window->maximized = false;
                    syncWindowGeometry(window);
                    {
                        const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, window->width)) & 0xffffu;
                        const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, window->height)) & 0xffffu;
                        PostMessageA(hwnd, 0x0005u, 0, static_cast<std::int32_t>((h << 16) | w));
                    }
                    break;
                default:
                    break;
                }
            }
        } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
            const keymap::KeyMapping mapping =
                keymap::fromSdlScancode(static_cast<int>(ev.key.keysym.scancode));
            const bool down = ev.type == SDL_KEYDOWN;
            const bool repeat = down && ev.key.repeat != 0;
            const std::uint16_t vk = mapping.vk;
            std::uint32_t lparam = 0;
            bool sysKey = false;
            {
                std::lock_guard lock(g_inputMu);
                const bool altBefore = (g_inputState.vk[0x12] & 0x80) != 0;
                const bool wasDown = vk != 0 && vk < 256 &&
                                     (g_inputState.vk[vk] & 0x80) != 0;
                if (mapping.dik != 0) {
                    g_inputState.dik[mapping.dik] = down ? 0x80u : 0x00u;
                }
                if (vk != 0 && vk < 256) {
                    if (down && !repeat) {
                        if (vk == 0x14) g_inputState.capsLock = !g_inputState.capsLock;
                        else if (vk == 0x90) g_inputState.numLock = !g_inputState.numLock;
                        else if (vk == 0x91) g_inputState.scrollLock = !g_inputState.scrollLock;
                    }
                    std::uint8_t toggle = 0;
                    if (vk == 0x14 && g_inputState.capsLock) toggle = 0x01;
                    if (vk == 0x90 && g_inputState.numLock) toggle = 0x01;
                    if (vk == 0x91 && g_inputState.scrollLock) toggle = 0x01;
                    g_inputState.vk[vk] = static_cast<std::uint8_t>((down ? 0x80u : 0x00u) | toggle);
                }
                g_inputState.vk[0x10] =
                    ((g_inputState.vk[0xA0] | g_inputState.vk[0xA1]) & 0x80) ? 0x80 : 0x00;
                g_inputState.vk[0x11] =
                    ((g_inputState.vk[0xA2] | g_inputState.vk[0xA3]) & 0x80) ? 0x80 : 0x00;
                g_inputState.vk[0x12] =
                    ((g_inputState.vk[0xA4] | g_inputState.vk[0xA5]) & 0x80) ? 0x80 : 0x00;

                const bool altAfter = (g_inputState.vk[0x12] & 0x80) != 0;
                sysKey = vk == 0xA4 || vk == 0xA5 || mapping.baseScan == 0x44 ||
                         altBefore || altAfter;
                lparam = 1u | (static_cast<std::uint32_t>(mapping.baseScan & 0x7Fu) << 16);
                if (mapping.extended) lparam |= (1u << 24);
                if (altBefore || altAfter) lparam |= (1u << 29);
                if (down) {
                    if (repeat || wasDown) lparam |= (1u << 30);
                } else {
                    lparam |= (1u << 30) | (1u << 31);
                }
            }
            const HWND target = inputTargetWindow(ev.key.windowID);
            if (target != nullptr && vk != 0) {
                const std::uint32_t msg = sysKey
                    ? (down ? 0x0104u : 0x0105u) // WM_SYSKEYDOWN/UP
                    : (down ? 0x0100u : 0x0101u); // WM_KEYDOWN/UP
                PostMessageA(target, msg, vk, static_cast<std::int32_t>(lparam));
            }
            if (!repeat) {
                notifyHostInputEvent(HostInputEvent{
                    down ? HostInputEventType::KeyDown : HostInputEventType::KeyUp,
                    static_cast<std::uint32_t>(ev.key.keysym.scancode), 0, 0, ev.key.timestamp});
            }
        } else if (ev.type == SDL_MOUSEMOTION) {
            std::uintptr_t wparam = 0;
            std::int32_t lparam = 0;
            {
                std::lock_guard lock(g_inputMu);
                g_inputState.mouseDx += ev.motion.xrel;
                g_inputState.mouseDy += ev.motion.yrel;
                wparam = mouseButtonWParamLocked();
                lparam = mouseLParam(ev.motion.x, ev.motion.y);
            }
            const HWND target = inputTargetWindow(ev.motion.windowID);
            if (target != nullptr) {
                PostMessageA(target, 0x0200u, wparam, lparam); // WM_MOUSEMOVE
            }
            notifyHostInputEvent(HostInputEvent{HostInputEventType::MouseMove, 0,
                                                ev.motion.xrel, ev.motion.yrel,
                                                ev.motion.timestamp});
        } else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
            const bool down = ev.type == SDL_MOUSEBUTTONDOWN;
            int index = -1;
            std::uint32_t downMsg = 0, upMsg = 0;
            std::uintptr_t extra = 0;
            switch (ev.button.button) {
            case SDL_BUTTON_LEFT: index = 0; downMsg = 0x0201; upMsg = 0x0202; break;
            case SDL_BUTTON_RIGHT: index = 1; downMsg = 0x0204; upMsg = 0x0205; break;
            case SDL_BUTTON_MIDDLE: index = 2; downMsg = 0x0207; upMsg = 0x0208; break;
            case SDL_BUTTON_X1: index = 3; downMsg = 0x020B; upMsg = 0x020C; extra = 1u << 16; break;
            case SDL_BUTTON_X2: index = 4; downMsg = 0x020B; upMsg = 0x020C; extra = 2u << 16; break;
            default: break;
            }
            if (index < 0) continue;
            std::uintptr_t wparam = 0;
            std::int32_t lparam = 0;
            {
                std::lock_guard lock(g_inputMu);
                g_inputState.mouseButtons[index] = down ? 0x80u : 0x00u;
                wparam = mouseButtonWParamLocked() | extra;
                lparam = mouseLParam(ev.button.x, ev.button.y);
            }
            const HWND target = inputTargetWindow(ev.button.windowID);
            if (target != nullptr) {
                PostMessageA(target, down ? downMsg : upMsg, wparam, lparam);
            }
            notifyHostInputEvent(HostInputEvent{
                down ? HostInputEventType::MouseButtonDown : HostInputEventType::MouseButtonUp,
                static_cast<std::uint32_t>(index), 0, 0, ev.button.timestamp});
        } else if (ev.type == SDL_MOUSEWHEEL) {
            float preciseX = static_cast<float>(ev.wheel.x);
            float preciseY = static_cast<float>(ev.wheel.y);
#if SDL_VERSION_ATLEAST(2, 0, 18)
            if (ev.wheel.preciseX != 0.0f) preciseX = ev.wheel.preciseX;
            if (ev.wheel.preciseY != 0.0f) preciseY = ev.wheel.preciseY;
#endif
            if (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
                preciseX = -preciseX;
                preciseY = -preciseY;
            }
            std::int32_t deltaX = 0;
            std::int32_t deltaY = 0;
            std::uintptr_t flags = 0;
            {
                std::lock_guard lock(g_inputMu);
                g_inputState.wheelRemainderX += preciseX;
                g_inputState.wheelRemainderY += preciseY;
                const int ticksX = static_cast<int>(g_inputState.wheelRemainderX);
                const int ticksY = static_cast<int>(g_inputState.wheelRemainderY);
                g_inputState.wheelRemainderX -= static_cast<float>(ticksX);
                g_inputState.wheelRemainderY -= static_cast<float>(ticksY);
                deltaX = ticksX * 120;
                deltaY = ticksY * 120;
                if (deltaY != 0) {
                    g_inputState.mouseDz += deltaY;
                }
                flags = mouseButtonWParamLocked();
            }
            if (deltaX != 0 || deltaY != 0) {
                int screenX = 0;
                int screenY = 0;
                ::SDL_GetGlobalMouseState(&screenX, &screenY);
                const std::int32_t lparam = mouseLParam(screenX, screenY);
                const HWND target = inputTargetWindow(ev.wheel.windowID);
                auto wheelWParam = [&](std::int32_t delta) -> std::uintptr_t {
                    return flags |
                           (static_cast<std::uintptr_t>(static_cast<std::uint16_t>(delta)) << 16);
                };
                if (target != nullptr && deltaY != 0) {
                    PostMessageA(target, 0x020Au, wheelWParam(deltaY), lparam); // WM_MOUSEWHEEL
                }
                if (target != nullptr && deltaX != 0) {
                    PostMessageA(target, 0x020Eu, wheelWParam(deltaX), lparam); // WM_MOUSEHWHEEL
                }
                notifyHostInputEvent(HostInputEvent{HostInputEventType::MouseWheel, 0,
                                                    deltaY, deltaX, ev.wheel.timestamp});
            }
        } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
            addSdlControllerByIndex(ev.cdevice.which);
        } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
            if (ev.cdevice.which >= 0) {
                removeSdlControllerByInstance(static_cast<std::uint32_t>(ev.cdevice.which));
            }
        } else if (ev.type == SDL_CONTROLLERAXISMOTION) {
            const int axis = hostAxisForSdl(ev.caxis.axis);
            if (axis < 0 || ev.caxis.which < 0) continue;
            const std::int32_t value = axis >= static_cast<int>(kHostAxisLeftTrigger)
                ? clampTriggerValue(ev.caxis.value)
                : clampStickValue(ev.caxis.value);
            bool found = false;
            {
                std::lock_guard lock(g_inputMu);
                for (SdlControllerEntry& entry : g_controllers) {
                    if (entry.info.instanceId == static_cast<std::uint32_t>(ev.caxis.which)) {
                        entry.state.axes[axis] = value;
                        entry.state.attached = true;
                        found = true;
                        break;
                    }
                }
            }
            if (found) {
                notifyHostInputEvent(HostInputEvent{
                    HostInputEventType::ControllerAxis,
                    static_cast<std::uint32_t>(ev.caxis.which),
                    axis, 0, ev.caxis.timestamp});
            }
        } else if (ev.type == SDL_CONTROLLERBUTTONDOWN || ev.type == SDL_CONTROLLERBUTTONUP) {
            const std::uint32_t bit = hostButtonBitForSdl(ev.cbutton.button);
            if (bit == 0 || ev.cbutton.which < 0) continue;
            const bool down = ev.type == SDL_CONTROLLERBUTTONDOWN;
            bool found = false;
            {
                std::lock_guard lock(g_inputMu);
                for (SdlControllerEntry& entry : g_controllers) {
                    if (entry.info.instanceId == static_cast<std::uint32_t>(ev.cbutton.which)) {
                        if (down) entry.state.buttons |= bit;
                        else entry.state.buttons &= ~bit;
                        entry.state.attached = true;
                        found = true;
                        break;
                    }
                }
            }
            if (found) {
                notifyHostInputEvent(HostInputEvent{
                    down ? HostInputEventType::ControllerButtonDown
                         : HostInputEventType::ControllerButtonUp,
                    static_cast<std::uint32_t>(ev.cbutton.which),
                    ev.cbutton.button, down ? 1 : 0, ev.cbutton.timestamp});
            }
        }
    }
#endif
}

bool takeMessage(Msg& out, HWND hwnd, std::uint32_t min, std::uint32_t max, bool remove,
                 bool block) {
    for (;;) {
        pollSdlEvents();
        {
            std::unique_lock lock(g_mu);
            for (auto it = g_queue.begin(); it != g_queue.end(); ++it) {
                if (msgMatches(*it, hwnd, min, max)) {
                    out = *it;
                    if (remove) {
                        g_queue.erase(it);
                    }
                    return true;
                }
            }
            if (!block) {
                return false;
            }
            // Timed wait so SDL events (close/quit) are pumped periodically.
            g_queueCv.wait_for(lock, std::chrono::milliseconds(100));
        }
    }
}

extern "C" int WINAPI GetMessageA(Msg* msg, HWND hwnd, std::uint32_t min, std::uint32_t max) {
    if (msg == nullptr) {
        setError(87);
        return -1;
    }
    Msg taken;
    if (!takeMessage(taken, hwnd, min, max, true, true)) {
        return -1;
    }
    *msg = taken;
    return taken.message == 0x0012 ? 0 : 1; // WM_QUIT
}
extern "C" int WINAPI GetMessageW(Msg* msg, HWND hwnd, std::uint32_t min, std::uint32_t max) {
    return GetMessageA(msg, hwnd, min, max);
}

extern "C" BOOL WINAPI PeekMessageA(Msg* msg, HWND hwnd, std::uint32_t min, std::uint32_t max,
                                    DWORD removeFlag) {
    if (msg == nullptr) {
        return kFalse;
    }
    Msg taken;
    if (!takeMessage(taken, hwnd, min, max, (removeFlag & 1u) != 0, false)) {
        return kFalse;
    }
    *msg = taken;
    return kTrue;
}
extern "C" BOOL WINAPI PeekMessageW(Msg* msg, HWND hwnd, std::uint32_t min, std::uint32_t max,
                                    DWORD removeFlag) {
    return PeekMessageA(msg, hwnd, min, max, removeFlag);
}

extern "C" BOOL WINAPI TranslateMessage(const Msg* msg) {
    if (msg == nullptr || (msg->message != 0x0100u && msg->message != 0x0104u)) {
        return kFalse;
    }
    const std::uint16_t vk = static_cast<std::uint16_t>(msg->wParam & 0xFFFFu);
    bool shift = false;
    bool capsLock = false;
    bool numLock = false;
    bool ctrl = false;
    bool alt = false;
    {
        std::lock_guard lock(g_inputMu);
        shift = ((g_inputState.vk[0x10] | g_inputState.vk[0xA0] | g_inputState.vk[0xA1]) & 0x80) != 0;
        ctrl = ((g_inputState.vk[0x11] | g_inputState.vk[0xA2] | g_inputState.vk[0xA3]) & 0x80) != 0;
        alt = ((g_inputState.vk[0x12] | g_inputState.vk[0xA4] | g_inputState.vk[0xA5]) & 0x80) != 0;
        capsLock = g_inputState.capsLock;
        numLock = g_inputState.numLock;
    }
    const int ch = keymap::characterFromVk(vk, shift, capsLock, numLock, ctrl, alt);
    if (ch == 0) {
        return kFalse;
    }
    PostMessageA(msg->hwnd, msg->message == 0x0104u ? 0x0106u : 0x0102u,
                 static_cast<std::uintptr_t>(static_cast<std::uint16_t>(ch)),
                 static_cast<std::int32_t>(msg->lParam));
    return kTrue;
}

extern "C" LRESULT WINAPI DispatchMessageA(const Msg* msg) {
    if (msg == nullptr) {
        return 0;
    }
    return callProc(asWindow(msg->hwnd), msg->message, msg->wParam, msg->lParam);
}
extern "C" LRESULT WINAPI DispatchMessageW(const Msg* msg) { return DispatchMessageA(msg); }

extern "C" LRESULT WINAPI SendMessageA(HWND handle, std::uint32_t message, std::uintptr_t w,
                                       std::int32_t l) {
    if (reinterpret_cast<std::uintptr_t>(handle) == kSmsLauncherWindow) {
        return dispatchSmsLauncherMessage(message, static_cast<std::uint32_t>(w),
                                          static_cast<std::uint32_t>(l));
    }
    return callProc(asWindow(handle), message, w, l);
}
extern "C" LRESULT WINAPI SendMessageW(HWND handle, std::uint32_t message, std::uintptr_t w,
                                       std::int32_t l) {
    return SendMessageA(handle, message, w, l);
}

extern "C" int WINAPI MessageBoxA(HWND, const char* text, const char* caption, DWORD) {
    std::fprintf(stderr, "linvx: MessageBoxA: %s: %s\n", caption == nullptr ? "" : caption,
                 text == nullptr ? "" : text);
    return 1; // IDOK
}
extern "C" int WINAPI MessageBoxW(HWND, const std::uint16_t* text, const std::uint16_t* caption,
                                  DWORD) {
    std::fprintf(stderr, "linvx: MessageBoxW: %s: %s\n", toUtf8(caption).c_str(),
                 toUtf8(text).c_str());
    return 1;
}

// --- dialogs / timers --------------------------------------------------------------

extern "C" BOOL WINAPI EndDialog(HWND handle, std::intptr_t result) {
    Window* window = asWindow(handle);
    if (window == nullptr) {
        return kFalse;
    }
    std::lock_guard lock(g_mu);
    auto it = g_dialogStates.find(window);
    if (it == g_dialogStates.end()) {
        return kFalse;
    }
    it->second.result = static_cast<int>(result);
    it->second.ended = true;
    return kTrue;
}

std::intptr_t runDialog(void* proc, HWND parent, std::intptr_t param) {
    if (proc == nullptr) {
        return 0;
    }
    auto* window = new Window();
    window->proc = reinterpret_cast<WndProc>(proc);
    window->title = "";
    window->parent = parent;
    window->width = 400;
    window->height = 300;
    window->visible = true;
    {
        std::lock_guard lock(g_mu);
        g_windows.push_back(window);
        g_dialogStates[window] = DialogState{};
    }
    const HWND hwnd = handleFor(window);
    const auto sendToProc = [&](std::uint32_t msg, std::uint32_t w, std::int32_t l) {
        (void)callTitleProc4(proc, static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(hwnd)),
                             msg, w, static_cast<std::uint32_t>(l));
    };
    sendToProc(0x0110, 0, static_cast<std::int32_t>(param)); // WM_INITDIALOG
    const auto dialogEnded = [&] {
        std::lock_guard lock(g_mu);
        return g_dialogStates[window].ended;
    };
    if (!dialogEnded()) {
        // No real modal message pump: deliver the timer tick the splash
        // dialogs expect, then a cancel command if still open.
        sendToProc(0x0113, 0, 0); // WM_TIMER
        if (!dialogEnded()) {
            sendToProc(0x0111, 2, 0); // WM_COMMAND / IDCANCEL
        }
    }
    int result = 0;
    {
        std::lock_guard lock(g_mu);
        result = g_dialogStates[window].result;
    }
    {
        std::lock_guard lock(g_mu);
        g_dialogStates.erase(window);
        g_windows.erase(std::remove(g_windows.begin(), g_windows.end(), window), g_windows.end());
        g_sdlWindows.erase(window->sdlWindow);
        if (g_active == window) g_active = nullptr;
        if (g_focus == window) g_focus = nullptr;
        if (g_capture == window) g_capture = nullptr;
        if (g_foreground == window) g_foreground = nullptr;
    }
    delete window;
    return result;
}

extern "C" std::intptr_t WINAPI DialogBoxParamA(void* instance, const void* templ, HWND parent,
                                                void* proc, std::intptr_t param) {
    (void)instance;
    (void)templ;
    return runDialog(proc, parent, param);
}
extern "C" std::intptr_t WINAPI DialogBoxParamW(void* instance, const void* templ, HWND parent,
                                                void* proc, std::intptr_t param) {
    return DialogBoxParamA(instance, templ, parent, proc, param);
}

extern "C" std::uintptr_t WINAPI SetTimer(HWND, std::uintptr_t id, UINT, void*) {
    return id != 0 ? id : 1;
}
extern "C" BOOL WINAPI KillTimer(HWND, std::uintptr_t) { return kTrue; }

extern "C" BOOL WINAPI SetLayeredWindowAttributes(HWND, DWORD, std::uint8_t, DWORD) {
    return kTrue;
}

// --- display / metrics / input ---------------------------------------------------------

extern "C" int WINAPI GetSystemMetrics(int index) {
    const HostDisplayMode desktop = hostDesktopDisplayModeImpl();
    switch (index) {
    case 0: return desktop.width;  // SM_CXSCREEN
    case 1: return desktop.height; // SM_CYSCREEN
    case 2: return 16;    // SM_CXVSCROLL
    case 3: return 16;    // SM_CYHSCROLL
    case 4: return 23;    // SM_CYCAPTION
    case 5: return 8;     // SM_CXBORDER
    case 6: return 8;     // SM_CYBORDER
    case 7: return 8;     // SM_CXDLGFRAME
    case 8: return 8;     // SM_CYDLGFRAME
    case 11: return 1;    // SM_MOUSEPRESENT
    case 16: return 16;   // SM_CXICONSPACING
    case 34: return desktop.width;
    case 78: return 0x900; // SM_REMOTESESSION (false)
    case 79: return 1;    // SM_CMONITORS
    case 80: return 1;
    default: return 0;
    }
}

extern "C" BOOL WINAPI EnumDisplayDevicesA(const char*, DWORD devNum, void* device, DWORD) {
    if (devNum != 0 || device == nullptr) {
        return kFalse;
    }
    auto* out = static_cast<unsigned char*>(device);
    const DWORD cb = *reinterpret_cast<DWORD*>(out);
    if (cb >= 840) {
        std::memset(out, 0, 840);
        *reinterpret_cast<DWORD*>(out) = cb;
        std::strncpy(reinterpret_cast<char*>(out + 4), "\\\\.\\DISPLAY1", 31);
        std::strncpy(reinterpret_cast<char*>(out + 36), "Generic PnP Monitor", 127);
        *reinterpret_cast<DWORD*>(out + 164) = 0x00000005; // ATTACHED | PRIMARY
    } else {
        *reinterpret_cast<DWORD*>(out) = 840;
    }
    return kTrue;
}

extern "C" BOOL WINAPI SystemParametersInfoA(DWORD action, DWORD param, void* data, DWORD) {
    if ((action == 47 || action == 48) && data != nullptr) { // SPI_GETWORKAREA (48)
        const HostDisplayMode desktop = hostDesktopDisplayModeImpl();
        *static_cast<Rect*>(data) = {0, 0, desktop.width, desktop.height};
    }
    (void)param;
    return kTrue;
}

extern "C" void* WINAPI LoadIconA(void*, const char* name) {
    const auto id = reinterpret_cast<std::uintptr_t>(name);
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x10000 + (id & 0xff) + 1));
}
extern "C" void* WINAPI LoadIconW(void*, const std::uint16_t* name) {
    const auto id = reinterpret_cast<std::uintptr_t>(name);
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x10000 + (id & 0xff) + 1));
}
extern "C" void* WINAPI LoadCursorA(void*, const char* name) {
    const auto id = reinterpret_cast<std::uintptr_t>(name);
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x20000 + (id & 0xff) + 1));
}
extern "C" void* WINAPI LoadCursorW(void*, const std::uint16_t* name) {
    const auto id = reinterpret_cast<std::uintptr_t>(name);
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x20000 + (id & 0xff) + 1));
}

// --- window station / desktop (fake single "WinSta0" objects) ------------------------

struct FakeWinSta {
    std::uint32_t magic = 0x53544131; // "STA1"
};

extern "C" void* WINAPI GetProcessWindowStation() {
    static FakeWinSta station;
    return &station;
}

extern "C" void* WINAPI GetThreadDesktop(DWORD) {
    static FakeWinSta desktop;
    return &desktop;
}

extern "C" BOOL WINAPI SetProcessWindowStation(HANDLE) { return kTrue; }
extern "C" BOOL WINAPI CloseWindowStation(HANDLE) { return kTrue; }

extern "C" BOOL WINAPI GetUserObjectInformationA(HANDLE, int index, void* info, DWORD length,
                                                 DWORD* needed) {
    if (index != 2) { // UOI_NAME
        setError(87);
        return kFalse;
    }
    const std::string name = "WinSta0";
    if (needed != nullptr) {
        *needed = static_cast<DWORD>(name.size()) + 1;
    }
    if (info != nullptr && length > 0) {
        std::memcpy(info, name.data(), std::min<std::size_t>(name.size(), length - 1));
        static_cast<char*>(info)[std::min<std::size_t>(name.size(), length - 1)] = '\0';
    }
    return kTrue;
}

extern "C" BOOL WINAPI GetUserObjectInformationW(HANDLE, int index, void* info, DWORD length,
                                                 DWORD* needed) {
    if (index != 2) {
        setError(87);
        return kFalse;
    }
    const std::u16string name = toWide("WinSta0");
    const DWORD bytesNeeded = static_cast<DWORD>((name.size() + 1) * sizeof(char16_t));
    if (needed != nullptr) {
        *needed = bytesNeeded;
    }
    if (info != nullptr && length > 0) {
        const std::size_t chars = std::min<std::size_t>(name.size(), length / sizeof(char16_t) - 1);
        std::memcpy(info, name.data(), chars * sizeof(char16_t));
        static_cast<std::uint16_t*>(info)[chars] = 0;
    }
    return kTrue;
}

extern "C" BOOL WINAPI GetKeyboardState(unsigned char* state) {
    if (state == nullptr) {
        setError(87);
        return kFalse;
    }
    pumpSdlInput();
    std::lock_guard lock(g_inputMu);
    std::memcpy(state, g_inputState.vk, 256);
    return kTrue;
}
extern "C" short WINAPI GetKeyState(int vk) {
    if (vk < 0 || vk >= 256) return 0;
    pumpSdlInput();
    std::lock_guard lock(g_inputMu);
    short result = (g_inputState.vk[vk] & 0x80) ? static_cast<short>(0x8000) : 0;
    if ((g_inputState.vk[vk] & 0x01) != 0) result = static_cast<short>(result | 0x0001);
    return result;
}
extern "C" short WINAPI GetAsyncKeyState(int vk) {
    if (vk < 0 || vk >= 256) return 0;
    pumpSdlInput();
    std::lock_guard lock(g_inputMu);
    return (g_inputState.vk[vk] & 0x80) ? static_cast<short>(0x8000) : 0;
}
extern "C" BOOL WINAPI GetCursorPos(Rect* point) {
    if (point == nullptr) {
        setError(87);
        return kFalse;
    }
    pumpSdlInput();
    int x = 0, y = 0;
#ifdef LINVX_HAVE_SDL2
    if (g_sdlReady.load()) {
        ::SDL_GetGlobalMouseState(&x, &y);
    }
#endif
    point->left = x;
    point->top = y;
    return kTrue;
}
extern "C" BOOL WINAPI SetCursorPos(int x, int y) {
#ifdef LINVX_HAVE_SDL2
    if (g_sdlReady.load()) {
        ::SDL_WarpMouseGlobal(x, y);
    }
#else
    (void)x; (void)y;
#endif
    return kTrue;
}
extern "C" void* WINAPI GetKeyboardLayout(DWORD) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x04090409));
}
extern "C" BOOL WINAPI GetKeyboardLayoutNameA(char* name) {
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    std::strcpy(name, "00000409");
    return kTrue;
}
extern "C" BOOL WINAPI GetKeyboardLayoutNameW(std::uint16_t* name) {
    if (name == nullptr) {
        setError(kErrorInvalidParameter);
        return kFalse;
    }
    static const char kLayout[] = "00000409";
    for (std::size_t i = 0; i <= sizeof(kLayout) - 1; ++i) {
        name[i] = static_cast<std::uint16_t>(kLayout[i]);
    }
    return kTrue;
}
extern "C" void* WINAPI LoadKeyboardLayoutA(const char* id, UINT) {
    (void)id;
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x04090409));
}
extern "C" void* WINAPI LoadKeyboardLayoutW(const std::uint16_t* id, UINT) {
    (void)id;
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x04090409));
}
extern "C" void* WINAPI ActivateKeyboardLayout(void* layout, UINT) {
    return layout != nullptr ? layout
                             : reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x04090409));
}
extern "C" BOOL WINAPI UnloadKeyboardLayout(void*) { return kTrue; }
extern "C" int WINAPI GetKeyboardType(int type) {
    switch (type) {
    case 0: return 4;
    case 1: return 0;
    case 2: return 12;
    default: return 0;
    }
}
extern "C" DWORD WINAPI MapVirtualKeyExA(DWORD vk, DWORD mapType, void*) {
    switch (mapType) {
    case 0: { // VK -> scan code
        bool extended = false;
        const std::uint8_t scan = keymap::scanFromVk(static_cast<std::uint16_t>(vk), &extended);
        if (scan == 0) return 0;
        return static_cast<DWORD>(scan) | (extended ? 0xE000u : 0u);
    }
    case 1: { // scan code -> VK
        const bool extended = (vk & 0xE000u) == 0xE000u;
        return keymap::vkFromScan(static_cast<std::uint8_t>(vk & 0xFFu), extended);
    }
    case 2: // VK -> unshifted character
        return static_cast<DWORD>(keymap::characterFromVk(
            static_cast<std::uint16_t>(vk), false, false, true, false, false));
    case 3: // VK -> shifted character
        return static_cast<DWORD>(keymap::characterFromVk(
            static_cast<std::uint16_t>(vk), true, false, true, false, false));
    case 4: { // VK -> current layout character
        bool shift = false;
        bool capsLock = false;
        bool numLock = false;
        bool ctrl = false;
        bool alt = false;
        {
            std::lock_guard lock(g_inputMu);
            shift = ((g_inputState.vk[0x10] | g_inputState.vk[0xA0] | g_inputState.vk[0xA1]) & 0x80) != 0;
            ctrl = ((g_inputState.vk[0x11] | g_inputState.vk[0xA2] | g_inputState.vk[0xA3]) & 0x80) != 0;
            alt = ((g_inputState.vk[0x12] | g_inputState.vk[0xA4] | g_inputState.vk[0xA5]) & 0x80) != 0;
            capsLock = g_inputState.capsLock;
            numLock = g_inputState.numLock;
        }
        return static_cast<DWORD>(keymap::characterFromVk(
            static_cast<std::uint16_t>(vk), shift, capsLock, numLock, ctrl, alt));
    }
    default:
        return 0;
    }
}
extern "C" DWORD WINAPI MapVirtualKeyA(DWORD vk, DWORD mapType) {
    return MapVirtualKeyExA(vk, mapType, nullptr);
}
extern "C" DWORD WINAPI MapVirtualKeyW(DWORD vk, DWORD mapType) {
    return MapVirtualKeyExA(vk, mapType, nullptr);
}
extern "C" DWORD WINAPI MapVirtualKeyExW(DWORD vk, DWORD mapType, void* layout) {
    return MapVirtualKeyExA(vk, mapType, layout);
}

static int translateKeyToUnicode(DWORD vk, DWORD scanCode, const unsigned char* keyState) {
    bool shift = false;
    bool capsLock = false;
    bool numLock = false;
    bool ctrl = false;
    bool alt = false;
    if (keyState != nullptr) {
        shift = ((keyState[0x10] | keyState[0xA0] | keyState[0xA1]) & 0x80u) != 0;
        ctrl = ((keyState[0x11] | keyState[0xA2] | keyState[0xA3]) & 0x80u) != 0;
        alt = ((keyState[0x12] | keyState[0xA4] | keyState[0xA5]) & 0x80u) != 0;
        capsLock = (keyState[0x14] & 0x01u) != 0;
        numLock = (keyState[0x90] & 0x01u) != 0;
    } else {
        std::lock_guard lock(g_inputMu);
        shift = ((g_inputState.vk[0x10] | g_inputState.vk[0xA0] | g_inputState.vk[0xA1]) & 0x80) != 0;
        ctrl = ((g_inputState.vk[0x11] | g_inputState.vk[0xA2] | g_inputState.vk[0xA3]) & 0x80) != 0;
        alt = ((g_inputState.vk[0x12] | g_inputState.vk[0xA4] | g_inputState.vk[0xA5]) & 0x80) != 0;
        capsLock = g_inputState.capsLock;
        numLock = g_inputState.numLock;
    }
    std::uint16_t resolvedVk = static_cast<std::uint16_t>(vk);
    if (resolvedVk == 0 && scanCode != 0) {
        resolvedVk = keymap::vkFromScan(static_cast<std::uint8_t>(scanCode & 0xFFu), false);
    }
    return keymap::characterFromVk(resolvedVk, shift, capsLock, numLock, ctrl, alt);
}

extern "C" int WINAPI ToAsciiEx(DWORD vk, DWORD scanCode, const unsigned char* keyState,
                                char* buffer, DWORD, void*) {
    const int ch = translateKeyToUnicode(vk, scanCode, keyState);
    if (ch == 0 || ch > 0xFF) {
        if (buffer != nullptr) buffer[0] = '\0';
        return 0;
    }
    if (buffer != nullptr) {
        buffer[0] = static_cast<char>(ch);
        buffer[1] = '\0';
    }
    return 1;
}
extern "C" int WINAPI ToUnicodeEx(DWORD vk, DWORD scanCode, const unsigned char* keyState,
                                  std::uint16_t* buffer, int length, DWORD, void*) {
    const int ch = translateKeyToUnicode(vk, scanCode, keyState);
    if (ch == 0) {
        if (buffer != nullptr && length > 0) buffer[0] = 0;
        return 0;
    }
    if (buffer != nullptr && length > 0) buffer[0] = static_cast<std::uint16_t>(ch);
    return 1;
}
extern "C" int WINAPI GetKeyNameTextA(std::int32_t lparam, char* buffer, int size) {
    const std::uint8_t scan = static_cast<std::uint8_t>((lparam >> 16) & 0xFF);
    const bool extended = (lparam & (1 << 24)) != 0;
    const char* name = keymap::nameFromScan(scan, extended);
    if (name == nullptr) name = "";
    const int length = static_cast<int>(std::strlen(name));
    if (buffer != nullptr && size > 0) {
        std::strncpy(buffer, name, static_cast<std::size_t>(size - 1));
        buffer[size - 1] = '\0';
    }
    return length;
}
extern "C" int WINAPI GetKeyNameTextW(std::int32_t lparam, std::uint16_t* buffer, int size) {
    char narrow[64]{};
    const int length = GetKeyNameTextA(lparam, narrow, static_cast<int>(sizeof(narrow)));
    if (buffer != nullptr && size > 0) {
        const int count = std::min<int>(length, size - 1);
        for (int i = 0; i < count; ++i) {
            buffer[i] = static_cast<std::uint16_t>(static_cast<unsigned char>(narrow[i]));
        }
        buffer[count] = 0;
    }
    return length;
}
extern "C" DWORD WINAPI GetMessageExtraInfo() { return 0; }
extern "C" UINT WINAPI SendInput(UINT, const void*, int) { return 0; }

extern "C" int WINAPI ShowCursor(BOOL show) {
    static std::atomic<int> count{0};
    return show ? ++count : --count;
}

extern "C" char* WINAPI CharLowerBuffA(char* text, DWORD length) {
    if (text == nullptr) {
        return nullptr;
    }
    const std::size_t n = length == 0 ? std::strlen(text) : length;
    for (std::size_t i = 0; i < n; ++i) {
        text[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
    }
    return text;
}

// --- hooks --------------------------------------------------------------------------------

extern "C" void* WINAPI SetWindowsHookExA(int type, void* proc, void*, DWORD) {
    auto* hook = new HookObject{type, proc};
    std::lock_guard lock(g_mu);
    g_hooks.insert(hook);
    return hook;
}
extern "C" BOOL WINAPI UnhookWindowsHookEx(void* hook) {
    std::lock_guard lock(g_mu);
    if (g_hooks.erase(hook) == 0) {
        setError(87);
        return kFalse;
    }
    delete static_cast<HookObject*>(hook);
    return kTrue;
}
extern "C" LRESULT WINAPI CallNextHookEx(void*, int, std::uintptr_t, std::int32_t) { return 0; }

// --- GDI / DCs -----------------------------------------------------------------------------

extern "C" HDC WINAPI GetDC(HWND handle) { return makeDc(asWindow(handle)); }
extern "C" int WINAPI ReleaseDC(HWND, HDC dc) { return releaseDcObject(dc) ? 1 : 0; }

extern "C" HDC WINAPI BeginPaint(HWND handle, void* paintStruct) {
    HDC dc = makeDc(asWindow(handle));
    if (paintStruct != nullptr) {
        std::memset(paintStruct, 0, 64);
        *static_cast<HDC*>(paintStruct) = dc;
    }
    return dc;
}
extern "C" BOOL WINAPI EndPaint(HWND, const void* paintStruct) {
    if (paintStruct == nullptr) {
        return kFalse;
    }
    return releaseDcObject(*static_cast<HDC const*>(paintStruct)) ? kTrue : kFalse;
}

extern "C" int WINAPI GetDeviceCaps(HDC dc, int index) {
    const bool haveDc = dc != nullptr;
    (void)haveDc;
    switch (index) {
    case 8: return 1920;  // HORZRES
    case 10: return 1080; // VERTRES
    case 12: return 32;   // BITSPIXEL
    case 14: return 96;   // LOGPIXELSX
    case 16: return 96;   // LOGPIXELSY
    case 117: return 96;  // DESKTOPHORZRES
    case 118: return 1080;
    default: return 0;
    }
}

extern "C" int WINAPI ExtEscape(HDC, int, int, const void*, int, void*) { return 0; }

extern "C" HDC WINAPI CreateDCA(const char*, const char*, const char*, const void*) {
    return makeDc(nullptr);
}
extern "C" BOOL WINAPI DeleteDC(HDC dc) { return releaseDcObject(dc) ? kTrue : kFalse; }
extern "C" void* WINAPI GetStockObject(int index) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x30000 + index + 1));
}

// --- process modules (PSAPI functions imported via USER32 by GTA IV) ----------------------

extern "C" BOOL WINAPI EnumProcessModules(HANDLE, void** modules, DWORD cb, DWORD* needed) {
    const std::vector<void*> bases = loadedModuleBases();
    if (needed != nullptr) {
        *needed = static_cast<DWORD>(bases.size() * sizeof(void*));
    }
    if (modules == nullptr) {
        return kTrue;
    }
    const std::size_t count = std::min<std::size_t>(bases.size(), cb / sizeof(void*));
    for (std::size_t i = 0; i < count; ++i) {
        modules[i] = bases[i];
    }
    return kTrue;
}

extern "C" DWORD WINAPI GetModuleFileNameExA(HANDLE, void* module, char* buffer, DWORD size) {
    if (buffer == nullptr || size == 0) {
        return 0;
    }
    const std::string path = modulePathForHandle(module);
    if (path.empty()) {
        return 0;
    }
    return copyToBuffer(buffer, size, path);
}

// --- resolver tables ------------------------------------------------------------------------

} // namespace

void ensureSdlVideo() { (void)initSdl(); }

void pumpSdlInput() { pollSdlEvents(); }

std::size_t hostControllerCount() {
    std::lock_guard lock(g_inputMu);
    return g_controllers.size();
}

bool hostControllerRead(std::size_t index, HostControllerInfo* info, HostControllerState* state) {
    std::lock_guard lock(g_inputMu);
    if (index >= g_controllers.size()) {
        return false;
    }
    const SdlControllerEntry& entry = g_controllers[index];
    if (info != nullptr) {
        *info = entry.info;
    }
    if (state != nullptr) {
        *state = entry.state;
    }
    return entry.state.attached;
}

bool hostControllerReadByInstance(std::uint32_t instanceId, HostControllerInfo* info,
                                  HostControllerState* state) {
    std::lock_guard lock(g_inputMu);
    for (const SdlControllerEntry& entry : g_controllers) {
        if (entry.info.instanceId == instanceId) {
            if (info != nullptr) {
                *info = entry.info;
            }
            if (state != nullptr) {
                *state = entry.state;
            }
            return entry.state.attached;
        }
    }
    return false;
}

bool hostControllerReadBySlot(std::uint32_t slot, HostControllerInfo* info,
                              HostControllerState* state) {
    std::lock_guard lock(g_inputMu);
    for (const SdlControllerEntry& entry : g_controllers) {
        if (entry.info.xinputSlot == slot) {
            if (info != nullptr) {
                *info = entry.info;
            }
            if (state != nullptr) {
                *state = entry.state;
            }
            return entry.state.attached;
        }
    }
    return false;
}

bool hostControllerSetRumble(std::uint32_t slot, std::uint16_t low, std::uint16_t high,
                             std::uint32_t durationMs) {
#ifdef LINVX_HAVE_SDL2
    SDL_GameController* handle = nullptr;
    {
        std::lock_guard lock(g_inputMu);
        for (const SdlControllerEntry& entry : g_controllers) {
            if (entry.info.xinputSlot == slot) {
                handle = entry.handle;
                break;
            }
        }
    }
    if (handle != nullptr) {
        return ::SDL_GameControllerRumble(handle, low, high, durationMs) == 0;
    }
#else
    (void)slot;
    (void)low;
    (void)high;
    (void)durationMs;
#endif
    return false;
}

namespace {
HostDisplayMode hostDesktopDisplayModeImpl() {
    HostDisplayMode result{1920, 1080, 60};
#ifdef LINVX_HAVE_SDL2
    if (initSdl()) {
        SDL_DisplayMode mode{};
        if (::SDL_GetCurrentDisplayMode(0, &mode) == 0 && mode.w > 0 && mode.h > 0) {
            result.width = mode.w;
            result.height = mode.h;
            result.refresh = mode.refresh_rate > 0 ? mode.refresh_rate : 60;
            return result;
        }
        if (::SDL_GetDesktopDisplayMode(0, &mode) == 0 && mode.w > 0 && mode.h > 0) {
            result.width = mode.w;
            result.height = mode.h;
            result.refresh = mode.refresh_rate > 0 ? mode.refresh_rate : 60;
        }
    }
#endif
    return result;
}
} // namespace

HostDisplayMode hostDesktopDisplayMode() { return hostDesktopDisplayModeImpl(); }

std::vector<HostDisplayMode> hostDisplayModes() {
    std::vector<HostDisplayMode> modes;
#ifdef LINVX_HAVE_SDL2
    if (initSdl()) {
        const int count = ::SDL_GetNumDisplayModes(0);
        for (int i = 0; i < count; ++i) {
            SDL_DisplayMode sdlMode{};
            if (::SDL_GetDisplayMode(0, i, &sdlMode) != 0 || sdlMode.w <= 0 || sdlMode.h <= 0) {
                continue;
            }
            const HostDisplayMode mode{sdlMode.w, sdlMode.h,
                                       sdlMode.refresh_rate > 0 ? sdlMode.refresh_rate : 60};
            bool duplicate = false;
            for (const auto& existing : modes) {
                if (existing.width == mode.width && existing.height == mode.height &&
                    existing.refresh == mode.refresh) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                modes.push_back(mode);
            }
        }
    }
#endif
    if (modes.empty()) {
        modes.push_back(hostDesktopDisplayModeImpl());
    }
    std::sort(modes.begin(), modes.end(), [](const HostDisplayMode& a, const HostDisplayMode& b) {
        if (a.width != b.width) return a.width > b.width;
        if (a.height != b.height) return a.height > b.height;
        return a.refresh > b.refresh;
    });
    return modes;
}

void readSdlKeyboardDik(std::uint8_t* dik256) {
    if (dik256 == nullptr) return;
    std::lock_guard lock(g_inputMu);
    std::memcpy(dik256, g_inputState.dik, 256);
}

void readSdlKeyboardVk(std::uint8_t* vk256) {
    if (vk256 == nullptr) return;
    std::lock_guard lock(g_inputMu);
    std::memcpy(vk256, g_inputState.vk, 256);
}

void consumeSdlMouseState(std::int32_t* dx, std::int32_t* dy, std::int32_t* dz,
                          std::uint8_t* buttons8) {
    std::lock_guard lock(g_inputMu);
    if (dx != nullptr) *dx = g_inputState.mouseDx;
    if (dy != nullptr) *dy = g_inputState.mouseDy;
    if (dz != nullptr) *dz = g_inputState.mouseDz;
    if (buttons8 != nullptr) {
        std::memcpy(buttons8, g_inputState.mouseButtons, 8);
    }
    g_inputState.mouseDx = 0;
    g_inputState.mouseDy = 0;
    g_inputState.mouseDz = 0;
}

void setSdlRelativeMouseMode(bool enabled) {
    g_relativeMouse.store(enabled);
#ifdef LINVX_HAVE_SDL2
    if (g_sdlReady.load()) {
        ::SDL_SetRelativeMouseMode(enabled ? SDL_TRUE : SDL_FALSE);
    }
#endif
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

extern "C" int wsprintfA(char* buffer, const char* format, ...);
extern "C" int wsprintfW(std::uint16_t* buffer, const std::uint16_t* format, ...);

void* resolveUser32(const ImportFunction& fn) {
    if (!fn.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"AdjustWindowRect", fnPtr(&AdjustWindowRect)},
        {"BeginPaint", fnPtr(&BeginPaint)},
        {"CallNextHookEx", fnPtr(&CallNextHookEx)},
        {"CharLowerBuffA", fnPtr(&CharLowerBuffA)},
        {"CloseWindowStation", fnPtr(&CloseWindowStation)},
        {"CreateWindowExA", fnPtr(&CreateWindowExA)},
        {"CreateWindowExW", fnPtr(&CreateWindowExW)},
        {"DefWindowProcA", fnPtr(&DefWindowProcA)},
        {"DefWindowProcW", fnPtr(&DefWindowProcW)},
        {"DestroyWindow", fnPtr(&DestroyWindow)},
        {"DispatchMessageA", fnPtr(&DispatchMessageA)},
        {"DispatchMessageW", fnPtr(&DispatchMessageW)},
        {"EnableWindow", fnPtr(&EnableWindow)},
        {"EndPaint", fnPtr(&EndPaint)},
        {"EnumDisplayDevicesA", fnPtr(&EnumDisplayDevicesA)},
        {"EnumProcessModules", fnPtr(&EnumProcessModules)},
        {"GetActiveWindow", fnPtr(&GetActiveWindow)},
        {"GetCapture", fnPtr(&GetCapture)},
        {"GetClassLongA", fnPtr(&GetClassLongA)},
        {"GetClassLongW", fnPtr(&GetClassLongW)},
        {"GetClientRect", fnPtr(&GetClientRect)},
        {"GetDC", fnPtr(&GetDC)},
        {"GetDesktopWindow", fnPtr(&GetDesktopWindow)},
        {"GetFocus", fnPtr(&GetFocus)},
        {"GetForegroundWindow", fnPtr(&GetForegroundWindow)},
        {"GetKeyboardLayout", fnPtr(&GetKeyboardLayout)},
        {"GetKeyboardLayoutNameA", fnPtr(&GetKeyboardLayoutNameA)},
        {"GetKeyboardLayoutNameW", fnPtr(&GetKeyboardLayoutNameW)},
        {"LoadKeyboardLayoutA", fnPtr(&LoadKeyboardLayoutA)},
        {"LoadKeyboardLayoutW", fnPtr(&LoadKeyboardLayoutW)},
        {"ActivateKeyboardLayout", fnPtr(&ActivateKeyboardLayout)},
        {"UnloadKeyboardLayout", fnPtr(&UnloadKeyboardLayout)},
        {"GetKeyboardState", fnPtr(&GetKeyboardState)},
        {"GetKeyState", fnPtr(&GetKeyState)},
        {"GetAsyncKeyState", fnPtr(&GetAsyncKeyState)},
        {"GetCursorPos", fnPtr(&GetCursorPos)},
        {"SetCursorPos", fnPtr(&SetCursorPos)},
        {"GetKeyboardType", fnPtr(&GetKeyboardType)},
        {"GetMessageA", fnPtr(&GetMessageA)},
        {"GetMonitorInfoA", fnPtr(&GetMonitorInfoA)},
        {"GetMonitorInfoW", fnPtr(&GetMonitorInfoW)},
        {"GetSystemMetrics", fnPtr(&GetSystemMetrics)},
        {"GetMessageW", fnPtr(&GetMessageW)},
        {"GetMessageExtraInfo", fnPtr(&GetMessageExtraInfo)},
        {"GetModuleFileNameExA", fnPtr(&GetModuleFileNameExA)},
        {"GetParent", fnPtr(&GetParent)},
        {"GetTopWindow", fnPtr(&GetTopWindow)},
        {"GetWindow", fnPtr(&GetWindow)},
        {"GetWindowInfo", fnPtr(&GetWindowInfo)},
        {"GetWindowLongA", fnPtr(&GetWindowLongA)},
        {"GetWindowLongW", fnPtr(&GetWindowLongW)},
        {"GetWindowPlacement", fnPtr(&GetWindowPlacement)},
        {"GetWindowRect", fnPtr(&GetWindowRect)},
        {"GetWindowTextA", fnPtr(&GetWindowTextA)},
        {"GetWindowTextW", fnPtr(&GetWindowTextW)},
        {"GetWindowTextLengthA", fnPtr(&GetWindowTextLengthA)},
        {"GetWindowTextLengthW", fnPtr(&GetWindowTextLengthW)},
        {"IsIconic", fnPtr(&IsIconic)},
        {"IsWindow", fnPtr(&IsWindow)},
        {"IsWindowEnabled", fnPtr(&IsWindowEnabled)},
        {"IsWindowUnicode", fnPtr(&IsWindowUnicode)},
        {"IsWindowVisible", fnPtr(&IsWindowVisible)},
        {"LoadCursorA", fnPtr(&LoadCursorA)},
        {"LoadCursorW", fnPtr(&LoadCursorW)},
        {"LoadIconA", fnPtr(&LoadIconA)},
        {"LoadIconW", fnPtr(&LoadIconW)},
        {"MapVirtualKeyA", fnPtr(&MapVirtualKeyA)},
        {"MapVirtualKeyW", fnPtr(&MapVirtualKeyW)},
        {"MapVirtualKeyExA", fnPtr(&MapVirtualKeyExA)},
        {"MapVirtualKeyExW", fnPtr(&MapVirtualKeyExW)},
        {"GetKeyNameTextA", fnPtr(&GetKeyNameTextA)},
        {"GetKeyNameTextW", fnPtr(&GetKeyNameTextW)},
        {"MessageBoxA", fnPtr(&MessageBoxA)},
        {"MessageBoxW", fnPtr(&MessageBoxW)},
        {"MonitorFromWindow", fnPtr(&MonitorFromWindow)},
        {"MoveWindow", fnPtr(&MoveWindow)},
        {"PeekMessageA", fnPtr(&PeekMessageA)},
        {"PeekMessageW", fnPtr(&PeekMessageW)},
        {"PostMessageA", fnPtr(&PostMessageA)},
        {"PostMessageW", fnPtr(&PostMessageW)},
        {"PostQuitMessage", fnPtr(&PostQuitMessage)},
        {"RegisterClassA", fnPtr(&RegisterClassA)},
        {"RegisterClassW", fnPtr(&RegisterClassW)},
        {"RegisterClassExA", fnPtr(&RegisterClassExA)},
        {"RegisterClassExW", fnPtr(&RegisterClassExW)},
        {"DialogBoxParamA", fnPtr(&DialogBoxParamA)},
        {"DialogBoxParamW", fnPtr(&DialogBoxParamW)},
        {"EndDialog", fnPtr(&EndDialog)},
        {"SetTimer", fnPtr(&SetTimer)},
        {"KillTimer", fnPtr(&KillTimer)},
        {"SetLayeredWindowAttributes", fnPtr(&SetLayeredWindowAttributes)},
        {"ReleaseCapture", fnPtr(&ReleaseCapture)},
        {"ReleaseDC", fnPtr(&ReleaseDC)},
        {"SendInput", fnPtr(&SendInput)},
        {"SendMessageA", fnPtr(&SendMessageA)},
        {"SendMessageW", fnPtr(&SendMessageW)},
        {"SetActiveWindow", fnPtr(&SetActiveWindow)},
        {"SetCapture", fnPtr(&SetCapture)},
        {"SetFocus", fnPtr(&SetFocus)},
        {"SetForegroundWindow", fnPtr(&SetForegroundWindow)},
        {"SetProcessWindowStation", fnPtr(&SetProcessWindowStation)},
        {"SetRect", fnPtr(&SetRect)},
        {"SetWindowLongA", fnPtr(&SetWindowLongA)},
        {"SetWindowLongW", fnPtr(&SetWindowLongW)},
        {"SetWindowPlacement", fnPtr(&SetWindowPlacement)},
        {"SetWindowPos", fnPtr(&SetWindowPos)},
        {"SetWindowTextA", fnPtr(&SetWindowTextA)},
        {"SetWindowTextW", fnPtr(&SetWindowTextW)},
        {"SetWindowsHookExA", fnPtr(&SetWindowsHookExA)},
        {"ShowCursor", fnPtr(&ShowCursor)},
        {"ShowWindow", fnPtr(&ShowWindow)},
        {"SystemParametersInfoA", fnPtr(&SystemParametersInfoA)},
        {"ToAsciiEx", fnPtr(&ToAsciiEx)},
        {"ToUnicodeEx", fnPtr(&ToUnicodeEx)},
        {"GetProcessWindowStation", fnPtr(&GetProcessWindowStation)},
        {"GetThreadDesktop", fnPtr(&GetThreadDesktop)},
        {"GetTitleBarInfo", fnPtr(&GetTitleBarInfo)},
        {"GetUserObjectInformationA", fnPtr(&GetUserObjectInformationA)},
        {"GetUserObjectInformationW", fnPtr(&GetUserObjectInformationW)},
        {"TranslateMessage", fnPtr(&TranslateMessage)},
        {"UnhookWindowsHookEx", fnPtr(&UnhookWindowsHookEx)},
        {"UnregisterClassA", fnPtr(&UnregisterClassA)},
        {"UnregisterClassW", fnPtr(&UnregisterClassW)},
        {"UpdateWindow", fnPtr(&UpdateWindow)},
        {"wsprintfA", fnPtr(&wsprintfA)},
        {"wsprintfW", fnPtr(&wsprintfW)},
    };
    const auto it = table.find(*fn.name);
    return it == table.end() ? nullptr : it->second;
}

void* resolveGdi32(const ImportFunction& fn) {
    if (!fn.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"CreateDCA", fnPtr(&CreateDCA)},
        {"DeleteDC", fnPtr(&DeleteDC)},
        {"ExtEscape", fnPtr(&ExtEscape)},
        {"GetDeviceCaps", fnPtr(&GetDeviceCaps)},
        {"GetStockObject", fnPtr(&GetStockObject)},
    };
    const auto it = table.find(*fn.name);
    return it == table.end() ? nullptr : it->second;
}

// --- wsprintf (bounded printf) ----------------------------------------------

namespace {

struct WriterA {
    using Char = char;
    char* buffer;
    std::size_t limit; // capacity including NUL
    std::size_t used = 0;
    void put(char c) {
        if (limit > 0 && used + 1 < limit) buffer[used] = c;
        ++used;
    }
    void finish() { if (limit > 0) buffer[std::min(used, limit - 1)] = '\0'; }
};

struct WriterW {
    using Char = char16_t;
    std::uint16_t* buffer;
    std::size_t limit;
    std::size_t used = 0;
    void put(char16_t c) {
        if (limit > 0 && used + 1 < limit) buffer[used] = c;
        ++used;
    }
    void finish() { if (limit > 0) buffer[std::min(used, limit - 1)] = 0; }
};

struct Spec {
    bool left = false, zero = false, isLong = false, wide = false, isShort = false;
    int width = 0, precision = -1;
};

std::string narrow(const std::u16string& text) {
    std::string out;
    out.reserve(text.size());
    for (char16_t c : text) out.push_back(c <= 0xff ? static_cast<char>(c) : '?');
    return out;
}

std::u16string widen(const char* text) {
    std::u16string out;
    for (; text && *text; ++text) out.push_back(static_cast<unsigned char>(*text));
    return out;
}

std::string digitsOf(std::uint32_t value, unsigned base, bool upper) {
    if (value == 0) return "0";
    const char* table = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    std::string out;
    while (value != 0) {
        out.push_back(table[value % base]);
        value /= base;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

template <typename Writer>
void emitNumber(Writer& out, const Spec& spec, const char* sign, std::string text) {
    if (spec.precision >= 0 && static_cast<int>(text.size()) < spec.precision) {
        text.insert(0, static_cast<std::size_t>(spec.precision) - text.size(), '0');
    }
    const int signLength = sign == nullptr ? 0 : static_cast<int>(std::strlen(sign));
    const int total = static_cast<int>(text.size()) + signLength;
    const int pad = spec.width > total ? spec.width - total : 0;
    if (!spec.left && !spec.zero) for (int i = 0; i < pad; ++i) out.put(' ');
    for (int i = 0; i < signLength; ++i) out.put(static_cast<typename Writer::Char>(sign[i]));
    if (!spec.left && spec.zero) for (int i = 0; i < pad; ++i) out.put('0');
    for (char c : text) out.put(static_cast<typename Writer::Char>(c));
    if (spec.left) for (int i = 0; i < pad; ++i) out.put(' ');
}

template <typename Writer, typename Text>
void emitText(Writer& out, const Spec& spec, const Text& text) {
    const int pad = spec.width > static_cast<int>(text.size())
                        ? spec.width - static_cast<int>(text.size())
                        : 0;
    if (!spec.left) for (int i = 0; i < pad; ++i) out.put(static_cast<typename Writer::Char>(' '));
    for (auto c : text) out.put(static_cast<typename Writer::Char>(c));
    if (spec.left) for (int i = 0; i < pad; ++i) out.put(static_cast<typename Writer::Char>(' '));
}

Spec parseSpec(const char*& p) {
    Spec spec;
    for (;; ++p) {
        if (*p == '-') spec.left = true;
        else if (*p == '0') spec.zero = true;
        else break;
    }
    while (*p >= '0' && *p <= '9') {
        spec.width = spec.width * 10 + (*p - '0');
        ++p;
    }
    if (*p == '.') {
        ++p;
        spec.precision = 0;
        while (*p >= '0' && *p <= '9') {
            spec.precision = spec.precision * 10 + (*p - '0');
            ++p;
        }
    }
    for (;; ++p) {
        if (*p == 'l') spec.isLong = true;
        else if (*p == 'h') spec.isShort = true;
        else if (*p == 'w') spec.wide = true;
        else break;
    }
    return spec;
}

} // namespace

extern "C" int wsprintfA(char* buffer, const char* format, ...) {
    WriterA out{buffer, 1024 * 1024}; // wsprintf has no size argument; bounded internally
    va_list args;
    va_start(args, format);
    for (const char* p = format; p != nullptr && *p != '\0'; ++p) {
        if (*p != '%') {
            out.put(*p);
            continue;
        }
        ++p;
        if (*p == '%') {
            out.put('%');
            continue;
        }
        const Spec spec = parseSpec(p);
        switch (*p) {
        case 'c':
        case 'C': {
            const int value = va_arg(args, int);
            out.put(static_cast<char>(value));
            break;
        }
        case 'd':
        case 'i': {
            const std::int32_t v = va_arg(args, int);
            if (v < 0) emitNumber(out, spec, "-", digitsOf(static_cast<std::uint32_t>(-v), 10, false));
            else emitNumber(out, spec, "", digitsOf(static_cast<std::uint32_t>(v), 10, false));
            break;
        }
        case 'u':
            emitNumber(out, spec, "", digitsOf(va_arg(args, unsigned), 10, false));
            break;
        case 'x':
            emitNumber(out, spec, "", digitsOf(va_arg(args, unsigned), 16, false));
            break;
        case 'X':
            emitNumber(out, spec, "", digitsOf(va_arg(args, unsigned), 16, true));
            break;
        case 'p': {
            const auto value = reinterpret_cast<std::uintptr_t>(va_arg(args, void*));
            emitNumber(out, spec, "0x", digitsOf(static_cast<std::uint32_t>(value), 16, false));
            break;
        }
        case 's':
        case 'S': {
            const bool wideText = (*p == 'S' || spec.wide) && !spec.isShort;
            if (wideText) {
                const char16_t* text = va_arg(args, const char16_t*);
                emitText(out, spec, narrow(text == nullptr ? std::u16string{} : std::u16string(text)));
            } else {
                const char* text = va_arg(args, const char*);
                emitText(out, spec, std::string(text == nullptr ? "" : text));
            }
            break;
        }
        default:
            out.put('%');
            out.put(*p);
            break;
        }
    }
    va_end(args);
    out.finish();
    return static_cast<int>(out.used);
}

extern "C" int wsprintfW(std::uint16_t* buffer, const std::uint16_t* format, ...) {
    WriterW out{buffer, 1024 * 1024};
    const std::u16string fmt = format == nullptr
                                   ? std::u16string{}
                                   : std::u16string(reinterpret_cast<const char16_t*>(format));
    va_list args;
    va_start(args, format);
    for (std::size_t i = 0; i < fmt.size(); ++i) {
        const char16_t c = fmt[i];
        if (c != u'%') {
            out.put(c);
            continue;
        }
        ++i;
        if (i >= fmt.size()) break;
        if (fmt[i] == u'%') {
            out.put(u'%');
            continue;
        }
        std::string narrowFmt;
        for (std::size_t j = i; j < fmt.size(); ++j) {
            narrowFmt.push_back(fmt[j] <= 0x7f ? static_cast<char>(fmt[j]) : '?');
        }
        const char* p = narrowFmt.c_str();
        const Spec spec = parseSpec(p);
        i += static_cast<std::size_t>(p - narrowFmt.c_str()); // the loop's ++i passes the conversion
        switch (*p) {
        case 'c':
        case 'C':
            out.put(static_cast<char16_t>(va_arg(args, int)));
            break;
        case 'd':
        case 'i': {
            const std::int32_t v = va_arg(args, int);
            if (v < 0) emitNumber(out, spec, "-", digitsOf(static_cast<std::uint32_t>(-v), 10, false));
            else emitNumber(out, spec, "", digitsOf(static_cast<std::uint32_t>(v), 10, false));
            break;
        }
        case 'u':
            emitNumber(out, spec, "", digitsOf(va_arg(args, unsigned), 10, false));
            break;
        case 'x':
            emitNumber(out, spec, "", digitsOf(va_arg(args, unsigned), 16, false));
            break;
        case 'X':
            emitNumber(out, spec, "", digitsOf(va_arg(args, unsigned), 16, true));
            break;
        case 's':
        case 'S': {
            const bool ansi = spec.isShort || *p == 'S';
            if (ansi) {
                const char* text = va_arg(args, const char*);
                emitText(out, spec, widen(text));
            } else {
                const char16_t* text = va_arg(args, const char16_t*);
                emitText(out, spec, text == nullptr ? std::u16string{} : std::u16string(text));
            }
            break;
        }
        default:
            out.put(u'%');
            out.put(static_cast<char16_t>(*p));
            break;
        }
    }
    va_end(args);
    out.finish();
    return static_cast<int>(out.used);
}

} // namespace linvx::win32
