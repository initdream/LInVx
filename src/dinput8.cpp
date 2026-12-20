#include "linvx/keymap.hpp"
#include "linvx/win32.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using HRESULT = std::int32_t;
using BOOL = int;
using DWORD = std::uint32_t;
using ULONG = std::uint32_t;
using WORD = std::uint16_t;
using LONG = std::int32_t;
using BYTE = std::uint8_t;
using WCHAR = std::uint16_t;
using UINT_PTR = std::uintptr_t;

constexpr HRESULT kOk = 0;
constexpr HRESULT kFalseS = 1; // S_FALSE / DI_BUFFEROVERFLOW
constexpr HRESULT kInvalidArg = static_cast<HRESULT>(0x80070057u);
constexpr HRESULT kNotFound = static_cast<HRESULT>(0x80070002u);
constexpr HRESULT kNotImplemented = static_cast<HRESULT>(0x80004001u);
constexpr HRESULT kNotInitialized = static_cast<HRESULT>(0x80070015u);
constexpr HRESULT kInputLost = static_cast<HRESULT>(0x8007001Eu);
constexpr HRESULT kNotAcquired = static_cast<HRESULT>(0x8007000Cu);
constexpr HRESULT kUnplugged = static_cast<HRESULT>(0x80040209u);

constexpr DWORD kDi8DevClassAll = 0;
constexpr DWORD kDi8DevClassPointer = 2;
constexpr DWORD kDi8DevClassKeyboard = 3;
constexpr DWORD kDi8DevClassGameCtrl = 4;

constexpr DWORD kDi8DevTypeMouse = 0x12;
constexpr DWORD kDi8DevTypeKeyboard = 0x13;
constexpr DWORD kDi8DevTypeGamepad = 0x15;

constexpr DWORD kDiedflAttachedOnly = 0x00000001u;
constexpr DWORD kDiedflForceFeedback = 0x00000100u;
constexpr DWORD kDienumStop = 0;
constexpr DWORD kDienumContinue = 1;

constexpr DWORD kDidcAttached = 0x00000001u;
constexpr DWORD kDidcPolledDevice = 0x00000002u;

constexpr DWORD kDidftAbsAxis = 0x00000002u;
constexpr DWORD kDidftAxis = 0x00000003u;
constexpr DWORD kDidftButton = 0x0000000Cu;
constexpr DWORD kDidftPov = 0x00000010u;
constexpr DWORD kDidftOptional = 0x80000000u;

constexpr DWORD kDipropBufferSize = 1;
constexpr DWORD kDipropAxisMode = 2;
constexpr DWORD kDipropGranularity = 3;
constexpr DWORD kDipropRange = 4;
constexpr DWORD kDipropDeadzone = 5;
constexpr DWORD kDipropSaturation = 6;
constexpr DWORD kDipropInstanceName = 13;
constexpr DWORD kDipropProductName = 14;
constexpr DWORD kDipropJoystickId = 15;
constexpr DWORD kDipropNoMin = 0x80000000u;
constexpr DWORD kDipropNoMax = 0x7FFFFFFFu;

constexpr DWORD kDiphDevice = 0;
constexpr DWORD kDiphByOffset = 1;
constexpr DWORD kDiphById = 2;
constexpr DWORD kDiphByUsage = 3;
constexpr DWORD kDigddPeek = 0x00000001u;
constexpr DWORD kDiproppAxisModeAbs = 0;
constexpr DWORD kDiproppAxisModeRel = 1;

using GuidBytes = std::array<std::uint8_t, 16>;

