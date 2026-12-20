#include "linvx/win32.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using HRESULT = std::int32_t;
using BOOL = int;
using DWORD = std::uint32_t;
using ULONG = std::uint32_t;
using UINT = std::uint32_t;
using LONG = std::int32_t;
using VARTYPE = std::uint16_t;
using OLECHAR = std::uint16_t;
using BSTR = OLECHAR*;
using VARIANTARG = std::uint8_t;

constexpr HRESULT kOk = 0;
constexpr HRESULT kInvalidArg = static_cast<HRESULT>(0x80070057u);
constexpr HRESULT kOutOfMemory = static_cast<HRESULT>(0x8007000eu);

constexpr VARTYPE kVT_EMPTY = 0;
constexpr VARTYPE kVT_NULL = 1;
constexpr VARTYPE kVT_I2 = 2;
constexpr VARTYPE kVT_I4 = 3;
constexpr VARTYPE kVT_R4 = 4;
constexpr VARTYPE kVT_R8 = 5;
constexpr VARTYPE kVT_CY = 6;
constexpr VARTYPE kVT_DATE = 7;
constexpr VARTYPE kVT_BSTR = 8;
constexpr VARTYPE kVT_DISPATCH = 9;
constexpr VARTYPE kVT_ERROR = 10;
constexpr VARTYPE kVT_BOOL = 11;
constexpr VARTYPE kVT_VARIANT = 12;
constexpr VARTYPE kVT_UNKNOWN = 13;
constexpr VARTYPE kVT_DECIMAL = 14;
constexpr VARTYPE kVT_I1 = 16;
constexpr VARTYPE kVT_UI1 = 17;
constexpr VARTYPE kVT_UI2 = 18;
constexpr VARTYPE kVT_UI4 = 19;
constexpr VARTYPE kVT_I8 = 20;
constexpr VARTYPE kVT_UI8 = 21;
constexpr VARTYPE kVT_INT = 22;
constexpr VARTYPE kVT_UINT = 23;
constexpr VARTYPE kVT_INT_PTR = 37;
constexpr VARTYPE kVT_UINT_PTR = 38;
constexpr VARTYPE kVT_ARRAY = 0x2000;
constexpr VARTYPE kVT_BYREF = 0x4000;

constexpr std::size_t kVariantSize = 16;

struct SafeArrayHeader {
    std::uint32_t magic = 0x4c564153u; // "LVSA"
    VARTYPE vartype = 0;
    std::uint16_t reserved = 0;
    std::uint32_t elementSize = 0;
    std::uint32_t dataSize = 0;
};

struct SafeArrayBound32 {
    ULONG cElements = 0;
    LONG lLbound = 0;
};

struct SafeArray32 {
    std::uint16_t cDims = 0;
    std::uint16_t fFeatures = 0;
    ULONG cbElements = 0;
    ULONG cLocks = 0;
    void* pvData = nullptr;
    SafeArrayBound32 rgsabound[1]{};
};

static_assert(sizeof(SafeArrayBound32) == 8);
static_assert(sizeof(SafeArray32) == 24);

constexpr std::uint16_t kFadfHaveVartype = 0x0080;
constexpr std::uint16_t kFadfBstr = 0x0100;
constexpr std::uint16_t kFadfUnknown = 0x0200;
constexpr std::uint16_t kFadfDispatch = 0x0400;
constexpr std::uint16_t kFadfVariant = 0x0800;

std::uint32_t elementSizeForVartype(VARTYPE vartype) {
    switch (vartype) {
    case kVT_I1:
    case kVT_UI1:
        return 1;
    case kVT_I2:
    case kVT_UI2:
    case kVT_BOOL:
        return 2;
    case kVT_I4:
    case kVT_UI4:
    case kVT_R4:
    case kVT_ERROR:
    case kVT_INT:
    case kVT_UINT:
    case kVT_BSTR:
    case kVT_DISPATCH:
    case kVT_UNKNOWN:
    case kVT_INT_PTR:
    case kVT_UINT_PTR:
        return 4;
    case kVT_I8:
    case kVT_UI8:
    case kVT_R8:
    case kVT_CY:
    case kVT_DATE:
        return 8;
    case kVT_DECIMAL:
    case kVT_VARIANT:
        return 16;
    default:
        return 0;
    }
}

