#include "linvx/win32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using HRESULT = std::int32_t;
using BOOL = int;
using DWORD = std::uint32_t;
constexpr HRESULT kOk = 0;

bool traceEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE") != nullptr;
    return enabled;
}

// Fake IDirectDraw COM object (DirectDraw 1 interface, 23 vtable slots).
// GTA IV only enumerates adapters and queries display modes; methods are
// stdcall with `this` as the first stack argument (MSVC COM ABI).
struct FakeDirectDraw {
    void** vtable = nullptr;
    std::int32_t refCount = 1;
};

void ddFillDisplayMode(void* desc, std::uint32_t width, std::uint32_t height,
                       std::uint32_t refresh = 60) {
    if (desc == nullptr) {
        return;
    }
    auto* bytes = static_cast<unsigned char*>(desc);
    const std::uint32_t given = *reinterpret_cast<std::uint32_t*>(bytes);
    const std::uint32_t size = given >= 0x6c && given <= 0x200 ? given : 0x6c;
    std::memset(bytes, 0, size);
    auto* d = reinterpret_cast<std::uint32_t*>(bytes);
    d[0] = size; // dwSize
    d[1] = 0x0000001d; // DDSD_CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|REFRESHRATE? (approx)
    d[2] = height;     // dwHeight
    d[3] = width;      // dwWidth
    d[4] = width * 4;  // lPitch
    d[6] = refresh;    // dwRefreshRate
    // ddpfPixelFormat at 0x48: 32-bit A8R8G8B8
    d[0x48 / 4 + 0] = 32;           // dwSize
    d[0x48 / 4 + 1] = 0x00000041;   // DDPF_RGB | DDPF_ALPHAPIXELS
    d[0x48 / 4 + 3] = 32;           // dwRGBBitCount
    d[0x48 / 4 + 4] = 0x00ff0000;   // R
    d[0x48 / 4 + 5] = 0x0000ff00;   // G
    d[0x48 / 4 + 6] = 0x000000ff;   // B
    d[0x48 / 4 + 7] = 0xff000000;   // A
}

void* directDraw7Table();
void* directDrawTable();

extern "C" HRESULT WINAPI ddQueryInterface(FakeDirectDraw* self, const void* riid, void** out) {
    if (out == nullptr) return static_cast<HRESULT>(0x80070057u);
    // GTA IV queries IID_IDirectDraw7 ({15E65EC0-3B9C-11D2-B92F-00609797EA5B});
    // the returned interface uses the larger (30-slot) IDirectDraw7 vtable.
    static const unsigned char kIidDirectDraw7[16] = {
        0xc0, 0x5e, 0xe6, 0x15, 0x9c, 0x3b, 0xd2, 0x11,
        0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b,
    };
    if (riid != nullptr && std::memcmp(riid, kIidDirectDraw7, 16) == 0) {
        self->vtable = static_cast<void**>(directDraw7Table());
    }
    *out = self;
    ++self->refCount;
    return kOk;
}
extern "C" std::uint32_t WINAPI ddAddRef(FakeDirectDraw* self) {
    return static_cast<std::uint32_t>(++self->refCount);
}
extern "C" std::uint32_t WINAPI ddRelease(FakeDirectDraw* self) {
    return static_cast<std::uint32_t>(--self->refCount);
}
extern "C" HRESULT WINAPI ddCompact(FakeDirectDraw*) { return kOk; }
extern "C" HRESULT WINAPI ddCreateClipper(FakeDirectDraw*, DWORD, void** out, void*) {
    if (out != nullptr) *out = nullptr;
    return kOk;
}
extern "C" HRESULT WINAPI ddCreatePalette(FakeDirectDraw*, DWORD, const void*, void** out, void*) {
    if (out != nullptr) *out = nullptr;
    return kOk;
}
extern "C" HRESULT WINAPI ddCreateSurface(FakeDirectDraw*, const void*, void** out, void*) {
    if (out != nullptr) *out = nullptr;
    return static_cast<HRESULT>(0x887601C2u); // DDERR_UNSUPPORTED
}
extern "C" HRESULT WINAPI ddDuplicateSurface(FakeDirectDraw*, void*, void** out) {
    if (out != nullptr) *out = nullptr;
    return static_cast<HRESULT>(0x887601C2u);
}
extern "C" HRESULT WINAPI ddEnumDisplayModes(FakeDirectDraw*, DWORD, const void*, void* context,
                                              void* callback) {
    const auto modes = hostDisplayModes();
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: IDirectDraw::EnumDisplayModes (%zu modes)\n", modes.size());
    }
    if (callback != nullptr) {
        for (const auto& m : modes) {
            unsigned char mode[0x6c]{};
            *reinterpret_cast<std::uint32_t*>(mode) = 0x6c;
            ddFillDisplayMode(mode, static_cast<std::uint32_t>(m.width),
                              static_cast<std::uint32_t>(m.height),
                              static_cast<std::uint32_t>(m.refresh));
            const std::uint32_t args[2] = {
                static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(mode)),
                static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(context)),
            };
            (void)callTitleStdcall(callback, args, 2);
        }
    }
    return kOk;
}
void queryReportedVideoMemory(DWORD& total, DWORD& freeMem);
void fillDirectDrawCaps(void* caps);

