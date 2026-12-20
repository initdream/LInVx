#include "linvx/keymap.hpp"

#include <cstddef>

namespace linvx::keymap {
namespace {

struct Entry {
    std::uint16_t sdl = 0;
    std::uint8_t baseScan = 0;
    std::uint16_t vk = 0;
    bool extended = false;
};

constexpr Entry kEntries[] = {
    // Main typing block.
    {4, 0x1E, 'A', false}, {5, 0x30, 'B', false}, {6, 0x2E, 'C', false},
    {7, 0x20, 'D', false}, {8, 0x12, 'E', false}, {9, 0x21, 'F', false},
    {10, 0x22, 'G', false}, {11, 0x23, 'H', false}, {12, 0x17, 'I', false},
    {13, 0x24, 'J', false}, {14, 0x25, 'K', false}, {15, 0x26, 'L', false},
    {16, 0x32, 'M', false}, {17, 0x31, 'N', false}, {18, 0x18, 'O', false},
    {19, 0x19, 'P', false}, {20, 0x10, 'Q', false}, {21, 0x13, 'R', false},
    {22, 0x1F, 'S', false}, {23, 0x14, 'T', false}, {24, 0x16, 'U', false},
    {25, 0x2F, 'V', false}, {26, 0x11, 'W', false}, {27, 0x2D, 'X', false},
    {28, 0x15, 'Y', false}, {29, 0x2C, 'Z', false},

    {30, 0x02, '1', false}, {31, 0x03, '2', false}, {32, 0x04, '3', false},
    {33, 0x05, '4', false}, {34, 0x06, '5', false}, {35, 0x07, '6', false},
    {36, 0x08, '7', false}, {37, 0x09, '8', false}, {38, 0x0A, '9', false},
    {39, 0x0B, '0', false},

    {40, 0x1C, 0x0D, false}, // Return
    {41, 0x01, 0x1B, false}, // Escape
    {42, 0x0E, 0x08, false}, // Backspace
    {43, 0x0F, 0x09, false}, // Tab
    {44, 0x39, 0x20, false},
    {45, 0x0C, 0xBD, false}, // -
    {46, 0x0D, 0xBB, false}, // =
    {47, 0x1A, 0xDB, false}, // [
    {48, 0x1B, 0xDD, false}, // ]
    {49, 0x2B, 0xDC, false}, // backslash
    {50, 0x2B, 0xDC, false}, // non-US hash (same physical position)
    {51, 0x27, 0xBA, false}, // ;
    {52, 0x28, 0xDE, false}, // '
    {53, 0x29, 0xC0, false}, // `
    {54, 0x33, 0xBC, false}, // ,
    {55, 0x34, 0xBE, false}, // .
    {56, 0x35, 0xBF, false}, // /
    {57, 0x3A, 0x14, false}, // Caps Lock

    {58, 0x3B, 0x70, false}, {59, 0x3C, 0x71, false}, {60, 0x3D, 0x72, false},
    {61, 0x3E, 0x73, false}, {62, 0x3F, 0x74, false}, {63, 0x40, 0x75, false},
    {64, 0x41, 0x76, false}, {65, 0x42, 0x77, false}, {66, 0x43, 0x78, false},
    {67, 0x44, 0x79, false}, {68, 0x57, 0x7A, false}, {69, 0x58, 0x7B, false},

    {70, 0x37, 0x2C, true},  // Print Screen / SysRq
    {71, 0x46, 0x91, false}, // Scroll Lock
    {72, 0x45, 0x13, true},  // Pause
    {73, 0x52, 0x2D, true},  // Insert
    {74, 0x47, 0x24, true},  // Home
    {75, 0x49, 0x21, true},  // Page Up
    {76, 0x53, 0x2E, true},  // Delete
    {77, 0x4F, 0x23, true},  // End
    {78, 0x51, 0x22, true},  // Page Down
    {79, 0x4D, 0x27, true},  // Right
    {80, 0x4B, 0x25, true},  // Left
    {81, 0x50, 0x28, true},  // Down
    {82, 0x48, 0x26, true},  // Up

    {83, 0x45, 0x90, false}, // Num Lock
    {84, 0x35, 0x6F, true},  // Keypad /
    {85, 0x37, 0x6A, false}, // Keypad *
    {86, 0x4A, 0x6D, false}, // Keypad -
    {87, 0x4E, 0x6B, false}, // Keypad +
    {88, 0x1C, 0x0D, true},  // Keypad Enter
    {89, 0x4F, 0x61, false}, {90, 0x50, 0x62, false}, {91, 0x51, 0x63, false},
    {92, 0x4B, 0x64, false}, {93, 0x4C, 0x65, false}, {94, 0x4D, 0x66, false},
    {95, 0x47, 0x67, false}, {96, 0x48, 0x68, false}, {97, 0x49, 0x69, false},
    {98, 0x52, 0x60, false}, {99, 0x53, 0x6E, false}, // Keypad 0..9, .

    {100, 0x56, 0xE2, false}, // ISO extra key
    {101, 0x5D, 0x5D, true},  // Application / Menu
    {103, 0x0D, 0xBB, true},  // Keypad =
    {104, 0x64, 0x7C, false}, {105, 0x65, 0x7D, false}, {106, 0x66, 0x7E, false},
    {107, 0x67, 0x7F, false}, {108, 0x68, 0x80, false}, {109, 0x69, 0x81, false},
    {110, 0x6A, 0x82, false}, {111, 0x6B, 0x83, false}, {112, 0x6C, 0x84, false},
    {113, 0x6D, 0x85, false}, {114, 0x6E, 0x86, false}, {115, 0x76, 0x87, false},
    {117, 0x00, 0x2F, false}, // Help
    {119, 0x00, 0x29, false}, // Select
    {133, 0x33, 0xBC, true},  // Keypad comma

    // Volume / media / browser / AC keys (VK-only; no standard DIK scan code).
    {127, 0x00, 0xAD, false}, {128, 0x00, 0xAF, false}, {129, 0x00, 0xAE, false},
    {258, 0x00, 0xB0, false}, {259, 0x00, 0xB1, false}, {260, 0x00, 0xB2, false},
    {261, 0x00, 0xB3, false}, {262, 0x00, 0xAD, false}, {263, 0x00, 0xB5, false},
    {264, 0x00, 0xAC, false}, {265, 0x00, 0xB4, false}, {266, 0x00, 0xB7, false},
    {267, 0x00, 0xB6, false}, {268, 0x00, 0xAA, false}, {269, 0x00, 0xAC, false},
    {270, 0x00, 0xA6, false}, {271, 0x00, 0xA7, false}, {272, 0x00, 0xA9, false},
    {273, 0x00, 0xA8, false}, {274, 0x00, 0xAB, false}, {282, 0x00, 0x5F, false},
    {283, 0x00, 0xB6, false}, {284, 0x00, 0xB7, false},

    // Modifier keys. Right-side keys are extended; Enter/LCtrl are not.
    {224, 0x1D, 0xA2, false}, // Left Ctrl
    {225, 0x2A, 0xA0, false}, // Left Shift
    {226, 0x38, 0xA4, false}, // Left Alt
    {227, 0x5B, 0x5B, true},  // Left Windows
    {228, 0x1D, 0xA3, true},  // Right Ctrl
    {229, 0x36, 0xA1, false}, // Right Shift
    {230, 0x38, 0xA5, true},  // Right Alt
    {231, 0x5C, 0x5C, true},  // Right Windows
};

constexpr std::uint8_t dikFor(const Entry& entry) {
    if (entry.baseScan == 0) {
        return 0;
    }
    return static_cast<std::uint8_t>(entry.baseScan | (entry.extended ? 0x80u : 0u));
}

const Entry* findSdl(int sdlScancode) {
    for (const Entry& entry : kEntries) {
        if (entry.sdl == sdlScancode) {
            return &entry;
        }
    }
    return nullptr;
}

} // namespace

KeyMapping fromSdlScancode(int sdlScancode) {
    const Entry* entry = findSdl(sdlScancode);
    if (entry == nullptr) {
        return {};
    }
    return KeyMapping{entry->baseScan, dikFor(*entry), entry->vk, entry->extended};
}

std::uint16_t vkFromScan(std::uint8_t baseScan, bool extended) {
    const std::uint8_t wantedBase = static_cast<std::uint8_t>(baseScan & 0x7Fu);
    for (const Entry& entry : kEntries) {
        if (entry.baseScan == wantedBase && entry.extended == extended) {
            return entry.vk;
        }
    }
    return 0;
}

std::uint8_t scanFromVk(std::uint16_t vk, bool* extended) {
    if (extended != nullptr) {
        *extended = false;
    }
    for (const Entry& entry : kEntries) {
        if (entry.vk == vk && entry.baseScan != 0) {
            if (extended != nullptr) {
                *extended = entry.extended;
            }
            return entry.baseScan;
        }
    }
    return 0;
}

const char* nameFromScan(std::uint8_t baseScan, bool extended) {
    const std::uint16_t vk = vkFromScan(baseScan, extended);
    static constexpr const char* kLetters[] = {
        "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
        "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
    };
    if (vk >= 'A' && vk <= 'Z') {
        return kLetters[vk - 'A'];
    }
    switch (vk) {
    case 0x08: return "Backspace";
    case 0x09: return "Tab";
    case 0x0D: return "Enter";
    case 0x10: return "Shift";
    case 0x11: return "Ctrl";
    case 0x12: return "Alt";
    case 0x13: return "Pause";
    case 0x14: return "Caps Lock";
    case 0x1B: return "Escape";
    case 0x20: return "Space";
    case 0x21: return "Page Up";
    case 0x22: return "Page Down";
    case 0x23: return "End";
    case 0x24: return "Home";
    case 0x25: return "Left";
    case 0x26: return "Up";
    case 0x27: return "Right";
    case 0x28: return "Down";
    case 0x2C: return "Print Screen";
    case 0x2D: return "Insert";
    case 0x2E: return "Delete";
    case 0x2F: return "Help";
    case 0x5B: return "Left Windows";
    case 0x5C: return "Right Windows";
    case 0x5D: return "Applications";
    case 0x5F: return "Sleep";
    case 0x6A: return "Multiply";
    case 0x6B: return "Add";
    case 0x6C: return "Separator";
    case 0x6D: return "Subtract";
    case 0x6E: return "Decimal";
    case 0x6F: return "Divide";
    case 0x90: return "Num Lock";
    case 0x91: return "Scroll Lock";
    case 0xBA: return ";";
    case 0xBB: return "=";
    case 0xBC: return ",";
    case 0xBD: return "-";
    case 0xBE: return ".";
    case 0xBF: return "/";
    case 0xC0: return "`";
    case 0xDB: return "[";
    case 0xDC: return "\\";
    case 0xDD: return "]";
    case 0xDE: return "'";
    case 0xE2: return "\\";
    default:
        if (vk >= '0' && vk <= '9') {
            static constexpr const char* kDigits[] = {
                "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
            };
            return kDigits[vk - '0'];
        }
        if (vk >= 0x70 && vk <= 0x87) {
            static constexpr const char* kFunctionKeys[] = {
                "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10",
                "F11", "F12", "F13", "F14", "F15", "F16", "F17", "F18", "F19",
                "F20", "F21", "F22", "F23", "F24",
            };
            return kFunctionKeys[vk - 0x70];
        }
        if (vk >= 0x60 && vk <= 0x69) {
            static constexpr const char* kNumPad[] = {
                "Numpad 0", "Numpad 1", "Numpad 2", "Numpad 3", "Numpad 4",
                "Numpad 5", "Numpad 6", "Numpad 7", "Numpad 8", "Numpad 9",
            };
            return kNumPad[vk - 0x60];
        }
        return "";
    }
}

int characterFromVk(std::uint16_t vk, bool shift, bool capsLock, bool numLock, bool ctrl,
                    bool alt) {
    if (vk >= 'A' && vk <= 'Z') {
        char c = static_cast<char>('A' + (vk - 'A'));
        const bool upper = shift != capsLock;
        if (!upper) c = static_cast<char>(c - 'A' + 'a');
        if (ctrl) return static_cast<int>(c & 0x1F);
        if (alt) return 0;
        return static_cast<unsigned char>(c);
    }

    bool shifted = shift;
    char base = 0;
    char upper = 0;
    switch (vk) {
    case 0x20: return ' ';
    case 0x0D: return '\r';
    case 0x09: return '\t';
    case 0x08: return '\b';
    case 0x1B: return 0x1B;
    case '0': base = '0'; upper = ')'; break;
    case '1': base = '1'; upper = '!'; break;
    case '2': base = '2'; upper = '@'; break;
    case '3': base = '3'; upper = '#'; break;
    case '4': base = '4'; upper = '$'; break;
    case '5': base = '5'; upper = '%'; break;
    case '6': base = '6'; upper = '^'; break;
    case '7': base = '7'; upper = '&'; break;
    case '8': base = '8'; upper = '*'; break;
    case '9': base = '9'; upper = '('; break;
    case 0xBD: base = '-'; upper = '_'; break;
    case 0xBB: base = '='; upper = '+'; break;
    case 0xDB: base = '['; upper = '{'; break;
    case 0xDD: base = ']'; upper = '}'; break;
    case 0xDC: base = '\\'; upper = '|'; break;
    case 0xBA: base = ';'; upper = ':'; break;
    case 0xDE: base = '\''; upper = '"'; break;
    case 0xC0: base = '`'; upper = '~'; break;
    case 0xBC: base = ','; upper = '<'; break;
    case 0xBE: base = '.'; upper = '>'; break;
    case 0xBF: base = '/'; upper = '?'; break;
    case 0x6A: return '*';
    case 0x6B: return '+';
    case 0x6D: return '-';
    case 0x6E: return '.';
    case 0x6F: return '/';
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64:
    case 0x65: case 0x66: case 0x67: case 0x68: case 0x69:
        return numLock ? static_cast<int>('0' + (vk - 0x60)) : 0;
    default:
        return 0;
    }
    if (alt) return 0;
    return static_cast<unsigned char>(shifted ? upper : base);
}

} // namespace linvx::keymap