std::uint16_t featuresForVartype(VARTYPE vartype) {
    std::uint16_t features = kFadfHaveVartype;
    if (vartype == kVT_BSTR) features |= kFadfBstr;
    if (vartype == kVT_UNKNOWN) features |= kFadfUnknown;
    if (vartype == kVT_DISPATCH) features |= kFadfDispatch;
    if (vartype == kVT_VARIANT) features |= kFadfVariant;
    return features;
}

SafeArrayHeader* headerOf(SafeArray32* array) {
    if (array == nullptr) return nullptr;
    auto* base = reinterpret_cast<std::uint8_t*>(array) - sizeof(SafeArrayHeader);
    auto* header = reinterpret_cast<SafeArrayHeader*>(base);
    return header->magic == 0x4c564153u ? header : nullptr;
}

void releaseTitleObject(void* object) {
    if (object == nullptr) return;
    auto** vtable = *reinterpret_cast<void***>(object);
    if (vtable == nullptr || vtable[2] == nullptr) return;
    if (currentTeb() == nullptr) return;
    const std::uint32_t args[1] = {
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(object))};
    (void)callTitleStdcall(vtable[2], args, 1);
    (void)vtable;
}

void addRefTitleObject(void* object) {
    if (object == nullptr) return;
    auto** vtable = *reinterpret_cast<void***>(object);
    if (vtable == nullptr || vtable[1] == nullptr) return;
    if (currentTeb() == nullptr) return;
    const std::uint32_t args[1] = {
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(object))};
    (void)callTitleStdcall(vtable[1], args, 1);
}

BSTR allocBstrBytes(const OLECHAR* source, std::uint32_t charCount) {
    if (charCount > (std::numeric_limits<std::uint32_t>::max() - 8u) / 2u) {
        return nullptr;
    }
    const std::size_t byteCount = static_cast<std::size_t>(charCount) * sizeof(OLECHAR);
    auto* base = static_cast<std::uint8_t*>(std::malloc(4u + byteCount + sizeof(OLECHAR)));
    if (base == nullptr) return nullptr;
    const std::uint32_t stored = static_cast<std::uint32_t>(byteCount);
    std::memcpy(base, &stored, sizeof(stored));
    auto* data = reinterpret_cast<OLECHAR*>(base + 4);
    if (source != nullptr && charCount != 0) {
        std::memcpy(data, source, byteCount);
    } else if (charCount != 0) {
        std::memset(data, 0, byteCount);
    }
    data[charCount] = 0;
    return data;
}

BSTR allocBstrFromString(const OLECHAR* text) {
    if (text == nullptr) return nullptr;
    std::uint32_t length = 0;
    while (text[length] != 0) {
        ++length;
    }
    return allocBstrBytes(text, length);
}