extern "C" HRESULT WINAPI ddEnumSurfaces(FakeDirectDraw*, DWORD, const void*, void*, void*) {
    return kOk;
}
extern "C" HRESULT WINAPI ddFlipToGDISurface(FakeDirectDraw*) { return kOk; }
extern "C" HRESULT WINAPI ddGetDisplayMode(FakeDirectDraw*, void* desc) {
    const HostDisplayMode mode = hostDesktopDisplayMode();
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: IDirectDraw::GetDisplayMode %dx%d@%d\n", mode.width,
                     mode.height, mode.refresh);
    }
    ddFillDisplayMode(desc, static_cast<std::uint32_t>(mode.width),
                      static_cast<std::uint32_t>(mode.height),
                      static_cast<std::uint32_t>(mode.refresh));
    return kOk;
}
extern "C" HRESULT WINAPI ddGetFourCCCodes(FakeDirectDraw*, DWORD* count, DWORD*) {
    if (count != nullptr) *count = 0;
    return kOk;
}
extern "C" HRESULT WINAPI ddGetGDISurface(FakeDirectDraw*, void** out) {
    if (out != nullptr) *out = nullptr;
    return kOk;
}
extern "C" HRESULT WINAPI ddGetMonitorFrequency(FakeDirectDraw*, DWORD* frequency) {
    if (frequency != nullptr) *frequency = static_cast<DWORD>(hostDesktopDisplayMode().refresh);
    return kOk;
}
extern "C" HRESULT WINAPI ddGetScanLine(FakeDirectDraw*, DWORD* line) {
    if (line != nullptr) *line = 0;
    return kOk;
}
extern "C" HRESULT WINAPI ddGetVerticalBlankStatus(FakeDirectDraw*, BOOL* inVb) {
    if (inVb != nullptr) *inVb = 0;
    return kOk;
}
extern "C" HRESULT WINAPI ddInitialize(FakeDirectDraw*, const void*) { return kOk; }
extern "C" HRESULT WINAPI ddRestoreDisplayMode(FakeDirectDraw*) { return kOk; }
extern "C" HRESULT WINAPI ddSetCooperativeLevel(FakeDirectDraw*, void*, DWORD) { return kOk; }
extern "C" HRESULT WINAPI ddSetDisplayMode(FakeDirectDraw*, DWORD, DWORD, DWORD) { return kOk; }
extern "C" HRESULT WINAPI ddSetDisplayMode7(FakeDirectDraw*, DWORD, DWORD, DWORD, DWORD, DWORD) {
    return kOk;
}
extern "C" HRESULT WINAPI ddWaitForVerticalBlank(FakeDirectDraw*, DWORD, void*) { return kOk; }
// GTA IV uses the DirectDraw free-memory value as its video-memory budget.
// Query the real host GPU instead of the old hardcoded 512/384 MB values,
// then clamp below the signed 32-bit boundary: GTA IV's resource-limit and
// Auto Configure code converts/compares the byte count as a signed int, so
// reporting more than 2047 MiB (e.g. 4087 MiB) wraps negative and makes it
// claim the settings exceed the resource limits. Keep an 8 MiB reserve.
std::uint64_t queryHostVideoMemoryBytes() {
    static const std::uint64_t cached = [] () -> std::uint64_t {
        std::uint64_t best = 0;
        std::error_code ec;
        const std::filesystem::path drmRoot("/sys/class/drm");
        if (std::filesystem::is_directory(drmRoot, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(drmRoot, ec)) {
                std::ifstream file(entry.path() / "device" / "mem_info_vram_total");
                std::uint64_t bytes = 0;
                if (file && (file >> bytes)) {
                    best = std::max(best, bytes);
                }
            }
        }
        if (best != 0) {
            return best;
        }
        return 1024ull * 1024ull * 1024ull; // safe fallback if DRM info is unavailable
    }();
    return cached;
}

