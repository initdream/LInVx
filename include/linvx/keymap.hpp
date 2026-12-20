#pragma once

#include <cstdint>

namespace linvx::keymap {

struct KeyMapping {
    std::uint8_t baseScan = 0;
    std::uint8_t dik = 0;
    std::uint16_t vk = 0;
    bool extended = false;
};

// Convert an SDL_Scancode value (kept as int to avoid requiring SDL here).
KeyMapping fromSdlScancode(int sdlScancode);

// Reverse lookup for MapVirtualKey / GetKeyNameText helpers.
std::uint16_t vkFromScan(std::uint8_t baseScan, bool extended);
std::uint8_t scanFromVk(std::uint16_t vk, bool* extended = nullptr);
const char* nameFromScan(std::uint8_t baseScan, bool extended);

// Fixed-US-layout character translation for ToUnicodeEx/ToAsciiEx.
int characterFromVk(std::uint16_t vk, bool shift, bool capsLock, bool numLock, bool ctrl,
                    bool alt);

} // namespace linvx::keymap