extern "C" {
extern "C" std::int32_t WINAPI SysStringLen(const OLECHAR*);
extern "C" std::uint32_t WINAPI SysStringByteLen(const OLECHAR*);
extern "C" BSTR WINAPI SysAllocString(const OLECHAR*);
extern "C" BSTR WINAPI SysAllocStringLen(const OLECHAR*, UINT);
extern "C" BSTR WINAPI SysAllocStringByteLen(const char*, UINT);
extern "C" void WINAPI SysFreeString(BSTR);
extern "C" BOOL WINAPI SysReAllocString(BSTR*, const OLECHAR*);
extern "C" BOOL WINAPI SysReAllocStringLen(BSTR*, const OLECHAR*, UINT);
extern "C" void WINAPI VariantInit(VARIANTARG*);
extern "C" HRESULT WINAPI VariantClear(VARIANTARG*);
extern "C" HRESULT WINAPI VariantCopy(VARIANTARG*, const VARIANTARG*);
extern "C" SafeArray32* WINAPI SafeArrayCreateVector(VARTYPE, LONG, ULONG);
extern "C" HRESULT WINAPI SafeArrayAccessData(SafeArray32*, void**);
extern "C" HRESULT WINAPI SafeArrayUnaccessData(SafeArray32*);
extern "C" HRESULT WINAPI SafeArrayCopy(SafeArray32*, SafeArray32**);
extern "C" HRESULT WINAPI SafeArrayGetVartype(SafeArray32*, VARTYPE*);
extern "C" HRESULT WINAPI SafeArrayDestroy(SafeArray32*);
}

void destroySafeArray(SafeArray32* array);
HRESULT variantCopyRaw(const std::uint8_t* source, std::uint8_t* destination);

void clearSafeArrayElements(SafeArray32* array, const SafeArrayHeader* header) {
    if (array == nullptr || header == nullptr || array->pvData == nullptr) return;
    const std::uint32_t count = array->rgsabound[0].cElements;
    auto* data = static_cast<std::uint8_t*>(array->pvData);
    if (header->vartype == kVT_BSTR) {
        for (std::uint32_t i = 0; i < count; ++i) {
            BSTR bstr = nullptr;
            std::memcpy(&bstr, data + static_cast<std::size_t>(i) * sizeof(BSTR), sizeof(bstr));
            if (bstr != nullptr) SysFreeString(bstr);
        }
    } else if (header->vartype == kVT_VARIANT) {
        for (std::uint32_t i = 0; i < count; ++i) {
            VariantClear(data + static_cast<std::size_t>(i) * kVariantSize);
        }
    }
}

void destroySafeArray(SafeArray32* array) {
    if (array == nullptr) return;
    SafeArrayHeader* header = headerOf(array);
    if (header == nullptr) return;
    clearSafeArrayElements(array, header);
    std::free(array->pvData);
    std::free(header);
}

SafeArray32* createSafeArrayVector(VARTYPE vartype, LONG lowerBound, ULONG count) {
    const std::uint32_t elementSize = elementSizeForVartype(vartype);
    if (elementSize == 0) return nullptr;
    if (count != 0 && static_cast<std::uint64_t>(count) * elementSize >
                          static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return nullptr;
    }
    auto* base = static_cast<std::uint8_t*>(
        std::malloc(sizeof(SafeArrayHeader) + sizeof(SafeArray32)));
    if (base == nullptr) return nullptr;
    auto* header = reinterpret_cast<SafeArrayHeader*>(base);
    *header = SafeArrayHeader{};
    header->vartype = vartype;
    header->elementSize = elementSize;
    header->dataSize = count * elementSize;
    auto* array = reinterpret_cast<SafeArray32*>(base + sizeof(SafeArrayHeader));
    *array = SafeArray32{};
    array->cDims = 1;
    array->fFeatures = featuresForVartype(vartype);
    array->cbElements = elementSize;
    array->cLocks = 0;
    array->rgsabound[0].cElements = count;
    array->rgsabound[0].lLbound = lowerBound;
    const std::size_t allocation = header->dataSize == 0 ? 1 : header->dataSize;
    array->pvData = std::calloc(1, allocation);
    if (array->pvData == nullptr) {
        std::free(base);
        return nullptr;
    }
    return array;
}

