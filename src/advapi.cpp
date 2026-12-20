#include "linvx/win32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using BOOL = int;
using DWORD = std::uint32_t;
using LONG = std::int32_t;
using HANDLE = void*;
using HKEY = void*;

constexpr BOOL kTrue = 1;
constexpr BOOL kFalse = 0;
constexpr LONG kSuccess = 0;
constexpr LONG kFileNotFound = 2;
constexpr LONG kInvalidParameter = 87;
constexpr LONG kMoreData = 234;
constexpr LONG kNoMoreItems = 259;

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

struct RegValue {
    DWORD type = 1; // REG_SZ
    std::vector<unsigned char> data;
};

struct RegKeyObject {
    std::string path; // full path including root name, e.g. HKEY_LOCAL_MACHINE\SOFTWARE\...
};

std::mutex g_mu;
std::unordered_set<std::string> g_existingKeys; // lower-case full paths
std::unordered_map<std::string, std::map<std::string, RegValue>> g_values; // key -> name -> value
std::unordered_set<HKEY> g_openKeys;

std::string rootName(std::uintptr_t predefined) {
    switch (predefined) {
    case 0x80000000: return "HKEY_CLASSES_ROOT";
    case 0x80000001: return "HKEY_CURRENT_USER";
    case 0x80000002: return "HKEY_LOCAL_MACHINE";
    case 0x80000003: return "HKEY_USERS";
    case 0x80000004: return "HKEY_PERFORMANCE_DATA";
    case 0x80000005: return "HKEY_CURRENT_CONFIG";
    case 0x80000006: return "HKEY_DYN_DATA";
    default: return {};
    }
}

bool isPredefined(HKEY key) {
    return !rootName(reinterpret_cast<std::uintptr_t>(key)).empty();
}

std::string pathOf(HKEY key) {
    if (key == nullptr) {
        return {};
    }
    if (isPredefined(key)) {
        return rootName(reinterpret_cast<std::uintptr_t>(key));
    }
    std::lock_guard lock(g_mu);
    if (g_openKeys.contains(key)) {
        return static_cast<RegKeyObject*>(key)->path;
    }
    return {};
}

void ensureKeyExists(const std::string& fullPath) {
    // Insert the key and every intermediate prefix (like RegCreateKeyEx).
    std::string current;
    std::size_t start = 0;
    while (start <= fullPath.size()) {
        const std::size_t slash = fullPath.find('\\', start);
        const std::size_t end = slash == std::string::npos ? fullPath.size() : slash;
        if (!current.empty()) {
            current += '\\';
        }
        current += fullPath.substr(start, end - start);
        g_existingKeys.insert(lower(current));
        start = end + 1;
        if (slash == std::string::npos) {
            break;
        }
    }
}

HKEY openKeyObject(const std::string& fullPath) {
    auto* obj = new RegKeyObject{fullPath};
    std::lock_guard lock(g_mu);
    g_openKeys.insert(obj);
    return obj;
}

std::string joinedPath(HKEY parent, const char* subKey) {
    const std::string base = pathOf(parent);
    if (base.empty()) {
        return {};
    }
    if (subKey == nullptr || subKey[0] == '\0') {
        return base;
    }
    return base + "\\" + subKey;
}

extern "C" LONG WINAPI RegOpenKeyExA(HKEY parent, const char* subKey, DWORD, DWORD, HKEY* result) {
    if (result == nullptr) {
        return kInvalidParameter;
    }
    *result = nullptr;
    const std::string full = joinedPath(parent, subKey);
    if (full.empty()) {
        return kInvalidParameter;
    }
    if (full.find('\\') != std::string::npos) { // not a bare root key
        std::lock_guard lock(g_mu);
        if (!g_existingKeys.contains(lower(full))) {
            return kFileNotFound;
        }
    }
    *result = openKeyObject(full);
    return kSuccess;
}

extern "C" LONG WINAPI RegOpenKeyA(HKEY parent, const char* subKey, HKEY* result) {
    return RegOpenKeyExA(parent, subKey, 0, 0, result);
}

