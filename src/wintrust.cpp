#include "linvx/win32.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

// Report a successful trust result so compatibility callers that only check
// for ERROR_SUCCESS can continue.
extern "C" std::int32_t WINAPI WinVerifyTrust(void*, const void*, void* data) {
    static const bool trace = std::getenv("LINVX_TRACE") != nullptr;
    if (trace) {
        std::fprintf(stderr, "linvx: WinVerifyTrust(wtd=%p)\n", data);
    }
    return 0; // ERROR_SUCCESS
}

extern "C" std::int32_t WINAPI WinVerifyTrustEx(void*, const void*, void* data) {
    return WinVerifyTrust(nullptr, nullptr, data);
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveWinTrust(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"WinVerifyTrust", fnPtr(&WinVerifyTrust)},
        {"WinVerifyTrustEx", fnPtr(&WinVerifyTrustEx)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