HRESULT safeArrayCopyImpl(SafeArray32* source, SafeArray32** out) {
    if (source == nullptr || out == nullptr) return kInvalidArg;
    *out = nullptr;
    SafeArrayHeader* header = headerOf(source);
    if (header == nullptr || source->cDims != 1) return kInvalidArg;
    SafeArray32* copy = createSafeArrayVector(header->vartype, source->rgsabound[0].lLbound,
                                              source->rgsabound[0].cElements);
    if (copy == nullptr) return kOutOfMemory;
    const std::uint32_t count = source->rgsabound[0].cElements;
    auto* src = static_cast<const std::uint8_t*>(source->pvData);
    auto* dst = static_cast<std::uint8_t*>(copy->pvData);
    if (header->vartype == kVT_BSTR) {
        for (std::uint32_t i = 0; i < count; ++i) {
            BSTR sourceString = nullptr;
            std::memcpy(&sourceString, src + static_cast<std::size_t>(i) * sizeof(BSTR),
                        sizeof(sourceString));
            BSTR copied = allocBstrFromString(sourceString);
            if (sourceString != nullptr && copied == nullptr) {
                destroySafeArray(copy);
                return kOutOfMemory;
            }
            std::memcpy(dst + static_cast<std::size_t>(i) * sizeof(BSTR), &copied,
                        sizeof(copied));
        }
    } else if (header->vartype == kVT_VARIANT) {
        for (std::uint32_t i = 0; i < count; ++i) {
            const HRESULT hr = variantCopyRaw(
                src + static_cast<std::size_t>(i) * kVariantSize,
                dst + static_cast<std::size_t>(i) * kVariantSize);
            if (hr != kOk) {
                destroySafeArray(copy);
                return hr;
            }
        }
    } else if (header->dataSize != 0) {
        std::memcpy(dst, src, header->dataSize);
    }
    *out = copy;
    return kOk;
}

HRESULT variantCopyRaw(const std::uint8_t* source, std::uint8_t* destination) {
    if (source == nullptr || destination == nullptr) return kInvalidArg;
    VARTYPE vartype = 0;
    std::memcpy(&vartype, source, sizeof(vartype));
    std::memset(destination, 0, kVariantSize);
    if ((vartype & kVT_BYREF) != 0) {
        std::memcpy(destination, source, kVariantSize);
        return kOk;
    }
    if (vartype == kVT_EMPTY || vartype == kVT_NULL) {
        std::memcpy(destination, source, kVariantSize);
        return kOk;
    }
    if (vartype == kVT_BSTR) {
        BSTR text = nullptr;
        std::memcpy(&text, source + 8, sizeof(text));
        BSTR copy = allocBstrFromString(text);
        if (text != nullptr && copy == nullptr) return kOutOfMemory;
        std::memcpy(destination, source, 8);
        std::memcpy(destination + 8, &copy, sizeof(copy));
        return kOk;
    }
    if (vartype == kVT_DISPATCH || vartype == kVT_UNKNOWN) {
        void* object = nullptr;
        std::memcpy(&object, source + 8, sizeof(object));
        addRefTitleObject(object);
        std::memcpy(destination, source, kVariantSize);
        return kOk;
    }
    if ((vartype & kVT_ARRAY) != 0) {
        SafeArray32* array = nullptr;
        std::memcpy(&array, source + 8, sizeof(array));
        SafeArray32* copy = nullptr;
        if (array != nullptr) {
            const HRESULT hr = safeArrayCopyImpl(array, &copy);
            if (hr != kOk) return hr;
        }
        std::memcpy(destination, source, 8);
        std::memcpy(destination + 8, &copy, sizeof(copy));
        return kOk;
    }
    std::memcpy(destination, source, kVariantSize);
    return kOk;
}

// --- BSTR ---------------------------------------------------------------------

std::int32_t WINAPI SysStringLen(const OLECHAR* text) {
    if (text == nullptr) return 0;
    std::uint32_t byteLength = 0;
    std::memcpy(&byteLength, reinterpret_cast<const std::uint8_t*>(text) - 4, sizeof(byteLength));
    return static_cast<std::int32_t>(byteLength / sizeof(OLECHAR));
}

std::uint32_t WINAPI SysStringByteLen(const OLECHAR* text) {
    if (text == nullptr) return 0;
    std::uint32_t byteLength = 0;
    std::memcpy(&byteLength, reinterpret_cast<const std::uint8_t*>(text) - 4, sizeof(byteLength));
    return byteLength;
}