void queryReportedVideoMemory(DWORD& total, DWORD& freeMem) {
    constexpr std::uint64_t kMaxReportedBytes = 0x7FF00000ull; // 2047 MiB, below INT32_MAX
    constexpr std::uint64_t kReserveBytes = 8ull * 1024ull * 1024ull;
    const std::uint64_t hostBytes = queryHostVideoMemoryBytes();
    const std::uint64_t totalBytes = std::min(hostBytes, kMaxReportedBytes);
    const std::uint64_t freeBytes = totalBytes > kReserveBytes ? totalBytes - kReserveBytes : totalBytes;
    total = static_cast<DWORD>(totalBytes);
    freeMem = static_cast<DWORD>(freeBytes);
}

void fillDirectDrawCaps(void* caps) {
    if (caps == nullptr) return;
    auto* words = static_cast<DWORD*>(caps);
    std::size_t size = words[0];
    if (size < 4 || size > 0x400) size = 0x2c0; // full DDCAPS_DX7 size fallback
    std::memset(caps, 0, size);
    words[0] = static_cast<DWORD>(size);
    if (size >= 0x44) {
        DWORD total = 0, freeMem = 0;
        queryReportedVideoMemory(total, freeMem);
        words[15] = total;   // dwVidMemTotal
        words[16] = freeMem; // dwVidMemFree
    }
}

extern "C" HRESULT WINAPI ddGetCaps(FakeDirectDraw*, void* driverCaps, void* helCaps) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: IDirectDraw::GetCaps(drv=%p hel=%p)\n", driverCaps, helCaps);
    }
    fillDirectDrawCaps(driverCaps);
    if (helCaps != nullptr && helCaps != driverCaps) {
        fillDirectDrawCaps(helCaps);
    }
    return kOk;
}
extern "C" HRESULT WINAPI ddGetAvailableVidMem(FakeDirectDraw*, const void*, DWORD* total,
                                               DWORD* freeMem) {
    DWORD totalBytes = 0, freeBytes = 0;
    queryReportedVideoMemory(totalBytes, freeBytes);
    if (total != nullptr) *total = totalBytes;
    if (freeMem != nullptr) *freeMem = freeBytes;
    if (traceEnabled()) {
        std::fprintf(stderr,
                     "linvx: IDirectDraw7::GetAvailableVidMem total=%u MB free=%u MB\n",
                     totalBytes >> 20, freeBytes >> 20);
    }
    return kOk;
}

extern "C" HRESULT WINAPI ddGetSurfaceFromDC(FakeDirectDraw*, void*, void** out) {
    if (out != nullptr) *out = nullptr;
    return static_cast<HRESULT>(0x887601C2u);
}
extern "C" HRESULT WINAPI ddRestoreAllSurfaces(FakeDirectDraw*) { return kOk; }
extern "C" HRESULT WINAPI ddTestCooperativeLevel(FakeDirectDraw*) { return kOk; }
extern "C" HRESULT WINAPI ddGetDeviceIdentifier(FakeDirectDraw*, void* identifier, DWORD) {
    if (identifier != nullptr) std::memset(identifier, 0, 0x198);
    return kOk;
}
extern "C" HRESULT WINAPI ddStartModeTest(FakeDirectDraw*, void*, DWORD, DWORD) { return kOk; }
extern "C" HRESULT WINAPI ddEvaluateMode(FakeDirectDraw*, DWORD, DWORD* timeout) {
    if (timeout != nullptr) *timeout = 0;
    return kOk;
}

void* directDraw7Table() {
    static void** table = [] {
        auto* t = new void*[30]();
        void** v1 = static_cast<void**>(directDrawTable());
        for (int i = 0; i < 23; ++i) t[i] = v1[i];
        t[21] = reinterpret_cast<void*>(&ddSetDisplayMode7);
        t[23] = reinterpret_cast<void*>(&ddGetAvailableVidMem);
        t[24] = reinterpret_cast<void*>(&ddGetSurfaceFromDC);
        t[25] = reinterpret_cast<void*>(&ddRestoreAllSurfaces);
        t[26] = reinterpret_cast<void*>(&ddTestCooperativeLevel);
        t[27] = reinterpret_cast<void*>(&ddGetDeviceIdentifier);
        t[28] = reinterpret_cast<void*>(&ddStartModeTest);
        t[29] = reinterpret_cast<void*>(&ddEvaluateMode);
        return t;
    }();
    return table;
}

