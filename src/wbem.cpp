#include "linvx/win32.hpp"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/utsname.h>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using HRESULT = std::int32_t;
using ULONG = std::uint32_t;
using LONG = std::int32_t;
using BSTR = std::uint16_t*;
using OLECHAR = std::uint16_t;

constexpr HRESULT kOk = 0;
constexpr HRESULT kFalseResult = 1; // S_FALSE
constexpr HRESULT kInvalidArg = static_cast<HRESULT>(0x80070057u);
constexpr HRESULT kPointer = static_cast<HRESULT>(0x80004003u);
constexpr HRESULT kNoInterface = static_cast<HRESULT>(0x80004002u);
constexpr HRESULT kNotImpl = static_cast<HRESULT>(0x80004001u);

constexpr std::uint32_t kMagic = 0x4c564257u; // "LVBW"

enum class WmiClass : int {
    None = 0,
    OperatingSystem = 1,
    Processor = 2,
};

struct FakeWbemObject {
    // COM object layout: the vtable pointer must be the first field, since
    // title code calls methods through `*(void***)object`.
    void** vtable = nullptr;
    std::uint32_t magic = kMagic;
    int refCount = 1;
    WmiClass cls = WmiClass::None;
    bool consumed = false;
};

ULONG WINAPI wmiAddRef(FakeWbemObject* self) {
    if (self == nullptr) return 0;
    return static_cast<ULONG>(++self->refCount);
}

ULONG WINAPI wmiRelease(FakeWbemObject* self) {
    if (self == nullptr) return 0;
    --self->refCount;
    // These short-lived COM objects are intentionally kept alive for the
    // process lifetime; the game only creates a handful during system-info
    // initialization.
    return self->refCount > 0 ? static_cast<ULONG>(self->refCount) : 0;
}