extern "C" LONG WINAPI RegCreateKeyExA(HKEY parent, const char* subKey, DWORD, char*, DWORD, DWORD,
                                       void*, HKEY* result, DWORD* disposition) {
    if (result == nullptr) {
        return kInvalidParameter;
    }
    *result = nullptr;
    const std::string full = joinedPath(parent, subKey);
    if (full.empty()) {
        return kInvalidParameter;
    }
    bool existed = false;
    {
        std::lock_guard lock(g_mu);
        existed = g_existingKeys.contains(lower(full));
        ensureKeyExists(full);
    }
    if (disposition != nullptr) {
        *disposition = existed ? 2 : 1; // REG_OPENED_EXISTING_KEY / REG_CREATED_NEW_KEY
    }
    *result = openKeyObject(full);
    return kSuccess;
}

extern "C" LONG WINAPI RegCloseKey(HKEY key) {
    if (key == nullptr || isPredefined(key)) {
        return kSuccess;
    }
    bool known = false;
    {
        std::lock_guard lock(g_mu);
        known = g_openKeys.erase(key) > 0;
    }
    if (!known) {
        return 6; // ERROR_INVALID_HANDLE
    }
    delete static_cast<RegKeyObject*>(key);
    return kSuccess;
}

extern "C" LONG WINAPI RegQueryValueExA(HKEY key, const char* valueName, DWORD*, DWORD* type,
                                        unsigned char* data, DWORD* dataSize) {
    if (dataSize == nullptr) {
        return kInvalidParameter;
    }
    const std::string full = pathOf(key);
    if (full.empty()) {
        return kInvalidParameter;
    }
    const std::string name = valueName == nullptr ? "" : lower(valueName);
    std::lock_guard lock(g_mu);
    const auto keyIt = g_values.find(lower(full));
    if (keyIt == g_values.end()) {
        return kFileNotFound;
    }
    const auto valueIt = keyIt->second.find(name);
    if (valueIt == keyIt->second.end()) {
        return kFileNotFound;
    }
    const RegValue& value = valueIt->second;
    if (type != nullptr) {
        *type = value.type;
    }
    const DWORD needed = static_cast<DWORD>(value.data.size());
    if (data == nullptr) {
        *dataSize = needed;
        return kSuccess;
    }
    if (*dataSize < needed) {
        if (needed > 0) {
            std::memcpy(data, value.data.data(), *dataSize);
        }
        *dataSize = needed;
        return kMoreData;
    }
    if (needed > 0) {
        std::memcpy(data, value.data.data(), needed);
    }
    *dataSize = needed;
    return kSuccess;
}

extern "C" LONG WINAPI RegSetValueExA(HKEY key, const char* valueName, DWORD, DWORD type,
                                      const unsigned char* data, DWORD dataSize) {
    const std::string full = pathOf(key);
    if (full.empty()) {
        return kInvalidParameter;
    }
    RegValue value;
    value.type = type;
    if (data != nullptr && dataSize > 0) {
        value.data.assign(data, data + dataSize);
    }
    std::lock_guard lock(g_mu);
    g_existingKeys.insert(lower(full));
    g_values[lower(full)][valueName == nullptr ? "" : lower(valueName)] = std::move(value);
    return kSuccess;
}

extern "C" LONG WINAPI RegEnumKeyA(HKEY key, DWORD index, char* name, DWORD* nameLength, DWORD*,
                                   char*, DWORD*, void*) {
    const std::string full = pathOf(key);
    if (full.empty() || name == nullptr || nameLength == nullptr) {
        return kInvalidParameter;
    }
    const std::string prefix = lower(full) + "\\";
    std::vector<std::string> children;
    {
        std::lock_guard lock(g_mu);
        for (const std::string& existing : g_existingKeys) {
            if (!existing.starts_with(prefix)) {
                continue;
            }
            const std::string rest = existing.substr(prefix.size());
            if (rest.find('\\') == std::string::npos && !rest.empty()) {
                children.push_back(rest);
            }
        }
    }
    std::sort(children.begin(), children.end());
    if (index >= children.size()) {
        return kNoMoreItems;
    }
    const std::string& child = children[index];
    const DWORD capacity = *nameLength;
    const DWORD needed = static_cast<DWORD>(child.size());
    if (capacity > 0) {
        const std::size_t count = std::min<std::size_t>(child.size(), capacity - 1);
        std::memcpy(name, child.data(), count);
        name[count] = '\0';
    }
    *nameLength = needed;
    return kSuccess;
}