void* directDrawTable() {
    static void** table = [] {
        auto* t = new void*[23]();
        t[0] = reinterpret_cast<void*>(&ddQueryInterface);
        t[1] = reinterpret_cast<void*>(&ddAddRef);
        t[2] = reinterpret_cast<void*>(&ddRelease);
        t[3] = reinterpret_cast<void*>(&ddCompact);
        t[4] = reinterpret_cast<void*>(&ddCreateClipper);
        t[5] = reinterpret_cast<void*>(&ddCreatePalette);
        t[6] = reinterpret_cast<void*>(&ddCreateSurface);
        t[7] = reinterpret_cast<void*>(&ddDuplicateSurface);
        t[8] = reinterpret_cast<void*>(&ddEnumDisplayModes);
        t[9] = reinterpret_cast<void*>(&ddEnumSurfaces);
        t[10] = reinterpret_cast<void*>(&ddFlipToGDISurface);
        t[11] = reinterpret_cast<void*>(&ddGetCaps);
        t[12] = reinterpret_cast<void*>(&ddGetDisplayMode);
        t[13] = reinterpret_cast<void*>(&ddGetFourCCCodes);
        t[14] = reinterpret_cast<void*>(&ddGetGDISurface);
        t[15] = reinterpret_cast<void*>(&ddGetMonitorFrequency);
        t[16] = reinterpret_cast<void*>(&ddGetScanLine);
        t[17] = reinterpret_cast<void*>(&ddGetVerticalBlankStatus);
        t[18] = reinterpret_cast<void*>(&ddInitialize);
        t[19] = reinterpret_cast<void*>(&ddRestoreDisplayMode);
        t[20] = reinterpret_cast<void*>(&ddSetCooperativeLevel);
        t[21] = reinterpret_cast<void*>(&ddSetDisplayMode);
        t[22] = reinterpret_cast<void*>(&ddWaitForVerticalBlank);
        return t;
    }();
    return table;
}

extern "C" HRESULT WINAPI DirectDrawCreate(const void*, void** out, void*) {
    if (out == nullptr) {
        return static_cast<HRESULT>(0x80070057u);
    }
    auto* obj = new FakeDirectDraw();
    obj->vtable = static_cast<void**>(directDrawTable());
    *out = obj;
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: DirectDrawCreate -> %p\n", static_cast<void*>(obj));
    }
    return kOk;
}

extern "C" HRESULT WINAPI DirectDrawCreateEx(const void*, void** out, const void*, void*) {
    return DirectDrawCreate(nullptr, out, nullptr);
}

// DirectDraw is only used by title code to enumerate display devices. Report a
// single primary display adapter via the caller's callback.
extern "C" HRESULT WINAPI DirectDrawEnumerateExA(void* callback, void* context, DWORD flags) {
    (void)flags;
    if (callback != nullptr) {
        static const char description[] = "Primary Display Driver";
        static const char driverName[] = "display";
        const std::uint32_t args[5] = {
            0, // lpGUID = nullptr (primary device)
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(description)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(driverName)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(context)),
            0x00010001u, // HMONITOR sentinel
        };
        (void)callTitleStdcall(callback, args, 5);
    }
    return kOk;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateExW(void* callback, void* context, DWORD flags) {
    (void)flags;
    if (callback != nullptr) {
        static const char16_t description[] = u"Primary Display Driver";
        static const char16_t driverName[] = u"display";
        const std::uint32_t args[5] = {
            0,
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(description)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(driverName)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(context)),
            0x00010001u,
        };
        (void)callTitleStdcall(callback, args, 5);
    }
    return kOk;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateA(void* callback, void* context) {
    if (callback != nullptr) {
        static const char description[] = "Primary Display Driver";
        static const char driverName[] = "display";
        const std::uint32_t args[4] = {
            0,
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(description)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(driverName)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(context)),
        };
        (void)callTitleStdcall(callback, args, 4);
    }
    return kOk;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateW(void* callback, void* context) {
    if (callback != nullptr) {
        static const char16_t description[] = u"Primary Display Driver";
        static const char16_t driverName[] = u"display";
        const std::uint32_t args[4] = {
            0,
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(description)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(driverName)),
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(context)),
        };
        (void)callTitleStdcall(callback, args, 4);
    }
    return kOk;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveDdraw(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"DirectDrawCreate", fnPtr(&DirectDrawCreate)},
        {"DirectDrawCreateEx", fnPtr(&DirectDrawCreateEx)},
        {"DirectDrawEnumerateA", fnPtr(&DirectDrawEnumerateA)},
        {"DirectDrawEnumerateExA", fnPtr(&DirectDrawEnumerateExA)},
        {"DirectDrawEnumerateExW", fnPtr(&DirectDrawEnumerateExW)},
        {"DirectDrawEnumerateW", fnPtr(&DirectDrawEnumerateW)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