HRESULT WINAPI wmiQueryInterface(FakeWbemObject* self, const void*, void** out) {
    if (out == nullptr) return kPointer;
    *out = self;
    if (self != nullptr) ++self->refCount;
    return kOk;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

std::string trim(std::string text) {
    std::size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::string stripQuotes(std::string text) {
    if (text.size() >= 2 &&
        ((text.front() == '"' && text.back() == '"') ||
         (text.front() == '\'' && text.back() == '\''))) {
        return text.substr(1, text.size() - 2);
    }
    return text;
}

std::string hostOsName() {
    static const std::string value = [] {
        std::ifstream file("/etc/os-release");
        std::string line;
        std::string fallback;
        while (std::getline(file, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = trim(line.substr(0, eq));
            std::string val = stripQuotes(trim(line.substr(eq + 1)));
            if (key == "PRETTY_NAME" && !val.empty()) return val;
            if (key == "NAME" && fallback.empty() && !val.empty()) fallback = val;
        }
        if (!fallback.empty()) return fallback;
        return std::string("Linux");
    }();
    return value;
}

std::string hostKernelVersion() {
    static const std::string value = [] {
        struct utsname name {};
        if (::uname(&name) == 0 && name.release[0] != '\0') {
            return std::string(name.release);
        }
        return std::string();
    }();
    return value;
}

std::string hostCpuName() {
    static const std::string value = [] {
        std::ifstream file("/proc/cpuinfo");
        std::string line;
        while (std::getline(file, line)) {
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string key = trim(line.substr(0, colon));
            if (key == "model name") {
                const std::string val = trim(line.substr(colon + 1));
                if (!val.empty()) return val;
            }
        }
        return std::string("Unknown x86 CPU");
    }();
    return value;
}

std::u16string utf8ToUtf16(const std::string& text) {
    std::u16string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char16_t>(c));
            ++i;
        } else if ((c & 0xe0) == 0xc0 && i + 1 < text.size()) {
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            out.push_back(static_cast<char16_t>(((c & 0x1f) << 6) | (c1 & 0x3f)));
            i += 2;
        } else if ((c & 0xf0) == 0xe0 && i + 2 < text.size()) {
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(text[i + 2]);
            out.push_back(static_cast<char16_t>(((c & 0x0f) << 12) | ((c1 & 0x3f) << 6) |
                                                (c2 & 0x3f)));
            i += 3;
        } else if ((c & 0xf8) == 0xf0 && i + 3 < text.size()) {
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(text[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(text[i + 3]);
            const std::uint32_t cp = ((c & 0x07) << 18) | ((c1 & 0x3f) << 12) |
                                     ((c2 & 0x3f) << 6) | (c3 & 0x3f);
            if (cp >= 0x10000u && cp <= 0x10ffffu) {
                const std::uint32_t v = cp - 0x10000u;
                out.push_back(static_cast<char16_t>(0xd800u | (v >> 10)));
                out.push_back(static_cast<char16_t>(0xdc00u | (v & 0x3ffu)));
            } else {
                out.push_back(u'?');
            }
            i += 4;
        } else {
            out.push_back(u'?');
            ++i;
        }
    }
    return out;
}

BSTR makeBstr(const std::u16string& text) {
    const std::size_t bytes = text.size() * sizeof(OLECHAR);
    auto* base = static_cast<std::uint8_t*>(std::malloc(4 + bytes + sizeof(OLECHAR)));
    if (base == nullptr) return nullptr;
    const std::uint32_t length = static_cast<std::uint32_t>(bytes);
    std::memcpy(base, &length, sizeof(length));
    auto* data = reinterpret_cast<OLECHAR*>(base + 4);
    if (!text.empty()) {
        std::memcpy(data, text.data(), bytes);
    }
    data[text.size()] = 0;
    return data;
}

bool wideEqualsAscii(const OLECHAR* text, const char* ascii) {
    if (text == nullptr || ascii == nullptr) return false;
    std::size_t i = 0;
    for (; ascii[i] != '\0'; ++i) {
        OLECHAR c = text[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<OLECHAR>(c - 'A' + 'a');
        char a = ascii[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (c != static_cast<unsigned char>(a)) return false;
    }
    return text[i] == 0;
}

bool wideContainsAscii(const OLECHAR* text, const char* needle) {
    if (text == nullptr || needle == nullptr) return false;
    const std::size_t n = std::strlen(needle);
    if (n == 0) return true;
    for (std::size_t i = 0; text[i] != 0; ++i) {
        std::size_t j = 0;
        for (; j < n; ++j) {
            OLECHAR c = text[i + j];
            if (c == 0) break;
            if (c >= 'A' && c <= 'Z') c = static_cast<OLECHAR>(c - 'A' + 'a');
            char a = needle[j];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
            if (c != static_cast<unsigned char>(a)) break;
        }
        if (j == n) return true;
    }
    return false;
}

WmiClass classifyFilter(const OLECHAR* filter) {
    if (wideContainsAscii(filter, "Win32_OperatingSystem")) return WmiClass::OperatingSystem;
    if (wideContainsAscii(filter, "Win32_Processor")) return WmiClass::Processor;
    return WmiClass::None;
}

FakeWbemObject* makeWbemObject(void** vtable, WmiClass cls) {
    auto* object = new FakeWbemObject();
    object->vtable = vtable;
    object->cls = cls;
    return object;
}

void** enumVtable();
void** objectVtable();
FakeWbemObject* makeObjectForClass(WmiClass cls);

// --- IEnumWbemClassObject -----------------------------------------------------

HRESULT WINAPI wmiEnumReset(FakeWbemObject* self) {
    if (self == nullptr) return kInvalidArg;
    self->consumed = false;
    return kOk;
}

HRESULT WINAPI wmiEnumNext(FakeWbemObject* self, LONG, ULONG count,
                           FakeWbemObject** objects, ULONG* returned) {
    if (self == nullptr || returned == nullptr) return kInvalidArg;
    *returned = 0;
    if (count == 0) return kOk;
    if (self->cls == WmiClass::None || self->consumed) {
        return kFalseResult;
    }
    ULONG produced = 0;
    while (produced < count && !self->consumed) {
        if (objects != nullptr) {
            objects[produced] = makeObjectForClass(self->cls);
        }
        ++produced;
        self->consumed = true;
    }
    *returned = produced;
    return produced == count ? kOk : kFalseResult;
}

// Reset/Clone/Skip are not needed by GTA IV but keep the vtable well-formed.
HRESULT WINAPI wmiEnumClone(FakeWbemObject* self, FakeWbemObject** out) {
    if (out == nullptr) return kPointer;
    *out = makeWbemObject(enumVtable(), self != nullptr ? self->cls : WmiClass::None);
    if (self != nullptr && out != nullptr) (*out)->consumed = self->consumed;
    return kOk;
}

HRESULT WINAPI wmiEnumSkip(FakeWbemObject* self, ULONG count) {
    if (self == nullptr) return kInvalidArg;
    if (count == 0) return kOk;
    self->consumed = true;
    return kFalseResult;
}

// --- IWbemClassObject ---------------------------------------------------------

HRESULT WINAPI wmiObjectGetQualifierSet(FakeWbemObject*, void** out) {
    if (out != nullptr) *out = nullptr;
    return kNotImpl;
}

HRESULT WINAPI wmiObjectGet(FakeWbemObject* self, const OLECHAR* name, LONG, void* variant,
                            LONG* type, LONG* flavor) {
    if (self == nullptr || name == nullptr || variant == nullptr) return kInvalidArg;
    if (type != nullptr) *type = 8; // CIM_STRING
    if (flavor != nullptr) *flavor = 0;
    std::memset(variant, 0, 16);
    std::u16string value;
    if (self->cls == WmiClass::OperatingSystem) {
        if (wideEqualsAscii(name, "Caption")) {
            value = utf8ToUtf16(hostOsName());
        } else if (wideEqualsAscii(name, "CSDVersion")) {
            const std::string kernel = hostKernelVersion();
            value = utf8ToUtf16(kernel.empty() ? "Rolling" : "Kernel " + kernel);
        } else {
            return static_cast<HRESULT>(0x80041002u); // WBEM_E_NOT_FOUND
        }
    } else if (self->cls == WmiClass::Processor) {
        if (wideEqualsAscii(name, "Name")) {
            value = utf8ToUtf16(hostCpuName());
        } else if (wideEqualsAscii(name, "Description")) {
            value = utf8ToUtf16(hostCpuName());
        } else {
            return static_cast<HRESULT>(0x80041002u);
        }
    } else {
        return static_cast<HRESULT>(0x80041002u);
    }
    BSTR text = makeBstr(value);
    if (text == nullptr) return static_cast<HRESULT>(0x8007000eu);
    *reinterpret_cast<OLECHAR**>(static_cast<std::uint8_t*>(variant) + 8) = text;
    *reinterpret_cast<std::uint16_t*>(variant) = 8; // VT_BSTR
    return kOk;
}

FakeWbemObject* makeObjectForClass(WmiClass cls) {
    return makeWbemObject(objectVtable(), cls);
}
void** enumVtable() {
    static void** table = [] {
        auto* t = new void*[8]();
        t[0] = fnPtr(&wmiQueryInterface);
        t[1] = fnPtr(&wmiAddRef);
        t[2] = fnPtr(&wmiRelease);
        t[3] = fnPtr(&wmiEnumReset);
        t[4] = fnPtr(&wmiEnumNext);
        t[6] = fnPtr(&wmiEnumClone);
        t[7] = fnPtr(&wmiEnumSkip);
        return t;
    }();
    return table;
}

void** objectVtable() {
    static void** table = [] {
        auto* t = new void*[12]();
        t[0] = fnPtr(&wmiQueryInterface);
        t[1] = fnPtr(&wmiAddRef);
        t[2] = fnPtr(&wmiRelease);
        t[3] = fnPtr(&wmiObjectGetQualifierSet);
        t[4] = fnPtr(&wmiObjectGet);
        return t;
    }();
    return table;
}

// --- IWbemServices ------------------------------------------------------------

HRESULT WINAPI wmiServicesCreateInstanceEnum(FakeWbemObject*, const OLECHAR* filter, LONG, void*,
                                             FakeWbemObject** out) {
    if (out == nullptr) return kPointer;
    *out = makeWbemObject(enumVtable(), classifyFilter(filter));
    return kOk;
}

HRESULT WINAPI wmiServicesExecQuery(FakeWbemObject*, const OLECHAR*, const OLECHAR* query, LONG,
                                    void*, FakeWbemObject** out) {
    if (out == nullptr) return kPointer;
    *out = makeWbemObject(enumVtable(), classifyFilter(query));
    return kOk;
}

void** servicesVtable() {
    static void** table = [] {
        auto* t = new void*[26]();
        t[0] = fnPtr(&wmiQueryInterface);
        t[1] = fnPtr(&wmiAddRef);
        t[2] = fnPtr(&wmiRelease);
        for (int i = 3; i < 26; ++i) t[i] = nullptr;
        t[18] = fnPtr(&wmiServicesCreateInstanceEnum);
        t[20] = fnPtr(&wmiServicesExecQuery);
        return t;
    }();
    return table;
}

// --- IWbemLocator -------------------------------------------------------------

HRESULT WINAPI wmiLocatorConnectServer(FakeWbemObject*, const OLECHAR*, const OLECHAR*,
                                       const OLECHAR*, const OLECHAR*, LONG, const OLECHAR*, void*,
                                       FakeWbemObject** out) {
    if (out == nullptr) return kPointer;
    *out = makeWbemObject(servicesVtable(), WmiClass::None);
    return kOk;
}

void** locatorVtable() {
    static void** table = [] {
        auto* t = new void*[4]();
        t[0] = fnPtr(&wmiQueryInterface);
        t[1] = fnPtr(&wmiAddRef);
        t[2] = fnPtr(&wmiRelease);
        t[3] = fnPtr(&wmiLocatorConnectServer);
        return t;
    }();
    return table;
}

bool guidEquals(const void* a, const unsigned char (&b)[16]) {
    return a != nullptr && std::memcmp(a, b, 16) == 0;
}

} // namespace

void* createWbemInstance(const void* clsid, const void* iid) {
    static constexpr unsigned char kClsidWbemLocator[16] = {
        0x11, 0xf8, 0x90, 0x45, 0x3a, 0x1d, 0xd0, 0x11,
        0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24,
    };
    static constexpr unsigned char kIidWbemLocator[16] = {
        0x87, 0xa6, 0x12, 0xdc, 0x7f, 0x73, 0xcf, 0x11,
        0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24,
    };
    if (!guidEquals(clsid, kClsidWbemLocator) || !guidEquals(iid, kIidWbemLocator)) {
        return nullptr;
    }
    return makeWbemObject(locatorVtable(), WmiClass::None);
}

} // namespace linvx::win32