extern "C" LONG WINAPI RegDeleteValueA(HKEY key, const char* valueName) {
    const std::string full = pathOf(key);
    if (full.empty()) {
        return kInvalidParameter;
    }
    std::lock_guard lock(g_mu);
    auto it = g_values.find(lower(full));
    if (it == g_values.end() || it->second.erase(valueName == nullptr ? "" : lower(valueName)) == 0) {
        return kFileNotFound;
    }
    return kSuccess;
}

// --- CryptoAPI ------------------------------------------------------------------

// Self-contained SHA-1 and MD5 implementations for the CryptoAPI hash helpers.
inline std::uint32_t rotl32(std::uint32_t v, int bits) {
    return (v << bits) | (v >> (32 - bits));
}

std::vector<unsigned char> sha1Digest(const std::vector<unsigned char>& data) {
    std::uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::vector<unsigned char> msg(data);
    const std::uint64_t bitLen = static_cast<std::uint64_t>(data.size()) * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) {
        msg.push_back(0);
    }
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<unsigned char>((bitLen >> (i * 8)) & 0xff));
    }
    for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(msg[chunk + i * 4]) << 24) |
                   (static_cast<std::uint32_t>(msg[chunk + i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(msg[chunk + i * 4 + 2]) << 8) |
                   static_cast<std::uint32_t>(msg[chunk + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const std::uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = temp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    std::vector<unsigned char> out(20);
    for (int i = 0; i < 5; ++i) {
        out[i * 4] = static_cast<unsigned char>(h[i] >> 24);
        out[i * 4 + 1] = static_cast<unsigned char>(h[i] >> 16);
        out[i * 4 + 2] = static_cast<unsigned char>(h[i] >> 8);
        out[i * 4 + 3] = static_cast<unsigned char>(h[i]);
    }
    return out;
}

std::vector<unsigned char> md5Digest(const std::vector<unsigned char>& data) {
    static const std::uint32_t k[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au,
        0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u,
        0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
        0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
        0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u,
        0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
    static const int s[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                              5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    std::uint32_t a0 = 0x67452301u, b0 = 0xefcdab89u, c0 = 0x98badcfeu, d0 = 0x10325476u;
    std::vector<unsigned char> msg(data);
    const std::uint64_t bitLen = static_cast<std::uint64_t>(data.size()) * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) {
        msg.push_back(0);
    }
    for (int i = 0; i < 8; ++i) {
        msg.push_back(static_cast<unsigned char>((bitLen >> (i * 8)) & 0xff));
    }
    for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        std::uint32_t m[16];
        for (int i = 0; i < 16; ++i) {
            m[i] = static_cast<std::uint32_t>(msg[chunk + i * 4]) |
                   (static_cast<std::uint32_t>(msg[chunk + i * 4 + 1]) << 8) |
                   (static_cast<std::uint32_t>(msg[chunk + i * 4 + 2]) << 16) |
                   (static_cast<std::uint32_t>(msg[chunk + i * 4 + 3]) << 24);
        }
        std::uint32_t a = a0, b = b0, c = c0, d = d0;
        for (int i = 0; i < 64; ++i) {
            std::uint32_t f, g;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = static_cast<std::uint32_t>(i);
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = static_cast<std::uint32_t>((5 * i + 1) % 16);
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = static_cast<std::uint32_t>((3 * i + 5) % 16);
            } else {
                f = c ^ (b | ~d);
                g = static_cast<std::uint32_t>((7 * i) % 16);
            }
            const std::uint32_t temp = d;
            d = c;
            c = b;
            b = b + rotl32(a + f + k[i] + m[g], s[i]);
            a = temp;
        }
        a0 += a;
        b0 += b;
        c0 += c;
        d0 += d;
    }
    std::vector<unsigned char> out(16);
    const std::uint32_t words[4] = {a0, b0, c0, d0};
    for (int i = 0; i < 4; ++i) {
        out[i * 4] = static_cast<unsigned char>(words[i]);
        out[i * 4 + 1] = static_cast<unsigned char>(words[i] >> 8);
        out[i * 4 + 2] = static_cast<unsigned char>(words[i] >> 16);
        out[i * 4 + 3] = static_cast<unsigned char>(words[i] >> 24);
    }
    return out;
}

constexpr DWORD kCalgMd5 = 0x00008003;
constexpr DWORD kCalgSha1 = 0x00008004;

struct CryptHash {
    DWORD algorithm = kCalgSha1;
    std::vector<unsigned char> data;
};

extern "C" BOOL WINAPI CryptAcquireContextA(HANDLE* context, const char*, const char*, DWORD,
                                            DWORD) {
    if (context == nullptr) {
        return kFalse;
    }
    *context = new unsigned char(0);
    return kTrue;
}
extern "C" BOOL WINAPI CryptReleaseContext(HANDLE context, DWORD) {
    delete static_cast<unsigned char*>(context);
    return kTrue;
}
extern "C" BOOL WINAPI CryptCreateHash(HANDLE, DWORD algorithm, HANDLE, DWORD, HANDLE* hash) {
    if (hash == nullptr) {
        return kFalse;
    }
    auto* object = new CryptHash();
    object->algorithm = algorithm;
    *hash = object;
    return kTrue;
}
extern "C" BOOL WINAPI CryptDestroyHash(HANDLE hash) {
    delete static_cast<CryptHash*>(hash);
    return kTrue;
}
extern "C" BOOL WINAPI CryptHashData(HANDLE hash, const unsigned char* data, DWORD length,
                                     DWORD) {
    if (hash == nullptr) {
        return kFalse;
    }
    auto* object = static_cast<CryptHash*>(hash);
    if (data != nullptr && length > 0) {
        object->data.insert(object->data.end(), data, data + length);
    }
    return kTrue;
}
extern "C" BOOL WINAPI CryptGetHashParam(HANDLE hash, DWORD parameter, unsigned char* data,
                                         DWORD* dataLength, DWORD) {
    if (hash == nullptr || dataLength == nullptr) {
        return kFalse;
    }
    auto* object = static_cast<CryptHash*>(hash);
    if (parameter == 1) { // HP_ALGID
        if (data != nullptr && *dataLength >= sizeof(DWORD)) {
            std::memcpy(data, &object->algorithm, sizeof(DWORD));
        }
        *dataLength = sizeof(DWORD);
        return kTrue;
    }
    if (parameter == 2) { // HP_HASHVAL
        const std::vector<unsigned char> digest =
            object->algorithm == kCalgMd5 ? md5Digest(object->data) : sha1Digest(object->data);
        if (data == nullptr) {
            *dataLength = static_cast<DWORD>(digest.size());
            return kTrue;
        }
        if (*dataLength < digest.size()) {
            *dataLength = static_cast<DWORD>(digest.size());
            return kFalse;
        }
        std::memcpy(data, digest.data(), digest.size());
        *dataLength = static_cast<DWORD>(digest.size());
        return kTrue;
    }
    *dataLength = 0;
    return kTrue;
}

struct CryptKey {
    int dummy = 0;
};

extern "C" BOOL WINAPI CryptImportKey(HANDLE, const unsigned char*, DWORD, HANDLE, DWORD,
                                      HANDLE* key) {
    if (key == nullptr) {
        return kFalse;
    }
    *key = new CryptKey();
    return kTrue;
}
extern "C" BOOL WINAPI CryptDestroyKey(HANDLE key) {
    delete static_cast<CryptKey*>(key);
    return kTrue;
}
extern "C" BOOL WINAPI CryptVerifySignatureA(HANDLE, const unsigned char*, DWORD, HANDLE,
                                             const char*, DWORD) {
    return kTrue;
}
extern "C" BOOL WINAPI CryptVerifySignatureW(HANDLE, const unsigned char*, DWORD, HANDLE,
                                             const std::uint16_t*, DWORD) {
    return kTrue;
}

// --- security tokens / SIDs ---------------------------------------------------

extern "C" void __attribute__((stdcall)) SetLastError(std::uint32_t error);

struct SidObject {
    std::uint8_t revision = 1;
    std::uint8_t subAuthorityCount = 0;
    std::uint8_t identifierAuthority[6]{};
    std::uint32_t subAuthority[8]{};
};

SidObject makeBuiltinSid(std::uint32_t subAuthority) {
    SidObject sid;
    sid.revision = 1;
    sid.subAuthorityCount = 2;
    sid.identifierAuthority[5] = 5; // SECURITY_NT_AUTHORITY
    sid.subAuthority[0] = 32;       // SECURITY_BUILTIN_DOMAIN_RID
    sid.subAuthority[1] = subAuthority;
    return sid;
}

SidObject makeUserSid() {
    SidObject sid;
    sid.revision = 1;
    sid.subAuthorityCount = 5;
    sid.identifierAuthority[5] = 5; // SECURITY_NT_AUTHORITY
    sid.subAuthority[0] = 21;
    sid.subAuthority[1] = 0x12345678u;
    sid.subAuthority[2] = 0x9ABCDEF0u;
    sid.subAuthority[3] = 0x11223344u;
    sid.subAuthority[4] = 1000;
    return sid;
}

std::size_t sidSize(const SidObject& sid) {
    return 8 + static_cast<std::size_t>(sid.subAuthorityCount) * 4;
}

extern "C" BOOL WINAPI OpenThreadToken(HANDLE, DWORD, BOOL, HANDLE* token) {
    // Normal threads are not impersonating; callers fall back to OpenProcessToken.
    if (token != nullptr) *token = nullptr;
    SetLastError(1008); // ERROR_NO_TOKEN
    return kFalse;
}

extern "C" BOOL WINAPI OpenProcessToken(HANDLE, DWORD, HANDLE* token) {
    if (token == nullptr) {
        SetLastError(kInvalidParameter);
        return kFalse;
    }
    static int fakeToken = 1;
    *token = &fakeToken;
    return kTrue;
}

extern "C" BOOL WINAPI GetTokenInformation(HANDLE, DWORD infoClass, void* buffer, DWORD length,
                                           DWORD* returnLength) {
    const auto writeInfo = [&](const void* data, std::size_t size) -> BOOL {
        if (returnLength != nullptr) *returnLength = static_cast<DWORD>(size);
        if (buffer == nullptr || length < size) {
            SetLastError(122); // ERROR_INSUFFICIENT_BUFFER
            return kFalse;
        }
        std::memcpy(buffer, data, size);
        return kTrue;
    };
    switch (infoClass) {
    case 1: { // TokenUser
        SidObject sid = makeUserSid();
        const std::size_t total = 4 + 4 + sidSize(sid);
        std::vector<std::uint8_t> data(total);
        void* sidPtr = data.data() + 8;
        std::memcpy(data.data(), &sidPtr, sizeof(sidPtr));
        const DWORD attrs = 0;
        std::memcpy(data.data() + 4, &attrs, sizeof(attrs));
        std::memcpy(data.data() + 8, &sid, sidSize(sid));
        return writeInfo(data.data(), data.size());
    }
    case 2: { // TokenGroups
        SidObject users = makeBuiltinSid(545); // BUILTIN\\Users
        const std::size_t total = 4 + 8 + sidSize(users);
        std::vector<std::uint8_t> data(total);
        const DWORD groupCount = 1;
        std::memcpy(data.data(), &groupCount, 4);
        void* sidPtr = data.data() + 12;
        std::memcpy(data.data() + 4, &sidPtr, sizeof(sidPtr));
        const DWORD attrs = 0x00000007; // mandatory | enabled by default | enabled
        std::memcpy(data.data() + 8, &attrs, sizeof(attrs));
        std::memcpy(data.data() + 12, &users, sidSize(users));
        return writeInfo(data.data(), data.size());
    }
    case 18: { // TokenElevationType
        const DWORD value = 1; // TokenElevationTypeDefault
        return writeInfo(&value, sizeof(value));
    }
    case 20: { // TokenElevation
        const DWORD value = 0; // not elevated
        return writeInfo(&value, sizeof(value));
    }
    case 25: { // TokenIntegrityLevel
        SidObject sid{};
        sid.revision = 1;
        sid.subAuthorityCount = 1;
        sid.identifierAuthority[5] = 16; // SECURITY_MANDATORY_LABEL_AUTHORITY
        sid.subAuthority[0] = 8192;      // Medium integrity
        const std::size_t total = 8 + sidSize(sid);
        std::vector<std::uint8_t> data(total);
        void* sidPtr = data.data() + 8;
        std::memcpy(data.data(), &sidPtr, sizeof(sidPtr));
        const DWORD attrs = 0x20; // SE_GROUP_INTEGRITY
        std::memcpy(data.data() + 4, &attrs, sizeof(attrs));
        std::memcpy(data.data() + 8, &sid, sidSize(sid));
        return writeInfo(data.data(), data.size());
    }
    default:
        if (returnLength != nullptr) *returnLength = 0;
        SetLastError(kInvalidParameter);
        return kFalse;
    }
}

extern "C" BOOL WINAPI AllocateAndInitializeSid(const void* authority, std::uint8_t subAuthorityCount,
                                                DWORD sub0, DWORD sub1, DWORD sub2, DWORD sub3,
                                                DWORD sub4, DWORD sub5, DWORD sub6, DWORD sub7,
                                                SidObject** sidOut) {
    if (authority == nullptr || sidOut == nullptr || subAuthorityCount > 8) {
        if (sidOut != nullptr) *sidOut = nullptr;
        SetLastError(kInvalidParameter);
        return kFalse;
    }
    auto* sid = new SidObject();
    sid->revision = 1;
    sid->subAuthorityCount = subAuthorityCount;
    std::memcpy(sid->identifierAuthority, authority, 6);
    const DWORD subs[8] = {sub0, sub1, sub2, sub3, sub4, sub5, sub6, sub7};
    for (std::uint8_t i = 0; i < subAuthorityCount; ++i) {
        sid->subAuthority[i] = subs[i];
    }
    *sidOut = sid;
    return kTrue;
}

extern "C" void* WINAPI FreeSid(SidObject* sid) {
    delete sid;
    return nullptr;
}

extern "C" BOOL WINAPI EqualSid(const SidObject* a, const SidObject* b) {
    if (a == nullptr || b == nullptr) return kFalse;
    return (a->revision == b->revision && a->subAuthorityCount == b->subAuthorityCount &&
            std::memcmp(a->identifierAuthority, b->identifierAuthority, 6) == 0 &&
            std::memcmp(a->subAuthority, b->subAuthority,
                        static_cast<std::size_t>(a->subAuthorityCount) * 4) == 0)
               ? kTrue
               : kFalse;
}

extern "C" DWORD WINAPI GetLengthSid(const SidObject* sid) {
    return sid == nullptr ? 0 : static_cast<DWORD>(sidSize(*sid));
}

extern "C" BOOL WINAPI IsValidSid(const SidObject* sid) {
    return sid != nullptr && sid->revision == 1 && sid->subAuthorityCount <= 8 ? kTrue : kFalse;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void seedInstallRegistry(const std::string& exeDir) {
    // Basic Windows 7 identity values exposed through the registry.
    {
        const std::string winKey =
            "HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
        std::lock_guard lock(g_mu);
        ensureKeyExists(winKey);
        auto& values = g_values[lower(winKey)];
        const auto setString = [&](const std::string& name, const std::string& text) {
            RegValue value;
            value.type = 1; // REG_SZ
            value.data.assign(text.begin(), text.end());
            value.data.push_back(0);
            values[lower(name)] = std::move(value);
        };
        setString("ProductName", "Windows 7 Professional");
        setString("EditionID", "Professional");
        setString("CurrentVersion", "6.1");
        setString("CurrentBuild", "7601");
        setString("CurrentBuildNumber", "7601");
        setString("CSDVersion", "Service Pack 1");
        setString("SystemRoot", "C:\\Windows");
        setString("InstallDir", "C:\\Windows");
        setString("ProgramFilesDir", "C:\\Program Files");
        setString("CommonFilesDir", "C:\\Program Files\\Common Files");
        setString("BuildLab", "7601.win7sp1_gdr.110622-1506");
        setString("PathName", "C:\\Windows");
        setString("SystemDirectory", "C:\\Windows\\System32");
        setString("RegisteredOwner", "User");
        setString("RegisteredOrganization", "");
        setString("ProductId", "00371-000-0000000-00000");
    }

    std::lock_guard lock(g_mu);
    const auto seedGame = [&](const std::string& key, const std::string& launcherName) {
        ensureKeyExists(key);
        auto& values = g_values[lower(key)];
        const auto setString = [&](const std::string& name, const std::string& text) {
            RegValue value;
            value.type = 1; // REG_SZ
            value.data.assign(text.begin(), text.end());
            value.data.push_back(0);
            values[lower(name)] = std::move(value);
        };
        setString("InstallFolder", exeDir);
        setString(launcherName, exeDir + "/" + launcherName);
        setString("InstallLang", "english");
    };
    seedGame("HKEY_LOCAL_MACHINE\\SOFTWARE\\Rockstar Games\\Grand Theft Auto IV",
             "LaunchGTAIV.exe");
    seedGame("HKEY_LOCAL_MACHINE\\SOFTWARE\\Rockstar Games\\EFLC", "LaunchEFLC.exe");
}

void* resolveAdvapi32(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"CryptAcquireContextA", fnPtr(&CryptAcquireContextA)},
        {"CryptCreateHash", fnPtr(&CryptCreateHash)},
        {"CryptDestroyHash", fnPtr(&CryptDestroyHash)},
        {"CryptGetHashParam", fnPtr(&CryptGetHashParam)},
        {"CryptHashData", fnPtr(&CryptHashData)},
        {"CryptImportKey", fnPtr(&CryptImportKey)},
        {"CryptDestroyKey", fnPtr(&CryptDestroyKey)},
        {"CryptVerifySignatureA", fnPtr(&CryptVerifySignatureA)},
        {"CryptVerifySignatureW", fnPtr(&CryptVerifySignatureW)},
        {"CryptReleaseContext", fnPtr(&CryptReleaseContext)},
        {"RegCloseKey", fnPtr(&RegCloseKey)},
        {"RegCreateKeyExA", fnPtr(&RegCreateKeyExA)},
        {"RegDeleteValueA", fnPtr(&RegDeleteValueA)},
        {"RegEnumKeyA", fnPtr(&RegEnumKeyA)},
        {"RegOpenKeyA", fnPtr(&RegOpenKeyA)},
        {"RegOpenKeyExA", fnPtr(&RegOpenKeyExA)},
        {"RegQueryValueExA", fnPtr(&RegQueryValueExA)},
        {"RegSetValueExA", fnPtr(&RegSetValueExA)},
        {"OpenThreadToken", fnPtr(&OpenThreadToken)},
        {"OpenProcessToken", fnPtr(&OpenProcessToken)},
        {"GetTokenInformation", fnPtr(&GetTokenInformation)},
        {"AllocateAndInitializeSid", fnPtr(&AllocateAndInitializeSid)},
        {"FreeSid", fnPtr(&FreeSid)},
        {"EqualSid", fnPtr(&EqualSid)},
        {"GetLengthSid", fnPtr(&GetLengthSid)},
        {"IsValidSid", fnPtr(&IsValidSid)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
