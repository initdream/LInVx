#include "linvx/win32.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <chrono>
#include <random>
#include <unistd.h>
#include <unordered_map>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))
#define THISCALL __attribute__((thiscall))

using HRESULT = std::int32_t;
using DWORD = std::uint32_t;
constexpr HRESULT kOk = 0;
constexpr HRESULT kNoInterface = static_cast<HRESULT>(0x80004002u);
constexpr HRESULT kInvalidArg = static_cast<HRESULT>(0x80070057u);

bool traceEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE") != nullptr;
    return enabled;
}

struct Guid {
    std::uint32_t data1 = 0;
    std::uint16_t data2 = 0, data3 = 0;
    std::uint8_t data4[8]{};
};

std::string formatGuid(const Guid& guid) {
    char buffer[48]{};
    std::snprintf(buffer, sizeof(buffer), "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                  guid.data1, guid.data2, guid.data3, guid.data4[0], guid.data4[1], guid.data4[2],
                  guid.data4[3], guid.data4[4], guid.data4[5], guid.data4[6], guid.data4[7]);
    return buffer;
}

bool parseGuid(const char* text, Guid& out) {
    if (text == nullptr) return false;
    if (*text == '{') ++text;
    const auto hexField = [&](int digits, std::uint32_t& value) {
        value = 0;
        for (int i = 0; i < digits; ++i) {
            const char c = text[i];
            unsigned digit = 0;
            if (c >= '0' && c <= '9') digit = static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') digit = static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') digit = static_cast<unsigned>(c - 'A' + 10);
            else return false;
            value = (value << 4) | digit;
        }
        text += digits;
        return true;
    };
    std::uint32_t d1 = 0, d2 = 0, d3 = 0;
    std::uint32_t bytes[8]{};
    if (!hexField(8, d1)) return false;
    if (*text++ != '-') return false;
    if (!hexField(4, d2)) return false;
    if (*text++ != '-') return false;
    if (!hexField(4, d3)) return false;
    if (*text++ != '-') return false;
    for (int part = 0; part < 2; ++part) {
        if (!hexField(2, bytes[part])) return false;
    }
    if (*text++ != '-') return false;
    for (int part = 2; part < 8; ++part) {
        if (!hexField(2, bytes[part])) return false;
    }
    out.data1 = d1;
    out.data2 = static_cast<std::uint16_t>(d2);
    out.data3 = static_cast<std::uint16_t>(d3);
    for (int i = 0; i < 8; ++i) out.data4[i] = static_cast<std::uint8_t>(bytes[i]);
    return true;
}

extern "C" HRESULT WINAPI CLSIDFromString(const char* text, Guid* out) {
    if (text == nullptr || out == nullptr || !parseGuid(text, *out)) {
        return kInvalidArg;
    }
    return kOk;
}

extern "C" void __attribute__((stdcall)) CoTaskMemFree(void* ptr);

extern "C" HRESULT WINAPI CoCreateGuid(Guid* out) {
    if (out == nullptr) {
        return kInvalidArg;
    }
    std::uint8_t bytes[16]{};
    bool filled = false;
    std::random_device rd;
    for (int attempt = 0; attempt < 4 && !filled; ++attempt) {
        try {
            for (std::size_t i = 0; i < sizeof(bytes); i += 4) {
                const std::uint32_t value = rd();
                std::memcpy(bytes + i, &value, 4);
            }
            filled = true;
        } catch (...) {
            break;
        }
    }
    if (!filled) {
        const auto now = static_cast<std::uint64_t>(
            std::chrono::high_resolution_clock::now().time_since_epoch().count());
        const auto pid = static_cast<std::uint64_t>(::getpid());
        for (std::size_t i = 0; i < sizeof(bytes); ++i) {
            bytes[i] = static_cast<std::uint8_t>((now >> ((i % 8) * 8)) ^
                                                 (pid >> (((i + 3) % 8) * 8)) ^ (i * 131));
        }
    }
    std::memcpy(&out->data1, bytes, 4);
    std::memcpy(&out->data2, bytes + 4, 2);
    std::memcpy(&out->data3, bytes + 6, 2);
    std::memcpy(out->data4, bytes + 8, 8);
    out->data2 = static_cast<std::uint16_t>((out->data2 & 0x0fffu) | 0x4000u);
    out->data4[0] = static_cast<std::uint8_t>((out->data4[0] & 0x3fu) | 0x80u);
    return kOk;
}

extern "C" HRESULT WINAPI CoInitialize(void*) { return kOk; }
extern "C" HRESULT WINAPI CoInitializeEx(void*, DWORD) { return kOk; }
extern "C" void WINAPI CoUninitialize() {}
extern "C" HRESULT WINAPI OleInitialize(void*) { return kOk; }
extern "C" void WINAPI OleUninitialize() {}

extern "C" HRESULT WINAPI CoSetProxyBlanket(void*, DWORD, DWORD, void*, DWORD, DWORD, void*, DWORD) {
    return kOk;
}

extern "C" HRESULT WINAPI OleDraw(void*, void*, void*, const void*, void*) {
    return static_cast<HRESULT>(0x80004001u); // E_NOTIMPL: nothing is drawn
}

extern "C" HRESULT WINAPI CoCreateInstance(const Guid* clsid, void* outer, DWORD context,
                                           const Guid* iid, void** out) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: CoCreateInstance(clsctx=%u, clsid=%s, iid=%s)\n", context,
                     clsid != nullptr ? formatGuid(*clsid).c_str() : "(null)",
                     iid != nullptr ? formatGuid(*iid).c_str() : "(null)");
    }
    (void)outer;
    if (out == nullptr) {
        return kInvalidArg;
    }
    *out = nullptr;
    if (void* object = createWbemInstance(clsid, iid); object != nullptr) {
        *out = object;
        return kOk;
    }
    return kNoInterface;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveOle32(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"CLSIDFromString", fnPtr(&CLSIDFromString)},
        {"CoCreateGuid", fnPtr(&CoCreateGuid)},
        {"CoTaskMemFree", fnPtr(&CoTaskMemFree)},
        {"CoCreateInstance", fnPtr(&CoCreateInstance)},
        {"CoInitialize", fnPtr(&CoInitialize)},
        {"CoInitializeEx", fnPtr(&CoInitializeEx)},
        {"CoSetProxyBlanket", fnPtr(&CoSetProxyBlanket)},
        {"CoUninitialize", fnPtr(&CoUninitialize)},
        {"OleDraw", fnPtr(&OleDraw)},
        {"OleInitialize", fnPtr(&OleInitialize)},
        {"OleUninitialize", fnPtr(&OleUninitialize)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
