#include "linvx/win32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>

#include <sys/stat.h>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using BOOL = int;
constexpr BOOL kTrue = 1;
constexpr BOOL kFalse = 0;

std::u16string toWideStr(const std::uint16_t* text) {
    if (text == nullptr) return {};
    return {reinterpret_cast<const char16_t*>(text)};
}

std::string toNarrow(const std::u16string& text) {
    std::string out;
    for (char16_t c : text) out.push_back(c <= 0xff ? static_cast<char>(c) : '?');
    return out;
}

extern "C" BOOL WINAPI PathFileExistsA(const char* path) {
    struct stat st {};
    return path != nullptr && ::stat(hostPathForWindows(path).c_str(), &st) == 0 ? kTrue : kFalse;
}

extern "C" BOOL WINAPI PathFileExistsW(const std::uint16_t* path) {
    return PathFileExistsA(toNarrow(toWideStr(path)).c_str());
}

extern "C" char* WINAPI PathAppendA(char* path, const char* more) {
    if (path == nullptr) return nullptr;
    if (more == nullptr || more[0] == '\0') return path;
    std::string result = path;
    if (!result.empty() && result.back() != '\\' && result.back() != '/') {
        result += '\\';
    }
    std::string tail = more;
    while (!tail.empty() && (tail.front() == '\\' || tail.front() == '/')) {
        tail.erase(tail.begin());
    }
    result += tail;
    std::strcpy(path, result.c_str());
    return path;
}

extern "C" std::uint16_t* WINAPI PathAppendW(std::uint16_t* path, const std::uint16_t* more) {
    if (path == nullptr) return nullptr;
    const std::u16string moreWide = toWideStr(more);
    if (moreWide.empty()) return path;
    std::u16string result = toWideStr(path);
    if (!result.empty() && result.back() != u'\\' && result.back() != u'/') {
        result += u'\\';
    }
    std::size_t start = 0;
    while (start < moreWide.size() && (moreWide[start] == u'\\' || moreWide[start] == u'/')) {
        ++start;
    }
    result += moreWide.substr(start);
    result.push_back(0);
    std::memcpy(path, result.data(), result.size() * sizeof(char16_t));
    return path;
}

extern "C" void WINAPI PathStripPathA(char* path) {
    if (path == nullptr) return;
    const char* last = path;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '\\' || *p == '/') {
            last = p + 1;
        }
    }
    if (last != path) {
        std::memmove(path, last, std::strlen(last) + 1);
    }
}

extern "C" void WINAPI PathStripPathW(std::uint16_t* path) {
    if (path == nullptr) return;
    std::u16string text = toWideStr(path);
    std::size_t last = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == u'\\' || text[i] == u'/') {
            last = i + 1;
        }
    }
    std::u16string result = text.substr(last);
    result.push_back(0);
    std::memcpy(path, result.data(), result.size() * sizeof(char16_t));
}

extern "C" char* WINAPI PathFindFileNameA(const char* path) {
    if (path == nullptr) return nullptr;
    const char* last = path;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '\\' || *p == '/') {
            last = p + 1;
        }
    }
    return const_cast<char*>(last);
}

extern "C" const std::uint16_t* WINAPI PathFindFileNameW(const std::uint16_t* path) {
    if (path == nullptr) return nullptr;
    const std::uint16_t* last = path;
    for (const std::uint16_t* p = path; *p != 0; ++p) {
        if (*p == u'\\' || *p == u'/') {
            last = p + 1;
        }
    }
    return last;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveShlwapi(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"PathAppendA", fnPtr(&PathAppendA)},
        {"PathAppendW", fnPtr(&PathAppendW)},
        {"PathFileExistsA", fnPtr(&PathFileExistsA)},
        {"PathFileExistsW", fnPtr(&PathFileExistsW)},
        {"PathFindFileNameA", fnPtr(&PathFindFileNameA)},
        {"PathFindFileNameW", fnPtr(&PathFindFileNameW)},
        {"PathStripPathA", fnPtr(&PathStripPathA)},
        {"PathStripPathW", fnPtr(&PathStripPathW)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
