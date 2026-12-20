#include "linvx/win32.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using DWORD = std::uint32_t;
using NTSTATUS = std::int32_t;

// Minimal power information: report a successful, all-zero/AC-powered query.
extern "C" NTSTATUS WINAPI CallNtPowerInformation(DWORD, void*, DWORD, void* output,
                                                  DWORD outputLength) {
    if (output != nullptr && outputLength > 0) {
        std::memset(output, 0, outputLength);
    }
    return 0; // STATUS_SUCCESS
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolvePowrprof(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"CallNtPowerInformation", fnPtr(&CallNtPowerInformation)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
