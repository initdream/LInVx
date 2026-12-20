#include "linvx/win32.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unistd.h>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

// .NET runtime is absent; CorExitProcess is the only export title code
// (or a sibling DLL) binds. It terminates the process with a code.
extern "C" [[noreturn]] void WINAPI CorExitProcess(int exitCode) {
    std::fflush(nullptr);
    ::_Exit(exitCode);
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveMscoree(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"CorExitProcess", fnPtr(&CorExitProcess)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