constexpr GuidBytes kGuidSysMouse = {
    0x60, 0x2b, 0x1d, 0x6f, 0xa0, 0xd5, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidSysKeyboard = {
    0x61, 0x2b, 0x1d, 0x6f, 0xa0, 0xd5, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidJoystick = {
    0x70, 0x2b, 0x1d, 0x6f, 0xa0, 0xd5, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kIidDirectInput8W = {
    0x31, 0x80, 0x79, 0xbf, 0x3a, 0x48, 0xa2, 0x4d,
    0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00,
};

constexpr GuidBytes kGuidXAxis = {
    0xe0, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidYAxis = {
    0xe1, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidZAxis = {
    0xe2, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidRxAxis = {
    0xf4, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidRyAxis = {
    0xf5, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidRzAxis = {
    0xe3, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidSlider = {
    0xe4, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidButton = {
    0xf0, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidKey = {
    0x20, 0x82, 0x72, 0x55, 0x3c, 0xd3, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};
constexpr GuidBytes kGuidPov = {
    0xf2, 0x02, 0x6d, 0xa3, 0xf3, 0xc9, 0xcf, 0x11,
    0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
};

enum InputType : int {
    kInputUnknown = 0,
    kInputKeyboard = 1,
    kInputMouse = 2,
    kInputController = 3,
};

enum ObjectKind : std::uint32_t {
    kObjectUnknown = 0,
    kObjectKey,
    kObjectButton,
    kObjectAxisX,
    kObjectAxisY,
    kObjectAxisZ,
    kObjectAxisRx,
    kObjectAxisRy,
    kObjectAxisRz,
    kObjectSlider0,
    kObjectSlider1,
    kObjectPov0,
    kObjectPov1,
    kObjectPov2,
    kObjectPov3,
};

struct DataObject {
    ObjectKind kind = kObjectUnknown;
    DWORD instance = 0;
    DWORD offset = 0;
    DWORD type = 0;
    DWORD flags = 0;
};

struct BufferedEvent {
    DWORD offset = 0;
    DWORD data = 0;
    DWORD time = 0;
    DWORD sequence = 0;
};

struct AxisRange {
    LONG minimum = 0;
    LONG maximum = 65535;
};

struct FakeDiObject {
    void** vtable = nullptr;
    std::int32_t refCount = 1;
    int kind = 0; // 1 = IDirectInput8, 2 = IDirectInputDevice8
    bool unicode = false;
    DWORD devType = 0;
    int inputType = kInputUnknown;
    bool acquired = true;
    DWORD coopFlags = 0;
    DWORD dataSize = 0;
    std::size_t objectCount = 0;
    std::vector<DataObject> objects;
    std::vector<DWORD> lastBufferedValues;
    std::deque<BufferedEvent> buffer;
    DWORD bufferSize = 0;
    DWORD nextSequence = 1;
    bool bufferOverflowed = false;
    DWORD axisMode = kDiproppAxisModeAbs;
    LONG defaultAxisMin = 0;
    LONG defaultAxisMax = 65535;
    std::unordered_map<DWORD, AxisRange> axisRanges;
    std::unordered_map<std::uint64_t, DWORD> dwordProps;
    std::uint32_t controllerInstanceId = 0;
    std::uint8_t instanceGuid[16]{};
    std::uint8_t productGuid[16]{};
    std::string name;
};

std::mutex g_diMu;
std::unordered_set<FakeDiObject*> g_liveDevices;

bool traceEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE") != nullptr;
    return enabled;
}

bool guidEquals(const void* guid, const GuidBytes& expected) {
    return guid != nullptr && std::memcmp(guid, expected.data(), expected.size()) == 0;
}

bool guidEqualsBytes(const std::uint8_t* guid, const GuidBytes& expected) {
    return guid != nullptr && std::memcmp(guid, expected.data(), expected.size()) == 0;
}

bool readGuidAt(const void* ptr, GuidBytes& out) {
    const auto address = reinterpret_cast<std::uintptr_t>(ptr);
    if (address < 0x10000u) return false;
    std::memcpy(out.data(), ptr, out.size());
    return true;
}

const GuidBytes* guidForKind(ObjectKind kind) {
    switch (kind) {
    case kObjectKey: return &kGuidKey;
    case kObjectButton: return &kGuidButton;
    case kObjectAxisX: return &kGuidXAxis;
    case kObjectAxisY: return &kGuidYAxis;
    case kObjectAxisZ: return &kGuidZAxis;
    case kObjectAxisRx: return &kGuidRxAxis;
    case kObjectAxisRy: return &kGuidRyAxis;
    case kObjectAxisRz: return &kGuidRzAxis;
    case kObjectSlider0:
    case kObjectSlider1: return &kGuidSlider;
    case kObjectPov0:
    case kObjectPov1:
    case kObjectPov2:
    case kObjectPov3: return &kGuidPov;
    default: return nullptr;
    }
}

bool isAxisKind(ObjectKind kind) {
    return kind >= kObjectAxisX && kind <= kObjectSlider1;
}

DWORD objectDataSize(ObjectKind kind) {
    if (kind == kObjectKey || kind == kObjectButton) return 1;
    if (isAxisKind(kind) || (kind >= kObjectPov0 && kind <= kObjectPov3)) return 4;
    return 0;
}

void addObject(FakeDiObject& self, ObjectKind kind, DWORD instance, DWORD offset, DWORD type) {
    self.objects.push_back(DataObject{kind, instance, offset, type, 0});
}

void buildDefaultFormat(FakeDiObject& self) {
    self.objects.clear();
    if (self.inputType == kInputKeyboard) {
        self.dataSize = 256;
        for (DWORD i = 0; i < 256; ++i) {
            addObject(self, kObjectKey, i, i, kDidftButton | kDidftOptional | (i << 8));
        }
    } else if (self.inputType == kInputMouse) {
        self.dataSize = 20;
        addObject(self, kObjectAxisX, 0, 0, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectAxisY, 0, 4, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectAxisZ, 0, 8, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        for (DWORD i = 0; i < 8; ++i) {
            addObject(self, kObjectButton, i, 12 + i,
                      kDidftButton | kDidftOptional | (i << 8));
        }
    } else if (self.inputType == kInputController) {
        self.dataSize = 80;
        addObject(self, kObjectAxisX, 0, 0, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectAxisY, 0, 4, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectAxisZ, 0, 8, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectAxisRx, 0, 12, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectAxisRy, 0, 16, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectAxisRz, 0, 20, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectSlider0, 0, 24, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectSlider1, 1, 28, kDidftAbsAxis | kDidftOptional | kDidftAxis);
        addObject(self, kObjectPov0, 0, 32, kDidftPov | kDidftOptional | kDidftAxis);
        for (DWORD i = 0; i < 32; ++i) {
            addObject(self, kObjectButton, i, 48 + i,
                      kDidftButton | kDidftOptional | (i << 8));
        }
    }
    self.objectCount = self.objects.size();
    self.lastBufferedValues.assign(self.objects.size(), 0);
}

ObjectKind kindFromObjectGuid(const GuidBytes& guid, DWORD type, DWORD& instance) {
    instance = ((type >> 8) & 0xFFFFu);
    if (guidEqualsBytes(guid.data(), kGuidKey)) return kObjectKey;
    if (guidEqualsBytes(guid.data(), kGuidButton)) return kObjectButton;
    if (guidEqualsBytes(guid.data(), kGuidXAxis)) return kObjectAxisX;
    if (guidEqualsBytes(guid.data(), kGuidYAxis)) return kObjectAxisY;
    if (guidEqualsBytes(guid.data(), kGuidZAxis)) return kObjectAxisZ;
    if (guidEqualsBytes(guid.data(), kGuidRxAxis)) return kObjectAxisRx;
    if (guidEqualsBytes(guid.data(), kGuidRyAxis)) return kObjectAxisRy;
    if (guidEqualsBytes(guid.data(), kGuidRzAxis)) return kObjectAxisRz;
    if (guidEqualsBytes(guid.data(), kGuidSlider)) {
        return (instance & 1u) == 0 ? kObjectSlider0 : kObjectSlider1;
    }
    if (guidEqualsBytes(guid.data(), kGuidPov)) {
        switch (instance & 3u) {
        case 0: return kObjectPov0;
        case 1: return kObjectPov1;
        case 2: return kObjectPov2;
        default: return kObjectPov3;
        }
    }
    return kObjectUnknown;
}

ObjectKind kindFromTypeOnly(DWORD type, DWORD& instance) {
    instance = ((type >> 8) & 0xFFFFu);
    const DWORD kind = type & 0xFFu;
    if (kind == kDidftButton) return kObjectButton;
    if (kind == kDidftPov) return kObjectPov0;
    return kObjectUnknown;
}

void parseDataFormat(FakeDiObject& self, const void* format) {
    self.objects.clear();
    self.dataSize = 0;
    self.lastBufferedValues.clear();
    if (format == nullptr) {
        buildDefaultFormat(self);
        return;
    }

    struct RawFormat {
        DWORD size;
        DWORD objectSize;
        DWORD flags;
        DWORD dataSize;
        DWORD numObjects;
        const void* objects;
    };
    RawFormat raw{};
    std::memcpy(&raw, format, sizeof(raw));
    if (raw.dataSize > 0 && raw.dataSize <= 4096) {
        self.dataSize = raw.dataSize;
    }
    if (traceEnabled()) {
        std::fprintf(stderr,
                     "linvx: IDirectInputDevice8::SetDataFormat(type=%d size=%u objSize=%u "
                     "flags=0x%x dataSize=%u objs=%u)\n",
                     self.inputType, raw.size, raw.objectSize, raw.flags, raw.dataSize,
                     raw.numObjects);
    }
    if (raw.objectSize < 16 || raw.numObjects > 1024 || raw.objects == nullptr ||
        reinterpret_cast<std::uintptr_t>(raw.objects) < 0x10000u) {
        buildDefaultFormat(self);
        return;
    }
    DWORD nextButton = 0;
    DWORD nextKey = 0;
    DWORD nextSlider = 0;
    DWORD nextPov = 0;
    for (DWORD i = 0; i < raw.numObjects; ++i) {
        struct RawObject {
            const void* guid;
            DWORD offset;
            DWORD type;
            DWORD flags;
        };
        RawObject rawObject{};
        const auto* base = static_cast<const std::uint8_t*>(raw.objects);
        std::memcpy(&rawObject, base + static_cast<std::size_t>(i) * raw.objectSize,
                    sizeof(rawObject));
        DataObject object;
        object.offset = rawObject.offset;
        object.type = rawObject.type;
        object.flags = rawObject.flags;
        GuidBytes guidBytes{};
        if (readGuidAt(rawObject.guid, guidBytes)) {
            object.kind = kindFromObjectGuid(guidBytes, rawObject.type, object.instance);
        }
        if (object.kind == kObjectUnknown) {
            object.kind = kindFromTypeOnly(rawObject.type, object.instance);
        }
        if (object.kind == kObjectUnknown) {
            continue;
        }
        // Standard DirectInput formats commonly use DIDFT_ANYINSTANCE for
        // key/button/slider/POV arrays. Assign concrete instances in object order
        // so state and buffered lookups can address each element.
        if (object.instance == 0xFFFFu) {
            switch (object.kind) {
            case kObjectKey:
                object.instance = object.offset <= 255 ? object.offset : nextKey++;
                break;
            case kObjectButton:
                object.instance = nextButton++;
                break;
            case kObjectSlider0:
            case kObjectSlider1:
                object.instance = nextSlider++;
                object.kind = (object.instance & 1u) == 0 ? kObjectSlider0 : kObjectSlider1;
                break;
            case kObjectPov0:
            case kObjectPov1:
            case kObjectPov2:
            case kObjectPov3:
                object.instance = nextPov++;
                switch (object.instance & 3u) {
                case 0: object.kind = kObjectPov0; break;
                case 1: object.kind = kObjectPov1; break;
                case 2: object.kind = kObjectPov2; break;
                default: object.kind = kObjectPov3; break;
                }
                break;
            default:
                break;
            }
        }
        self.objects.push_back(object);
    }
    if (self.objects.empty()) {
        buildDefaultFormat(self);
    } else {
        self.objectCount = self.objects.size();
        self.lastBufferedValues.assign(self.objects.size(), 0);
    }
}

void* diDeviceTable();
void* diInputTable();

FakeDiObject* makeDiObject(int kind) {
    auto* obj = new FakeDiObject();
    obj->kind = kind;
    obj->vtable = static_cast<void**>(kind == 1 ? diInputTable() : diDeviceTable());
    if (kind == 2) {
        std::lock_guard lock(g_diMu);
        g_liveDevices.insert(obj);
    }
    return obj;
}

void removeLiveDevice(FakeDiObject* self) {
    if (self == nullptr) return;
    std::lock_guard lock(g_diMu);
    g_liveDevices.erase(self);
}

bool controllerValueForObject(const FakeDiObject& self, const DataObject& object,
                              const HostControllerState& state, DWORD& value) {
    auto rangeFor = [&]() -> AxisRange {
        auto it = self.axisRanges.find(object.offset);
        if (it != self.axisRanges.end()) return it->second;
        return AxisRange{self.defaultAxisMin, self.defaultAxisMax};
    };
    auto scaleNormalized = [&](std::uint32_t normalized) -> DWORD {
        const AxisRange range = rangeFor();
        const std::int64_t span = static_cast<std::int64_t>(range.maximum) - range.minimum;
        const std::int64_t out = static_cast<std::int64_t>(range.minimum) +
            (static_cast<std::int64_t>(normalized) * span) / 65535;
        return static_cast<DWORD>(static_cast<LONG>(out));
    };
    auto stickNormalized = [&](int axis) -> std::uint32_t {
        const int value16 = std::clamp(state.axes[axis], -32768, 32767);
        return static_cast<std::uint32_t>(value16 + 32768);
    };
    auto triggerNormalized = [&](int axis) -> std::uint32_t {
        const int value15 = std::clamp(state.axes[axis], 0, 32767);
        return static_cast<std::uint32_t>((value15 * 65535) / 32767);
    };

    switch (object.kind) {
    case kObjectAxisX:
        value = scaleNormalized(stickNormalized(kHostAxisLeftX));
        return true;
    case kObjectAxisY:
        value = scaleNormalized(stickNormalized(kHostAxisLeftY));
        return true;
    case kObjectAxisRx:
        value = scaleNormalized(stickNormalized(kHostAxisRightX));
        return true;
    case kObjectAxisRy:
        value = scaleNormalized(stickNormalized(kHostAxisRightY));
        return true;
    case kObjectAxisRz:
        value = scaleNormalized(32767);
        return true;
    case kObjectAxisZ: {
        const int left = std::clamp(state.axes[kHostAxisLeftTrigger], 0, 32767);
        const int right = std::clamp(state.axes[kHostAxisRightTrigger], 0, 32767);
        const int combined = std::clamp(right - left, -32767, 32767);
        const std::uint32_t normalized = static_cast<std::uint32_t>(
            (static_cast<std::int64_t>(combined + 32767) * 65535) / 65534);
        value = scaleNormalized(normalized);
        return true;
    }
    case kObjectSlider0:
        value = scaleNormalized(triggerNormalized(kHostAxisLeftTrigger));
        return true;
    case kObjectSlider1:
        value = scaleNormalized(triggerNormalized(kHostAxisRightTrigger));
        return true;
    case kObjectPov0: {
        const bool up = (state.buttons & hostControllerButtonBit(kHostButtonDpadUp)) != 0;
        const bool down = (state.buttons & hostControllerButtonBit(kHostButtonDpadDown)) != 0;
        const bool left = (state.buttons & hostControllerButtonBit(kHostButtonDpadLeft)) != 0;
        const bool right = (state.buttons & hostControllerButtonBit(kHostButtonDpadRight)) != 0;
        if (up && right) value = 4500;
        else if (down && right) value = 13500;
        else if (down && left) value = 22500;
        else if (up && left) value = 31500;
        else if (up) value = 0;
        else if (right) value = 9000;
        else if (down) value = 18000;
        else if (left) value = 27000;
        else value = 0xFFFFFFFFu;
        return true;
    }
    case kObjectPov1:
    case kObjectPov2:
    case kObjectPov3:
        value = 0xFFFFFFFFu;
        return true;
    case kObjectButton: {
        bool pressed = false;
        switch (object.instance) {
        case 0: pressed = (state.buttons & hostControllerButtonBit(kHostButtonA)) != 0; break;
        case 1: pressed = (state.buttons & hostControllerButtonBit(kHostButtonB)) != 0; break;
        case 2: pressed = (state.buttons & hostControllerButtonBit(kHostButtonX)) != 0; break;
        case 3: pressed = (state.buttons & hostControllerButtonBit(kHostButtonY)) != 0; break;
        case 4: pressed = (state.buttons & hostControllerButtonBit(kHostButtonLeftShoulder)) != 0; break;
        case 5: pressed = (state.buttons & hostControllerButtonBit(kHostButtonRightShoulder)) != 0; break;
        case 6: pressed = (state.buttons & hostControllerButtonBit(kHostButtonBack)) != 0; break;
        case 7: pressed = (state.buttons & hostControllerButtonBit(kHostButtonStart)) != 0; break;
        case 8: pressed = (state.buttons & hostControllerButtonBit(kHostButtonLeftStick)) != 0; break;
        case 9: pressed = (state.buttons & hostControllerButtonBit(kHostButtonRightStick)) != 0; break;
        case 10: pressed = (state.buttons & hostControllerButtonBit(kHostButtonGuide)) != 0; break;
        case 11: pressed = (state.buttons & hostControllerButtonBit(kHostButtonMisc1)) != 0; break;
        case 12: pressed = (state.buttons & hostControllerButtonBit(kHostButtonPaddle1)) != 0; break;
        case 13: pressed = (state.buttons & hostControllerButtonBit(kHostButtonPaddle2)) != 0; break;
        case 14: pressed = (state.buttons & hostControllerButtonBit(kHostButtonPaddle3)) != 0; break;
        case 15: pressed = (state.buttons & hostControllerButtonBit(kHostButtonPaddle4)) != 0; break;
        case 16: pressed = (state.buttons & hostControllerButtonBit(kHostButtonTouchpad)) != 0; break;
        default: break;
        }
        value = pressed ? 0x80u : 0x00u;
        return true;
    }
    default:
        return false;
    }
}

std::vector<DWORD> snapshotBufferedValuesLocked(const FakeDiObject& self) {
    std::vector<DWORD> values(self.objects.size(), 0);
    if (self.inputType == kInputKeyboard) {
        std::uint8_t dik[256]{};
        readSdlKeyboardDik(dik);
        for (std::size_t i = 0; i < self.objects.size(); ++i) {
            const DataObject& object = self.objects[i];
            if (object.kind == kObjectKey) {
                const DWORD index = object.instance <= 255 ? object.instance : object.offset;
                if (index < 256) values[i] = dik[index];
            }
        }
    } else if (self.inputType == kInputController) {
        HostControllerState state;
        if (hostControllerReadByInstance(self.controllerInstanceId, nullptr, &state)) {
            for (std::size_t i = 0; i < self.objects.size(); ++i) {
                DWORD value = 0;
                if (controllerValueForObject(self, self.objects[i], state, value)) {
                    values[i] = value;
                }
            }
        }
    }
    return values;
}

void initializeBufferedValuesLocked(FakeDiObject& self) {
    self.buffer.clear();
    self.bufferOverflowed = false;
    self.nextSequence = 1;
    self.lastBufferedValues = snapshotBufferedValuesLocked(self);
}

void pushBufferedEventLocked(FakeDiObject& self, DWORD offset, DWORD data, DWORD time) {
    if (self.bufferSize == 0 || !self.acquired) return;
    if (self.buffer.size() >= self.bufferSize) {
        self.buffer.pop_front();
        self.bufferOverflowed = true;
    }
    self.buffer.push_back(BufferedEvent{offset, data, time, self.nextSequence++});
}

void writeObjectValue(const DataObject& object, DWORD value, std::uint8_t* data, DWORD cbData) {
    if (data == nullptr) return;
    const DWORD size = objectDataSize(object.kind);
    if (size == 0 || object.offset > cbData || size > cbData - object.offset) return;
    if (size == 1) {
        data[object.offset] = static_cast<std::uint8_t>(value);
    } else {
        std::memcpy(data + object.offset, &value, sizeof(value));
    }
}

const DataObject* findObject(const FakeDiObject& self, ObjectKind kind, DWORD instance) {
    for (const DataObject& object : self.objects) {
        if (object.kind == kind && (instance == 0xFFFFFFFFu || object.instance == instance)) {
            return &object;
        }
    }
    return nullptr;
}

const DataObject* findObjectByOffset(const FakeDiObject& self, DWORD offset) {
    for (const DataObject& object : self.objects) {
        if (object.offset == offset) return &object;
    }
    return nullptr;
}

const DataObject* findObjectByType(const FakeDiObject& self, DWORD type) {
    for (const DataObject& object : self.objects) {
        if (object.type == type) return &object;
    }
    return nullptr;
}

std::string objectName(const FakeDiObject& self, const DataObject& object) {
    switch (object.kind) {
    case kObjectKey: return "Key " + std::to_string(object.instance);
    case kObjectButton: return "Button " + std::to_string(object.instance);
    case kObjectAxisX: return "X Axis";
    case kObjectAxisY: return "Y Axis";
    case kObjectAxisZ: return "Z Axis";
    case kObjectAxisRx: return "X Rotation";
    case kObjectAxisRy: return "Y Rotation";
    case kObjectAxisRz: return "Z Rotation";
    case kObjectSlider0: return "Slider 0";
    case kObjectSlider1: return "Slider 1";
    case kObjectPov0: return "POV 0";
    case kObjectPov1: return "POV 1";
    case kObjectPov2: return "POV 2";
    case kObjectPov3: return "POV 3";
    default:
        return self.inputType == kInputMouse ? "Mouse Object" : "Object";
    }
}

const char* deviceTypeName(const FakeDiObject& self) {
    if (self.inputType == kInputKeyboard) return "Keyboard";
    if (self.inputType == kInputMouse) return "Mouse";
    return self.name.empty() ? "Game Controller" : self.name.c_str();
}

struct DiDeviceInstanceA {
    DWORD size;
    std::uint8_t instanceGuid[16];
    std::uint8_t productGuid[16];
    DWORD devType;
    char instanceName[260];
    char productName[260];
    std::uint8_t ffDriverGuid[16];
    WORD usagePage;
    WORD usage;
};
struct DiDeviceInstanceW {
    DWORD size;
    std::uint8_t instanceGuid[16];
    std::uint8_t productGuid[16];
    DWORD devType;
    char16_t instanceName[260];
    char16_t productName[260];
    std::uint8_t ffDriverGuid[16];
    WORD usagePage;
    WORD usage;
};
static_assert(sizeof(DiDeviceInstanceA) == 580);
static_assert(sizeof(DiDeviceInstanceW) == 1100);

struct DiDeviceCaps {
    DWORD size;
    DWORD flags;
    DWORD devType;
    DWORD axes;
    DWORD buttons;
    DWORD povs;
    DWORD ffSamplePeriod;
    DWORD ffMinTimeResolution;
    DWORD firmwareRevision;
    DWORD hardwareRevision;
    DWORD ffDriverVersion;
};
static_assert(sizeof(DiDeviceCaps) == 44);

struct DiDeviceObjectInstanceA {
    DWORD size;
    std::uint8_t guidType[16];
    DWORD offset;
    DWORD type;
    DWORD flags;
    char name[260];
    DWORD ffMaxForce;
    DWORD ffForceResolution;
    WORD collectionNumber;
    WORD designatorIndex;
    WORD usagePage;
    WORD usage;
    DWORD dimension;
    WORD exponent;
    WORD reportId;
};
struct DiDeviceObjectInstanceW {
    DWORD size;
    std::uint8_t guidType[16];
    DWORD offset;
    DWORD type;
    DWORD flags;
    char16_t name[260];
    DWORD ffMaxForce;
    DWORD ffForceResolution;
    WORD collectionNumber;
    WORD designatorIndex;
    WORD usagePage;
    WORD usage;
    DWORD dimension;
    WORD exponent;
    WORD reportId;
};
static_assert(sizeof(DiDeviceObjectInstanceA) == 316);
static_assert(sizeof(DiDeviceObjectInstanceW) == 576);

struct DiDeviceObjectData {
    DWORD offset;
    DWORD data;
    DWORD time;
    DWORD sequence;
    UINT_PTR appData;
};
static_assert(sizeof(DiDeviceObjectData) == 20);

struct DipropHeader {
    DWORD size;
    DWORD headerSize;
    DWORD obj;
    DWORD how;
};
static_assert(sizeof(DipropHeader) == 16);

void fillAscii(char* dest, std::size_t capacity, const std::string& text) {
    if (capacity == 0) return;
    std::strncpy(dest, text.c_str(), capacity - 1);
    dest[capacity - 1] = '\0';
}

void fillWide(char16_t* dest, std::size_t capacity, const std::string& text) {
    if (capacity == 0) return;
    const std::size_t count = std::min<std::size_t>(text.size(), capacity - 1);
    for (std::size_t i = 0; i < count; ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        dest[i] = static_cast<char16_t>(c < 0x80 ? c : '?');
    }
    dest[count] = 0;
}

void fillWideStringProperty(std::uint8_t* data, const std::string& text) {
    if (data == nullptr) return;
    auto* wide = reinterpret_cast<char16_t*>(data + 16);
    fillWide(wide, 260, text);
}

bool readPropHeader(const void* data, DipropHeader& header) {
    if (data == nullptr) return false;
    std::memcpy(&header, data, sizeof(header));
    return header.headerSize >= sizeof(DipropHeader) || header.size >= sizeof(DipropHeader);
}

DWORD resolvePropertyTargetLocked(const FakeDiObject& self, const DipropHeader& header) {
    switch (header.how) {
    case kDiphByOffset:
        return header.obj;
    case kDiphById: {
        const DataObject* object = findObjectByType(self, header.obj);
        return object != nullptr ? object->offset : 0xFFFFFFFFu;
    }
    case kDiphByUsage:
    case kDiphDevice:
    default:
        return 0xFFFFFFFFu;
    }
}

std::uint64_t propertyKey(DWORD property, DWORD target) {
    return (static_cast<std::uint64_t>(property) << 32) | target;
}

// --- IDirectInput8 -----------------------------------------------------------------

extern "C" HRESULT WINAPI diQueryInterface(FakeDiObject* self, const void*, void** out) {
    if (self == nullptr || out == nullptr) return kInvalidArg;
    *out = self;
    ++self->refCount;
    return kOk;
}
extern "C" ULONG WINAPI diAddRef(FakeDiObject* self) {
    if (self == nullptr) return 0;
    return static_cast<ULONG>(++self->refCount);
}
extern "C" ULONG WINAPI diRelease(FakeDiObject* self) {
    if (self == nullptr) return 0;
    const ULONG result = static_cast<ULONG>(--self->refCount);
    if (result == 0) {
        removeLiveDevice(self);
    }
    return result;
}

extern "C" HRESULT WINAPI diCreateDevice(FakeDiObject* parent, const void* guid, void** out,
                                         void*) {
    if (out == nullptr || guid == nullptr) return kInvalidArg;
    pumpSdlInput();
    int inputType = kInputUnknown;
    std::uint32_t controllerInstance = 0;
    GuidBytes instanceGuid{};
    GuidBytes productGuid{};
    std::string name;
    if (guidEquals(guid, kGuidSysKeyboard)) {
        inputType = kInputKeyboard;
        instanceGuid = kGuidSysKeyboard;
        productGuid = kGuidSysKeyboard;
        name = "Keyboard";
    } else if (guidEquals(guid, kGuidSysMouse)) {
        inputType = kInputMouse;
        instanceGuid = kGuidSysMouse;
        productGuid = kGuidSysMouse;
        name = "Mouse";
    } else {
        const std::size_t count = hostControllerCount();
        bool found = false;
        for (std::size_t i = 0; i < count; ++i) {
            HostControllerInfo info;
            if (!hostControllerRead(i, &info, nullptr)) continue;
            if (std::memcmp(guid, info.instanceGuid, 16) == 0 ||
                (i == 0 && guidEquals(guid, kGuidJoystick))) {
                inputType = kInputController;
                controllerInstance = info.instanceId;
                std::memcpy(instanceGuid.data(), info.instanceGuid, 16);
                std::memcpy(productGuid.data(), info.productGuid, 16);
                name = info.name[0] != '\0' ? info.name : "Game Controller";
                found = true;
                break;
            }
        }
        if (!found && guidEquals(guid, kGuidJoystick) && count > 0) {
            HostControllerInfo info;
            if (hostControllerRead(0, &info, nullptr)) {
                inputType = kInputController;
                controllerInstance = info.instanceId;
                std::memcpy(instanceGuid.data(), info.instanceGuid, 16);
                std::memcpy(productGuid.data(), info.productGuid, 16);
                name = info.name[0] != '\0' ? info.name : "Game Controller";
                found = true;
            }
        }
        if (!found) {
            return kNotFound;
        }
    }

    auto* device = makeDiObject(2);
    device->inputType = inputType;
    device->unicode = parent != nullptr && parent->unicode;
    device->controllerInstanceId = controllerInstance;
    std::memcpy(device->instanceGuid, instanceGuid.data(), 16);
    std::memcpy(device->productGuid, productGuid.data(), 16);
    device->name = name;
    device->devType = inputType == kInputKeyboard ? kDi8DevTypeKeyboard
        : inputType == kInputMouse ? kDi8DevTypeMouse : kDi8DevTypeGamepad;
    buildDefaultFormat(*device);
    if (traceEnabled()) {
        const auto* bytes = static_cast<const std::uint8_t*>(guid);
        std::fprintf(stderr,
                     "linvx: IDirectInput8::CreateDevice(%p type=%d guid=%02x%02x%02x%02x...)\n",
                     guid, inputType, bytes ? bytes[0] : 0, bytes ? bytes[1] : 0,
                     bytes ? bytes[2] : 0, bytes ? bytes[3] : 0);
    }
    *out = device;
    return kOk;
}

void fillDeviceInstanceA(DiDeviceInstanceA& out, const FakeDiObject& self) {
    out = DiDeviceInstanceA{};
    out.size = sizeof(out);
    std::memcpy(out.instanceGuid, self.instanceGuid, 16);
    std::memcpy(out.productGuid, self.productGuid, 16);
    out.devType = self.devType;
    fillAscii(out.instanceName, 260, deviceTypeName(self));
    fillAscii(out.productName, 260, deviceTypeName(self));
}

void fillDeviceInstanceW(DiDeviceInstanceW& out, const FakeDiObject& self) {
    out = DiDeviceInstanceW{};
    out.size = sizeof(out);
    std::memcpy(out.instanceGuid, self.instanceGuid, 16);
    std::memcpy(out.productGuid, self.productGuid, 16);
    out.devType = self.devType;
    fillWide(out.instanceName, 260, deviceTypeName(self));
    fillWide(out.productName, 260, deviceTypeName(self));
}

void fillDeviceInstanceAFromHost(DiDeviceInstanceA& out, const HostControllerInfo& info) {
    out = DiDeviceInstanceA{};
    out.size = sizeof(out);
    std::memcpy(out.instanceGuid, info.instanceGuid, 16);
    std::memcpy(out.productGuid, info.productGuid, 16);
    out.devType = kDi8DevTypeGamepad;
    const std::string name = info.name[0] != '\0' ? info.name : "Game Controller";
    fillAscii(out.instanceName, 260, name);
    fillAscii(out.productName, 260, name);
}

void fillDeviceInstanceWFromHost(DiDeviceInstanceW& out, const HostControllerInfo& info) {
    out = DiDeviceInstanceW{};
    out.size = sizeof(out);
    std::memcpy(out.instanceGuid, info.instanceGuid, 16);
    std::memcpy(out.productGuid, info.productGuid, 16);
    out.devType = kDi8DevTypeGamepad;
    const std::string name = info.name[0] != '\0' ? info.name : "Game Controller";
    fillWide(out.instanceName, 260, name);
    fillWide(out.productName, 260, name);
}

extern "C" HRESULT WINAPI diEnumDevices(FakeDiObject* self, DWORD devType, void* callback,
                                         void* ref, DWORD flags) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: IDirectInput8::EnumDevices(type=0x%x flags=0x%x)\n",
                     devType, flags);
    }
    if (callback == nullptr) {
        return kOk;
    }
    if ((flags & kDiedflForceFeedback) != 0) {
        return kOk;
    }
    bool wantKeyboard = devType == kDi8DevClassAll || devType == kDi8DevClassKeyboard;
    bool wantMouse = devType == kDi8DevClassAll || devType == kDi8DevClassPointer ||
                     devType == 0x11;
    bool wantController = devType == kDi8DevClassAll || devType == kDi8DevClassGameCtrl;
    if (!wantKeyboard && !wantMouse && !wantController) {
        return kOk;
    }
    const bool unicode = self != nullptr && self->unicode;
    auto enumOne = [&](const DiDeviceInstanceA& infoA, const DiDeviceInstanceW& infoW) -> bool {
        std::uint32_t args[2]{};
        if (unicode) {
            DiDeviceInstanceW copy = infoW;
            args[0] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&copy));
            args[1] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ref));
            return callTitleStdcall(callback, args, 2) != kDienumStop;
        }
        DiDeviceInstanceA copy = infoA;
        args[0] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&copy));
        args[1] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ref));
        return callTitleStdcall(callback, args, 2) != kDienumStop;
    };
    if (wantKeyboard) {
        FakeDiObject keyboard;
        keyboard.inputType = kInputKeyboard;
        keyboard.devType = kDi8DevTypeKeyboard;
        keyboard.name = "Keyboard";
        std::memcpy(keyboard.instanceGuid, kGuidSysKeyboard.data(), 16);
        std::memcpy(keyboard.productGuid, kGuidSysKeyboard.data(), 16);
        DiDeviceInstanceA infoA{};
        DiDeviceInstanceW infoW{};
        fillDeviceInstanceA(infoA, keyboard);
        fillDeviceInstanceW(infoW, keyboard);
        if (!enumOne(infoA, infoW)) return kOk;
    }
    if (wantMouse) {
        FakeDiObject mouse;
        mouse.inputType = kInputMouse;
        mouse.devType = kDi8DevTypeMouse;
        mouse.name = "Mouse";
        std::memcpy(mouse.instanceGuid, kGuidSysMouse.data(), 16);
        std::memcpy(mouse.productGuid, kGuidSysMouse.data(), 16);
        DiDeviceInstanceA infoA{};
        DiDeviceInstanceW infoW{};
        fillDeviceInstanceA(infoA, mouse);
        fillDeviceInstanceW(infoW, mouse);
        if (!enumOne(infoA, infoW)) return kOk;
    }
    if (wantController) {
        const std::size_t count = hostControllerCount();
        for (std::size_t i = 0; i < count; ++i) {
            HostControllerInfo info;
            if (!hostControllerRead(i, &info, nullptr)) continue;
            if (traceEnabled()) {
                std::fprintf(stderr,
                             "linvx: IDirectInput8::EnumDevices controller[%zu]=\"%s\" slot=%u\n",
                             i, info.name[0] != '\0' ? info.name : "Game Controller",
                             info.xinputSlot);
            }
            DiDeviceInstanceA infoA{};
            DiDeviceInstanceW infoW{};
            fillDeviceInstanceAFromHost(infoA, info);
            fillDeviceInstanceWFromHost(infoW, info);
            if (!enumOne(infoA, infoW)) break;
        }
    }
    return kOk;
}
extern "C" HRESULT WINAPI diGetDeviceStatus(FakeDiObject* self, const void* guid) {
    if (self == nullptr) return kInvalidArg;
    if (self->inputType == kInputController) {
        if (guid != nullptr) {
            const std::size_t count = hostControllerCount();
            for (std::size_t i = 0; i < count; ++i) {
                HostControllerInfo info;
                if (hostControllerRead(i, &info, nullptr) &&
                    std::memcmp(guid, info.instanceGuid, 16) == 0) {
                    return kOk;
                }
            }
            return kNotFound;
        }
        return hostControllerReadByInstance(self->controllerInstanceId, nullptr, nullptr)
            ? kOk : kNotFound;
    }
    return kOk;
}
extern "C" HRESULT WINAPI diRunControlPanel(FakeDiObject*, void*, DWORD) { return kOk; }
extern "C" HRESULT WINAPI diInitialize(FakeDiObject*, void*, DWORD) { return kOk; }
extern "C" HRESULT WINAPI diFindDevice(FakeDiObject* self, const void* guid, const char*, void** out) {
    if (self == nullptr || guid == nullptr || out == nullptr) return kInvalidArg;
    return diCreateDevice(self, guid, out, nullptr);
}
extern "C" HRESULT WINAPI diEnumDevicesBySemantics(FakeDiObject*, const char*, void*, void*, void*,
                                                    DWORD) {
    return kOk;
}
extern "C" HRESULT WINAPI diConfigureDevices(FakeDiObject*, void*, void*, DWORD, void*) {
    return kOk;
}

