#include "linvx/win32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using HRESULT = std::int32_t;
using DWORD = std::uint32_t;
constexpr HRESULT kOk = 0;

std::string homeDir() {
    if (const char* home = std::getenv("HOME")) {
        return home;
    }
    return "/home/user";
}

std::string folderForCsidl(int csidl) {
    const std::string home = homeDir();
    csidl &= 0x00ff; // drop CSIDL_FLAG_CREATE / CSIDL_FLAG_DONT_VERIFY
    switch (csidl) {
    case 0x0000: return home + "/Desktop";          // DESKTOP
    case 0x0005: return home + "/Documents";        // PERSONAL
    case 0x0006: return home + "/Music/Favorites";  // FAVORITES
    case 0x0007: return home + "/Music";            // STARTUP (approx)
    case 0x0008: return home + "/.config";          // RECENT (approx)
    case 0x0012: return home + "/Music";            // MUSIC
    case 0x0013: return home + "/Pictures";         // PICTURES
    case 0x001a: {                                  // APPDATA
        if (const char* xdg = std::getenv("XDG_DATA_HOME")) return xdg;
        return home + "/.local/share";
    }
    case 0x001c: {                                  // LOCAL_APPDATA
        if (const char* xdg = std::getenv("XDG_DATA_HOME")) return xdg;
        return home + "/.local/share";
    }
    case 0x0023: {                                  // COMMON_APPDATA
        if (const char* xdg = std::getenv("XDG_DATA_HOME")) return xdg;
        return home + "/.local/share";
    }
    case 0x0024: return "C:\\Windows";              // WINDOWS
    case 0x0025: return "C:\\Windows\\System32";    // SYSTEM
    case 0x0026: return "C:\\Program Files";        // PROGRAM_FILES
    case 0x0028: return home;                       // PROFILE
    default: return home;
    }
}

std::string toWinSlashes(std::string text) {
    std::replace(text.begin(), text.end(), '/', '\\');
    return text;
}

extern "C" int WINAPI SHGetSpecialFolderPathA(void*, char* buffer, int csidl, int) {
    if (buffer == nullptr) return 0;
    const std::string path = toWinSlashes(folderForCsidl(csidl));
    std::memcpy(buffer, path.data(), path.size());
    buffer[path.size()] = '\0';
    return 1;
}
extern "C" int WINAPI SHGetSpecialFolderPathW(void*, std::uint16_t* buffer, int csidl, int) {
    if (buffer == nullptr) return 0;
    const std::string narrow = toWinSlashes(folderForCsidl(csidl));
    for (std::size_t i = 0; i < narrow.size(); ++i) buffer[i] = static_cast<unsigned char>(narrow[i]);
    buffer[narrow.size()] = 0;
    return 1;
}

extern "C" HRESULT WINAPI SHGetFolderPathA(void*, int csidl, void*, DWORD, char* buffer) {
    if (buffer == nullptr) {
        return static_cast<HRESULT>(0x80070057u); // E_INVALIDARG
    }
    const std::string path = toWinSlashes(folderForCsidl(csidl));
    // Copy only the actual path + terminator. strncpy() would zero-pad all the
    // way to 260 bytes and overflow callers that pass a smaller stack buffer
    // (GTA IV uses a 256-byte buffer here, clobbering its stack cookie).
    const std::size_t length = std::min<std::size_t>(path.size(), 259);
    std::memcpy(buffer, path.data(), length);
    buffer[length] = '\0';
    return kOk;
}

extern "C" HRESULT WINAPI SHGetFolderPathW(void*, int csidl, void*, DWORD, std::uint16_t* buffer) {
    if (buffer == nullptr) {
        return static_cast<HRESULT>(0x80070057u);
    }
    const std::string narrow = toWinSlashes(folderForCsidl(csidl));
    std::size_t length = 0;
    for (char c : narrow) {
        if (length >= 259) break;
        buffer[length++] = static_cast<unsigned char>(c);
    }
    buffer[length] = 0;
    return kOk;
}

struct KnownFolderGuid {
    std::uint32_t data1 = 0;
    std::uint16_t data2 = 0;
    std::uint16_t data3 = 0;
    std::uint8_t data4[8]{};
};

bool guidEquals(const KnownFolderGuid& a, std::uint32_t d1, std::uint16_t d2, std::uint16_t d3,
                std::uint8_t b0, std::uint8_t b1, std::uint8_t b2, std::uint8_t b3,
                std::uint8_t b4, std::uint8_t b5, std::uint8_t b6, std::uint8_t b7) {
    return a.data1 == d1 && a.data2 == d2 && a.data3 == d3 && a.data4[0] == b0 &&
           a.data4[1] == b1 && a.data4[2] == b2 && a.data4[3] == b3 && a.data4[4] == b4 &&
           a.data4[5] == b5 && a.data4[6] == b6 && a.data4[7] == b7;
}