BSTR WINAPI SysAllocString(const OLECHAR* text) { return allocBstrFromString(text); }

BSTR WINAPI SysAllocStringLen(const OLECHAR* text, UINT length) {
    return allocBstrBytes(text, length);
}

BSTR WINAPI SysAllocStringByteLen(const char* text, UINT length) {
    if (length > std::numeric_limits<std::uint32_t>::max() - 6u) return nullptr;
    auto* base = static_cast<std::uint8_t*>(std::malloc(4u + length + sizeof(OLECHAR)));
    if (base == nullptr) return nullptr;
    const std::uint32_t stored = length;
    std::memcpy(base, &stored, sizeof(stored));
    auto* data = reinterpret_cast<std::uint8_t*>(base + 4);
    if (text != nullptr && length != 0) {
        std::memcpy(data, text, length);
    } else if (length != 0) {
        std::memset(data, 0, length);
    }
    data[length] = 0;
    data[length + 1] = 0;
    return reinterpret_cast<BSTR>(data);
}

void WINAPI SysFreeString(BSTR text) {
    if (text == nullptr) return;
    std::free(reinterpret_cast<std::uint8_t*>(text) - 4);
}

BOOL WINAPI SysReAllocString(BSTR* target, const OLECHAR* text) {
    if (target == nullptr) return 0;
    BSTR replacement = SysAllocString(text);
    if (text != nullptr && replacement == nullptr) return 0;
    if (*target != nullptr) SysFreeString(*target);
    *target = replacement;
    return 1;
}

BOOL WINAPI SysReAllocStringLen(BSTR* target, const OLECHAR* text, UINT length) {
    if (target == nullptr) return 0;
    BSTR replacement = SysAllocStringLen(text, length);
    if (replacement == nullptr) return 0;
    if (*target != nullptr) SysFreeString(*target);
    *target = replacement;
    return 1;
}

// --- VARIANT ------------------------------------------------------------------

void WINAPI VariantInit(VARIANTARG* variant) {
    if (variant == nullptr) return;
    std::memset(variant, 0, kVariantSize);
}

HRESULT WINAPI VariantClear(VARIANTARG* variant) {
    if (variant == nullptr) return kInvalidArg;
    auto* bytes = static_cast<std::uint8_t*>(static_cast<void*>(variant));
    VARTYPE vartype = 0;
    std::memcpy(&vartype, bytes, sizeof(vartype));
    if ((vartype & kVT_BYREF) == 0) {
        if (vartype == kVT_BSTR) {
            BSTR text = nullptr;
            std::memcpy(&text, bytes + 8, sizeof(text));
            if (text != nullptr) SysFreeString(text);
        } else if (vartype == kVT_DISPATCH || vartype == kVT_UNKNOWN) {
            void* object = nullptr;
            std::memcpy(&object, bytes + 8, sizeof(object));
            if (object != nullptr) releaseTitleObject(object);
        } else if ((vartype & kVT_ARRAY) != 0) {
            SafeArray32* array = nullptr;
            std::memcpy(&array, bytes + 8, sizeof(array));
            if (array != nullptr) destroySafeArray(array);
        }
    }
    std::memset(variant, 0, kVariantSize);
    return kOk;
}

HRESULT WINAPI VariantCopy(VARIANTARG* destination, const VARIANTARG* source) {
    if (destination == nullptr || source == nullptr) return kInvalidArg;
    if (destination == source) return kOk;
    const HRESULT clear = VariantClear(destination);
    if (clear != kOk) return clear;
    return variantCopyRaw(static_cast<const std::uint8_t*>(static_cast<const void*>(source)),
                          static_cast<std::uint8_t*>(static_cast<void*>(destination)));
}

// --- SAFEARRAY ----------------------------------------------------------------