// --- IDirectInputDevice8 -----------------------------------------------------------

extern "C" HRESULT WINAPI diDevGetCapabilities(FakeDiObject* self, void* caps) {
    if (self == nullptr || caps == nullptr) return kInvalidArg;
    DWORD declared = 0;
    std::memcpy(&declared, caps, sizeof(declared));
    if (declared < sizeof(DWORD)) return kInvalidArg;
    DiDeviceCaps out{};
    out.size = declared;
    out.flags = kDidcAttached | kDidcPolledDevice;
    out.devType = self->devType;
    if (self->inputType == kInputKeyboard) {
        out.axes = 0;
        out.buttons = 256;
        out.povs = 0;
    } else if (self->inputType == kInputMouse) {
        out.axes = 3;
        out.buttons = 8;
        out.povs = 0;
    } else if (self->inputType == kInputController) {
        out.axes = 8;
        out.buttons = 32;
        out.povs = 1;
    }
    std::memcpy(caps, &out, std::min<std::size_t>(declared, sizeof(out)));
    return kOk;
}
extern "C" HRESULT WINAPI diDevEnumObjects(FakeDiObject* self, void* callback, void* ref,
                                           DWORD flags) {
    (void)flags;
    if (self == nullptr || callback == nullptr) return kOk;
    std::vector<DataObject> objects;
    {
        std::lock_guard lock(g_diMu);
        objects = self->objects;
    }
    for (const DataObject& object : objects) {
        DiDeviceObjectInstanceA infoA{};
        DiDeviceObjectInstanceW infoW{};
        infoA.size = sizeof(infoA);
        infoW.size = sizeof(infoW);
        infoA.offset = object.offset;
        infoA.type = object.type;
        infoA.flags = object.flags;
        infoW.offset = object.offset;
        infoW.type = object.type;
        infoW.flags = object.flags;
        const GuidBytes* guid = guidForKind(object.kind);
        if (guid != nullptr) {
            std::memcpy(infoA.guidType, guid->data(), 16);
            std::memcpy(infoW.guidType, guid->data(), 16);
        }
        const std::string name = objectName(*self, object);
        fillAscii(infoA.name, 260, name);
        fillWide(infoW.name, 260, name);
        std::uint32_t args[2]{};
        if (self->unicode) {
            args[0] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&infoW));
            args[1] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ref));
            if (callTitleStdcall(callback, args, 2) == kDienumStop) break;
        } else {
            args[0] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&infoA));
            args[1] = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ref));
            if (callTitleStdcall(callback, args, 2) == kDienumStop) break;
        }
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevGetProperty(FakeDiObject* self, const void* rguid, void* data) {
    if (self == nullptr || rguid == nullptr || data == nullptr) return kInvalidArg;
    const auto property = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(rguid));
    DipropHeader header{};
    if (!readPropHeader(data, header)) return kInvalidArg;
    std::lock_guard lock(g_diMu);
    const DWORD target = resolvePropertyTargetLocked(*self, header);
    switch (property) {
    case kDipropBufferSize: {
        std::memcpy(static_cast<std::uint8_t*>(data) + 16, &self->bufferSize, sizeof(DWORD));
        return kOk;
    }
    case kDipropAxisMode: {
        std::memcpy(static_cast<std::uint8_t*>(data) + 16, &self->axisMode, sizeof(DWORD));
        return kOk;
    }
    case kDipropRange: {
        AxisRange range{self->defaultAxisMin, self->defaultAxisMax};
        if (target != 0xFFFFFFFFu) {
            auto it = self->axisRanges.find(target);
            if (it != self->axisRanges.end()) range = it->second;
        }
        std::memcpy(static_cast<std::uint8_t*>(data) + 16, &range.minimum, sizeof(LONG));
        std::memcpy(static_cast<std::uint8_t*>(data) + 20, &range.maximum, sizeof(LONG));
        return kOk;
    }
    case kDipropDeadzone:
    case kDipropSaturation: {
        const std::uint64_t key = propertyKey(property, target);
        auto it = self->dwordProps.find(key);
        const DWORD value = it != self->dwordProps.end()
            ? it->second
            : (property == kDipropSaturation ? 10000u : 0u);
        std::memcpy(static_cast<std::uint8_t*>(data) + 16, &value, sizeof(value));
        return kOk;
    }
    case kDipropJoystickId: {
        DWORD value = 0;
        if (self->inputType == kInputController) {
            HostControllerInfo info;
            if (hostControllerReadByInstance(self->controllerInstanceId, &info, nullptr)) {
                value = info.xinputSlot;
            }
        }
        std::memcpy(static_cast<std::uint8_t*>(data) + 16, &value, sizeof(value));
        return kOk;
    }
    case kDipropInstanceName:
    case kDipropProductName:
        fillWideStringProperty(static_cast<std::uint8_t*>(data), deviceTypeName(*self));
        return kOk;
    case kDipropGranularity: {
        const DWORD value = 1;
        std::memcpy(static_cast<std::uint8_t*>(data) + 16, &value, sizeof(value));
        return kOk;
    }
    default:
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: IDirectInputDevice8::GetProperty unsupported prop=%u\n",
                         property);
        }
        return kNotImplemented;
    }
}
extern "C" HRESULT WINAPI diDevSetProperty(FakeDiObject* self, const void* rguid, const void* data) {
    if (self == nullptr || rguid == nullptr || data == nullptr) return kInvalidArg;
    const auto property = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(rguid));
    DipropHeader header{};
    if (!readPropHeader(data, header)) return kInvalidArg;
    std::lock_guard lock(g_diMu);
    const DWORD target = resolvePropertyTargetLocked(*self, header);
    switch (property) {
    case kDipropBufferSize: {
        DWORD size = 0;
        std::memcpy(&size, static_cast<const std::uint8_t*>(data) + 16, sizeof(DWORD));
        self->bufferSize = std::min<DWORD>(size, 4096u);
        self->buffer.clear();
        self->bufferOverflowed = false;
        return kOk;
    }
    case kDipropAxisMode: {
        DWORD mode = 0;
        std::memcpy(&mode, static_cast<const std::uint8_t*>(data) + 16, sizeof(DWORD));
        self->axisMode = mode == kDiproppAxisModeRel ? kDiproppAxisModeRel : kDiproppAxisModeAbs;
        return kOk;
    }
    case kDipropRange: {
        LONG minimum = 0;
        LONG maximum = 0;
        std::memcpy(&minimum, static_cast<const std::uint8_t*>(data) + 16, sizeof(LONG));
        std::memcpy(&maximum, static_cast<const std::uint8_t*>(data) + 20, sizeof(LONG));
        if (minimum == static_cast<LONG>(kDipropNoMin)) minimum = 0;
        if (maximum == static_cast<LONG>(kDipropNoMax)) maximum = 65535;
        if (target == 0xFFFFFFFFu) {
            self->defaultAxisMin = minimum;
            self->defaultAxisMax = maximum;
            self->axisRanges.clear();
        } else {
            self->axisRanges[target] = AxisRange{minimum, maximum};
        }
        return kOk;
    }
    case kDipropDeadzone:
    case kDipropSaturation: {
        DWORD value = 0;
        std::memcpy(&value, static_cast<const std::uint8_t*>(data) + 16, sizeof(DWORD));
        self->dwordProps[propertyKey(property, target)] = value;
        return kOk;
    }
    case kDipropGranularity:
        return kOk;
    default:
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: IDirectInputDevice8::SetProperty unsupported prop=%u\n",
                         property);
        }
        return kNotImplemented;
    }
}
extern "C" HRESULT WINAPI diDevAcquire(FakeDiObject* self) {
    if (self == nullptr) return kInvalidArg;
    pumpSdlInput();
    if (self->inputType == kInputController &&
        !hostControllerReadByInstance(self->controllerInstanceId, nullptr, nullptr)) {
        return kInputLost;
    }
    std::lock_guard lock(g_diMu);
    self->acquired = true;
    initializeBufferedValuesLocked(*self);
    if (self->inputType == kInputMouse && (self->coopFlags & 0x1u) != 0) {
        setSdlRelativeMouseMode(true);
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevUnacquire(FakeDiObject* self) {
    if (self == nullptr) return kInvalidArg;
    {
        std::lock_guard lock(g_diMu);
        self->acquired = false;
        self->buffer.clear();
        self->bufferOverflowed = false;
    }
    if (self->inputType == kInputMouse) {
        setSdlRelativeMouseMode(false);
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevGetDeviceState(FakeDiObject* self, DWORD cbData, void* data) {
    if (self == nullptr) return kInvalidArg;
    pumpSdlInput();
    if (data != nullptr && cbData > 0) {
        std::memset(data, 0, cbData);
    }
    if (data == nullptr || cbData == 0) {
        return kOk;
    }
    std::lock_guard lock(g_diMu);
    if (self->inputType == kInputKeyboard) {
        std::uint8_t dik[256]{};
        readSdlKeyboardDik(dik);
        auto* out = static_cast<std::uint8_t*>(data);
        for (const DataObject& object : self->objects) {
            if (object.kind != kObjectKey) continue;
            const DWORD index = object.instance <= 255 ? object.instance : object.offset;
            if (index < 256) {
                writeObjectValue(object, dik[index], out, cbData);
            }
        }
        return kOk;
    }
    if (self->inputType == kInputMouse) {
        if (!self->acquired) {
            return kOk;
        }
        std::int32_t dx = 0, dy = 0, dz = 0;
        std::uint8_t buttons[8]{};
        consumeSdlMouseState(&dx, &dy, &dz, buttons);
        auto* out = static_cast<std::uint8_t*>(data);
        for (const DataObject& object : self->objects) {
            if (object.kind == kObjectAxisX) {
                writeObjectValue(object, static_cast<DWORD>(dx), out, cbData);
            } else if (object.kind == kObjectAxisY) {
                writeObjectValue(object, static_cast<DWORD>(dy), out, cbData);
            } else if (object.kind == kObjectAxisZ) {
                writeObjectValue(object, static_cast<DWORD>(dz), out, cbData);
            } else if (object.kind == kObjectButton && object.instance < 8) {
                writeObjectValue(object, buttons[object.instance], out, cbData);
            }
        }
        return kOk;
    }
    if (self->inputType == kInputController) {
        HostControllerState state;
        if (!hostControllerReadByInstance(self->controllerInstanceId, nullptr, &state)) {
            return kUnplugged;
        }
        auto* out = static_cast<std::uint8_t*>(data);
        for (const DataObject& object : self->objects) {
            DWORD value = 0;
            if (controllerValueForObject(*self, object, state, value)) {
                writeObjectValue(object, value, out, cbData);
            }
        }
        return kOk;
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevGetDeviceData(FakeDiObject* self, DWORD cbObjectData, void* data,
                                             DWORD* inOut, DWORD flags) {
    (void)cbObjectData;
    (void)flags;
    if (self == nullptr || inOut == nullptr) return kInvalidArg;
    pumpSdlInput();
    std::lock_guard lock(g_diMu);
    if (data == nullptr) {
        *inOut = 0;
        return kInvalidArg;
    }
    DWORD capacity = *inOut;
    const DWORD available = static_cast<DWORD>(self->buffer.size());
    const DWORD count = std::min(capacity, available);
    auto* out = static_cast<DiDeviceObjectData*>(data);
    for (DWORD i = 0; i < count; ++i) {
        const BufferedEvent& event = self->buffer[static_cast<std::size_t>(i)];
        out[i] = DiDeviceObjectData{event.offset, event.data, event.time, event.sequence, 0};
    }
    if ((flags & kDigddPeek) == 0) {
        for (DWORD i = 0; i < count; ++i) {
            self->buffer.pop_front();
        }
    }
    *inOut = count;
    if (self->bufferOverflowed) {
        if ((flags & kDigddPeek) == 0 && self->buffer.empty()) {
            self->bufferOverflowed = false;
        }
        return kFalseS;
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevSetDataFormat(FakeDiObject* self, const void* format) {
    if (self == nullptr) return kInvalidArg;
    std::lock_guard lock(g_diMu);
    parseDataFormat(*self, format);
    initializeBufferedValuesLocked(*self);
    return kOk;
}
extern "C" HRESULT WINAPI diDevSetEventNotification(FakeDiObject*, void*) { return kOk; }
extern "C" HRESULT WINAPI diDevSetCooperativeLevel(FakeDiObject* self, void* hwnd, DWORD flags) {
    if (self == nullptr) return kInvalidArg;
    self->coopFlags = flags;
    if (traceEnabled()) {
        std::fprintf(stderr,
                     "linvx: IDirectInputDevice8::SetCooperativeLevel(type=%d hwnd=%p flags=0x%x)\n",
                     self->inputType, hwnd, flags);
    }
    if (self->inputType == kInputMouse) {
        setSdlRelativeMouseMode(self->acquired && (flags & 0x1u) != 0);
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevGetObjectInfo(FakeDiObject* self, void* info, DWORD obj,
                                             DWORD how) {
    if (self == nullptr || info == nullptr) return kInvalidArg;
    DWORD declared = 0;
    std::memcpy(&declared, info, sizeof(declared));
    if (declared < sizeof(DWORD)) return kInvalidArg;
    std::lock_guard lock(g_diMu);
    const DataObject* object = nullptr;
    if (how == kDiphByOffset) {
        object = findObjectByOffset(*self, obj);
    } else if (how == kDiphById) {
        object = findObjectByType(*self, obj);
    } else if (!self->objects.empty()) {
        object = &self->objects.front();
    }
    if (object == nullptr) return kNotFound;
    const GuidBytes* guid = guidForKind(object->kind);
    const std::string name = objectName(*self, *object);
    if (self->unicode) {
        DiDeviceObjectInstanceW out{};
        out.size = sizeof(out);
        if (guid != nullptr) std::memcpy(out.guidType, guid->data(), 16);
        out.offset = object->offset;
        out.type = object->type;
        out.flags = object->flags;
        fillWide(out.name, 260, name);
        std::memcpy(info, &out, std::min<std::size_t>(declared, sizeof(out)));
    } else {
        DiDeviceObjectInstanceA out{};
        out.size = sizeof(out);
        if (guid != nullptr) std::memcpy(out.guidType, guid->data(), 16);
        out.offset = object->offset;
        out.type = object->type;
        out.flags = object->flags;
        fillAscii(out.name, 260, name);
        std::memcpy(info, &out, std::min<std::size_t>(declared, sizeof(out)));
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevGetDeviceInfo(FakeDiObject* self, void* info) {
    if (self == nullptr || info == nullptr) return kInvalidArg;
    DWORD declared = 0;
    std::memcpy(&declared, info, sizeof(declared));
    if (declared < sizeof(DWORD)) return kInvalidArg;
    std::lock_guard lock(g_diMu);
    if (self->unicode) {
        DiDeviceInstanceW out{};
        fillDeviceInstanceW(out, *self);
        out.size = declared;
        std::memcpy(info, &out, std::min<std::size_t>(declared, sizeof(out)));
    } else {
        DiDeviceInstanceA out{};
        fillDeviceInstanceA(out, *self);
        out.size = declared;
        std::memcpy(info, &out, std::min<std::size_t>(declared, sizeof(out)));
    }
    return kOk;
}
extern "C" HRESULT WINAPI diDevRunControlPanel(FakeDiObject*, void*, DWORD) { return kOk; }
extern "C" HRESULT WINAPI diDevInitialize(FakeDiObject*, void*, DWORD, const void*) { return kOk; }
extern "C" HRESULT WINAPI diDevCreateEffect(FakeDiObject*, const void*, const void*, void**, void*) {
    return kNotImplemented;
}
extern "C" HRESULT WINAPI diDevEnumEffects(FakeDiObject*, void*, void*, DWORD) { return kOk; }
extern "C" HRESULT WINAPI diDevGetEffectInfo(FakeDiObject*, void*, const void*) { return kNotFound; }
extern "C" HRESULT WINAPI diDevGetForceFeedbackState(FakeDiObject*, DWORD* out) {
    if (out != nullptr) *out = 0;
    return kOk;
}
extern "C" HRESULT WINAPI diDevSendForceFeedbackCommand(FakeDiObject*, DWORD) { return kNotImplemented; }
extern "C" HRESULT WINAPI diDevEnumCreatedEffectObjects(FakeDiObject*, void*, void*, DWORD) {
    return kOk;
}
extern "C" HRESULT WINAPI diDevEscape(FakeDiObject*, void*) { return kNotImplemented; }
extern "C" HRESULT WINAPI diDevPoll(FakeDiObject* self) {
    (void)self;
    pumpSdlInput();
    return kOk;
}
extern "C" HRESULT WINAPI diDevSendDeviceData(FakeDiObject*, DWORD, const void*, DWORD*, DWORD) {
    return kNotImplemented;
}
extern "C" HRESULT WINAPI diDevEnumEffectsInFile(FakeDiObject*, const void*, void*, void*, DWORD) {
    return kOk;
}
extern "C" HRESULT WINAPI diDevWriteEffectToFile(FakeDiObject*, const void*, DWORD, const void*,
                                                 DWORD) {
    return kOk;
}
extern "C" HRESULT WINAPI diDevBuildActionMap(FakeDiObject*, void*, const void*, DWORD) {
    return kNotImplemented;
}
extern "C" HRESULT WINAPI diDevSetActionMap(FakeDiObject*, void*, const void*, DWORD) {
    return kNotImplemented;
}
extern "C" HRESULT WINAPI diDevGetImageInfo(FakeDiObject*, void*) { return kNotFound; }

void* diDeviceTable() {
    static void** table = [] {
        auto* t = new void*[32]();
        t[0] = reinterpret_cast<void*>(&diQueryInterface);
        t[1] = reinterpret_cast<void*>(&diAddRef);
        t[2] = reinterpret_cast<void*>(&diRelease);
        t[3] = reinterpret_cast<void*>(&diDevGetCapabilities);
        t[4] = reinterpret_cast<void*>(&diDevEnumObjects);
        t[5] = reinterpret_cast<void*>(&diDevGetProperty);
        t[6] = reinterpret_cast<void*>(&diDevSetProperty);
        t[7] = reinterpret_cast<void*>(&diDevAcquire);
        t[8] = reinterpret_cast<void*>(&diDevUnacquire);
        t[9] = reinterpret_cast<void*>(&diDevGetDeviceState);
        t[10] = reinterpret_cast<void*>(&diDevGetDeviceData);
        t[11] = reinterpret_cast<void*>(&diDevSetDataFormat);
        t[12] = reinterpret_cast<void*>(&diDevSetEventNotification);
        t[13] = reinterpret_cast<void*>(&diDevSetCooperativeLevel);
        t[14] = reinterpret_cast<void*>(&diDevGetObjectInfo);
        t[15] = reinterpret_cast<void*>(&diDevGetDeviceInfo);
        t[16] = reinterpret_cast<void*>(&diDevRunControlPanel);
        t[17] = reinterpret_cast<void*>(&diDevInitialize);
        t[18] = reinterpret_cast<void*>(&diDevCreateEffect);
        t[19] = reinterpret_cast<void*>(&diDevEnumEffects);
        t[20] = reinterpret_cast<void*>(&diDevGetEffectInfo);
        t[21] = reinterpret_cast<void*>(&diDevGetForceFeedbackState);
        t[22] = reinterpret_cast<void*>(&diDevSendForceFeedbackCommand);
        t[23] = reinterpret_cast<void*>(&diDevEnumCreatedEffectObjects);
        t[24] = reinterpret_cast<void*>(&diDevEscape);
        t[25] = reinterpret_cast<void*>(&diDevPoll);
        t[26] = reinterpret_cast<void*>(&diDevSendDeviceData);
        t[27] = reinterpret_cast<void*>(&diDevEnumEffectsInFile);
        t[28] = reinterpret_cast<void*>(&diDevWriteEffectToFile);
        t[29] = reinterpret_cast<void*>(&diDevBuildActionMap);
        t[30] = reinterpret_cast<void*>(&diDevSetActionMap);
        t[31] = reinterpret_cast<void*>(&diDevGetImageInfo);
        return t;
    }();
    return table;
}

void* diInputTable() {
    static void** table = [] {
        auto* t = new void*[11]();
        t[0] = reinterpret_cast<void*>(&diQueryInterface);
        t[1] = reinterpret_cast<void*>(&diAddRef);
        t[2] = reinterpret_cast<void*>(&diRelease);
        t[3] = reinterpret_cast<void*>(&diCreateDevice);
        t[4] = reinterpret_cast<void*>(&diEnumDevices);
        t[5] = reinterpret_cast<void*>(&diGetDeviceStatus);
        t[6] = reinterpret_cast<void*>(&diRunControlPanel);
        t[7] = reinterpret_cast<void*>(&diInitialize);
        t[8] = reinterpret_cast<void*>(&diFindDevice);
        t[9] = reinterpret_cast<void*>(&diEnumDevicesBySemantics);
        t[10] = reinterpret_cast<void*>(&diConfigureDevices);
        return t;
    }();
    return table;
}

extern "C" HRESULT WINAPI DirectInput8Create(void*, DWORD, const void* riid, void** out, void*) {
    if (out == nullptr) return kInvalidArg;
    auto* object = makeDiObject(1);
    object->vtable = static_cast<void**>(diInputTable());
    object->unicode = guidEquals(riid, kIidDirectInput8W);
    *out = object;
    return kOk;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void notifyHostInputEvent(const HostInputEvent& event) {
    std::lock_guard lock(g_diMu);
    for (FakeDiObject* self : g_liveDevices) {
        if (self == nullptr || !self->acquired || self->bufferSize == 0) continue;

        if (self->inputType == kInputKeyboard) {
            if (event.type != HostInputEventType::KeyDown &&
                event.type != HostInputEventType::KeyUp) {
                continue;
            }
            const keymap::KeyMapping mapping =
                keymap::fromSdlScancode(static_cast<int>(event.which));
            if (mapping.dik == 0) continue;
            const DWORD value = event.type == HostInputEventType::KeyDown ? 0x80u : 0x00u;
            for (const DataObject& object : self->objects) {
                if (object.kind != kObjectKey) continue;
                const DWORD index = object.instance <= 255 ? object.instance : object.offset;
                if (index == mapping.dik) {
                    pushBufferedEventLocked(*self, object.offset, value, event.timeMs);
                }
            }
            continue;
        }

        if (self->inputType == kInputMouse) {
            if (event.type == HostInputEventType::MouseMove) {
                if (event.a != 0) {
                    if (const DataObject* object = findObject(*self, kObjectAxisX, 0)) {
                        pushBufferedEventLocked(*self, object->offset,
                                                static_cast<DWORD>(event.a), event.timeMs);
                    }
                }
                if (event.b != 0) {
                    if (const DataObject* object = findObject(*self, kObjectAxisY, 0)) {
                        pushBufferedEventLocked(*self, object->offset,
                                                static_cast<DWORD>(event.b), event.timeMs);
                    }
                }
            } else if (event.type == HostInputEventType::MouseButtonDown ||
                       event.type == HostInputEventType::MouseButtonUp) {
                for (const DataObject& object : self->objects) {
                    if (object.kind == kObjectButton && object.instance == event.which) {
                        const DWORD value =
                            event.type == HostInputEventType::MouseButtonDown ? 0x80u : 0x00u;
                        pushBufferedEventLocked(*self, object.offset, value, event.timeMs);
                        break;
                    }
                }
            } else if (event.type == HostInputEventType::MouseWheel && event.a != 0) {
                if (const DataObject* object = findObject(*self, kObjectAxisZ, 0)) {
                    pushBufferedEventLocked(*self, object->offset,
                                            static_cast<DWORD>(event.a), event.timeMs);
                }
            }
            continue;
        }

        if (self->inputType == kInputController) {
            if (event.type != HostInputEventType::ControllerAxis &&
                event.type != HostInputEventType::ControllerButtonDown &&
                event.type != HostInputEventType::ControllerButtonUp) {
                continue;
            }
            if (self->controllerInstanceId != event.which) continue;
            HostControllerState state;
            if (!hostControllerReadByInstance(self->controllerInstanceId, nullptr, &state)) {
                continue;
            }
            if (self->lastBufferedValues.size() != self->objects.size()) {
                self->lastBufferedValues.assign(self->objects.size(), 0);
            }
            for (std::size_t i = 0; i < self->objects.size(); ++i) {
                DWORD value = 0;
                if (!controllerValueForObject(*self, self->objects[i], state, value)) continue;
                if (value != self->lastBufferedValues[i]) {
                    self->lastBufferedValues[i] = value;
                    pushBufferedEventLocked(*self, self->objects[i].offset, value, event.timeMs);
                }
            }
        }
    }
}

void* resolveDinput8(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"DirectInput8Create", fnPtr(&DirectInput8Create)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