extern "C" HRESULT WINAPI SHGetKnownFolderPath(const KnownFolderGuid* rfid, DWORD flags, void*,
                                               std::uint16_t** outPath) {
    if (outPath == nullptr || rfid == nullptr) {
        return static_cast<HRESULT>(0x80070057u);
    }
    *outPath = nullptr;
    int csidl = 0x001a; // APPDATA default
    if (guidEquals(*rfid, 0x3EB685DB, 0x65F9, 0x4CF6, 0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72,
                   0x9F, 0x3D)) {
        csidl = 0x001a; // RoamingAppData
    } else if (guidEquals(*rfid, 0xF1B32785, 0x6FBA, 0x4FCF, 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15,
                          0x70, 0x91)) {
        csidl = 0x001c; // LocalAppData
    } else if (guidEquals(*rfid, 0xFDD39AD0, 0x238F, 0x46AF, 0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03,
                          0x69, 0xC7) ||
               guidEquals(*rfid, 0xED4824AF, 0xDCE4, 0x45A8, 0x81, 0xE2, 0xFC, 0x79, 0x65, 0x08,
                          0x36, 0x34)) {
        csidl = 0x0005; // Documents / PublicDocuments
    } else if (guidEquals(*rfid, 0x5E6C858F, 0x0E22, 0x4760, 0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6,
                          0x71, 0x73)) {
        csidl = 0x0028; // Profile
    } else if (guidEquals(*rfid, 0x4C5C32FF, 0xBB9D, 0x43B0, 0xB5, 0xB4, 0x2D, 0x72, 0xE5, 0x4E,
                          0xAA, 0xA4)) {
        csidl = 0x0005; // SavedGames (approximate with Documents)
    } else if (guidEquals(*rfid, 0x62AB5D82, 0xFDC1, 0x4DC3, 0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49,
                          0x5D, 0x97)) {
        csidl = 0x0023; // ProgramData
    }
    if ((flags & 0x8000u) != 0) { // KF_FLAG_CREATE
        std::error_code ec;
        std::filesystem::create_directories(hostPathForWindows(
            toWinSlashes(folderForCsidl(csidl))), ec);
    }
    const std::string path = toWinSlashes(folderForCsidl(csidl));
    auto* buffer = new std::uint16_t[path.size() + 1]();
    for (std::size_t i = 0; i < path.size(); ++i) {
        buffer[i] = static_cast<unsigned char>(path[i]);
    }
    buffer[path.size()] = 0;
    *outPath = buffer;
    return kOk;
}

extern "C" void WINAPI CoTaskMemFree(void* ptr) { delete[] static_cast<std::uint16_t*>(ptr); }

extern "C" int WINAPI SHCreateDirectoryExA(void*, const char* path, void*) {
    if (path == nullptr) {
        return 87; // ERROR_INVALID_PARAMETER
    }
    std::error_code ec;
    const std::string linux = hostPathForWindows(path);
    if (std::filesystem::is_directory(linux, ec)) {
        return 183; // ERROR_ALREADY_EXISTS (documented for this API)
    }
    if (!std::filesystem::create_directories(linux, ec) && ec) {
        return static_cast<int>(ec.value());
    }
    return 0;
}

extern "C" int WINAPI SHCreateDirectoryExW(void*, const std::uint16_t* path, void*) {
    if (path == nullptr) {
        return 87;
    }
    std::string narrow;
    for (const std::uint16_t* p = path; *p != 0; ++p) {
        narrow.push_back(*p <= 0xff ? static_cast<char>(*p) : '?');
    }
    return SHCreateDirectoryExA(nullptr, narrow.c_str(), nullptr);
}

extern "C" void* WINAPI ShellExecuteA(void*, const char* operation, const char* file,
                                      const char* parameters, const char* directory, int) {
    (void)operation; (void)parameters; (void)directory;
    if (file == nullptr) {
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(2)); // SE_ERR_FNF
    }
    // No process spawning in this milestone; report success (instance > 32).
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(42));
}

extern "C" void* WINAPI ShellExecuteW(void*, const std::uint16_t*, const std::uint16_t* file,
                                      const std::uint16_t*, const std::uint16_t*, int) {
    if (file == nullptr) {
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(2));
    }
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(42));
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveShell32(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"SHCreateDirectoryExA", fnPtr(&SHCreateDirectoryExA)},
        {"SHCreateDirectoryExW", fnPtr(&SHCreateDirectoryExW)},
        {"SHGetSpecialFolderPathA", fnPtr(&SHGetSpecialFolderPathA)},
        {"SHGetSpecialFolderPathW", fnPtr(&SHGetSpecialFolderPathW)},
        {"SHGetFolderPathA", fnPtr(&SHGetFolderPathA)},
        {"SHGetFolderPathW", fnPtr(&SHGetFolderPathW)},
        {"SHGetKnownFolderPath", fnPtr(&SHGetKnownFolderPath)},
        {"ShellExecuteA", fnPtr(&ShellExecuteA)},
        {"ShellExecuteW", fnPtr(&ShellExecuteW)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