SafeArray32* WINAPI SafeArrayCreateVector(VARTYPE vartype, LONG lowerBound, ULONG count) {
    return createSafeArrayVector(vartype, lowerBound, count);
}

HRESULT WINAPI SafeArrayAccessData(SafeArray32* array, void** data) {
    if (array == nullptr || data == nullptr) return kInvalidArg;
    if (headerOf(array) == nullptr) return kInvalidArg;
    ++array->cLocks;
    *data = array->pvData;
    return kOk;
}

HRESULT WINAPI SafeArrayUnaccessData(SafeArray32* array) {
    if (array == nullptr) return kInvalidArg;
    if (headerOf(array) == nullptr) return kInvalidArg;
    if (array->cLocks > 0) --array->cLocks;
    return kOk;
}

HRESULT WINAPI SafeArrayCopy(SafeArray32* source, SafeArray32** destination) {
    return safeArrayCopyImpl(source, destination);
}

HRESULT WINAPI SafeArrayGetVartype(SafeArray32* array, VARTYPE* vartype) {
    if (array == nullptr || vartype == nullptr) return kInvalidArg;
    const SafeArrayHeader* header = headerOf(array);
    if (header == nullptr) return kInvalidArg;
    *vartype = header->vartype;
    return kOk;
}

HRESULT WINAPI SafeArrayDestroy(SafeArray32* array) {
    if (array == nullptr) return kOk;
    SafeArrayHeader* header = headerOf(array);
    if (header == nullptr) return kInvalidArg;
    if (array->cLocks != 0) return static_cast<HRESULT>(0x8002000Du); // DISP_E_ARRAYISLOCKED
    destroySafeArray(array);
    return kOk;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveOleaut32(const ImportFunction& function) {
    if (function.name) {
        static const std::unordered_map<std::string, void*> table = {
            {"SysAllocString", fnPtr(&SysAllocString)},
            {"SysAllocStringLen", fnPtr(&SysAllocStringLen)},
            {"SysAllocStringByteLen", fnPtr(&SysAllocStringByteLen)},
            {"SysFreeString", fnPtr(&SysFreeString)},
            {"SysReAllocString", fnPtr(&SysReAllocString)},
            {"SysReAllocStringLen", fnPtr(&SysReAllocStringLen)},
            {"SysStringLen", fnPtr(&SysStringLen)},
            {"SysStringByteLen", fnPtr(&SysStringByteLen)},
            {"VariantInit", fnPtr(&VariantInit)},
            {"VariantClear", fnPtr(&VariantClear)},
            {"VariantCopy", fnPtr(&VariantCopy)},
            {"SafeArrayCreateVector", fnPtr(&SafeArrayCreateVector)},
            {"SafeArrayAccessData", fnPtr(&SafeArrayAccessData)},
            {"SafeArrayUnaccessData", fnPtr(&SafeArrayUnaccessData)},
            {"SafeArrayCopy", fnPtr(&SafeArrayCopy)},
            {"SafeArrayGetVartype", fnPtr(&SafeArrayGetVartype)},
            {"SafeArrayDestroy", fnPtr(&SafeArrayDestroy)},
        };
        const auto it = table.find(*function.name);
        return it == table.end() ? nullptr : it->second;
    }
    if (!function.ordinal) {
        return nullptr;
    }
    switch (*function.ordinal) {
    case 2: return fnPtr(&SysAllocString);
    case 6: return fnPtr(&SysFreeString);
    case 8: return fnPtr(&VariantInit);
    case 9: return fnPtr(&VariantClear);
    case 23: return fnPtr(&SafeArrayAccessData);
    case 24: return fnPtr(&SafeArrayUnaccessData);
    case 27: return fnPtr(&SafeArrayCopy);
    case 77: return fnPtr(&SafeArrayGetVartype);
    case 411: return fnPtr(&SafeArrayCreateVector);
    default: return nullptr;
    }
}

} // namespace linvx::win32
