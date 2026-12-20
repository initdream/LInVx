#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace linvx {

struct DataDirectory {
    std::uint32_t rva = 0;
    std::uint32_t size = 0;
    [[nodiscard]] bool present() const noexcept { return rva != 0 && size != 0; }
};

// Data directory indices (IMAGE_DIRECTORY_ENTRY_*).
inline constexpr std::size_t kDirExport = 0;
inline constexpr std::size_t kDirImport = 1;
inline constexpr std::size_t kDirReloc = 5;
inline constexpr std::size_t kDirTls = 9;
inline constexpr std::size_t kDirDelayImport = 13;

inline constexpr std::uint16_t kMachineI386 = 0x014c;
inline constexpr std::uint16_t kMagicPe32 = 0x010b;
inline constexpr std::uint16_t kMagicPe32Plus = 0x020b;

struct Section {
    std::string name;
    std::uint32_t virtualSize = 0;
    std::uint32_t virtualAddress = 0;
    std::uint32_t sizeOfRawData = 0;
    std::uint32_t pointerToRawData = 0;
    std::uint32_t characteristics = 0;
};

struct ImportFunction {
    std::optional<std::string> name;      // nullopt when imported by ordinal
    std::optional<std::uint16_t> ordinal; // set when imported by ordinal
    std::uint16_t hint = 0;
    [[nodiscard]] bool byOrdinal() const noexcept { return ordinal.has_value(); }
};

struct ImportLibrary {
    std::string dll;
    bool delay = false;
    std::vector<ImportFunction> functions;
    std::uint32_t firstThunkRva = 0;      // IAT, patched at bind time
    std::uint32_t originalFirstThunkRva = 0; // ILT (names/ordinals)
};

struct ExportFunction {
    std::optional<std::string> name;
    std::uint32_t ordinal = 0; // absolute ordinal (Base + index)
    std::uint32_t rva = 0;
    std::optional<std::string> forwarder; // set when this slot forwards ("OTHERDLL.Func")
};

struct TlsInfo {
    std::uint32_t startAddressOfRawData = 0; // VA
    std::uint32_t endAddressOfRawData = 0;   // VA
    std::uint32_t addressOfIndex = 0;        // VA
    std::uint32_t addressOfCallBacks = 0;    // VA
    std::uint32_t sizeOfZeroFill = 0;
    std::uint32_t characteristics = 0;
    std::vector<std::uint32_t> callbackRvas; // AddressOfCallBacks entries, as RVAs
};

struct ImageInfo {
    std::uint16_t machine = 0;
    std::uint16_t numberOfSections = 0;
    std::uint32_t timestamp = 0;
    bool isExecutable = false;
    bool isDll = false;
    bool is32BitMachine = false;

    std::uint32_t entryPointRva = 0;
    std::uint32_t baseOfCode = 0;
    std::uint32_t baseOfData = 0;
    std::uint32_t imageBase = 0;
    std::uint32_t sectionAlignment = 0;
    std::uint32_t fileAlignment = 0;
    std::uint32_t sizeOfImage = 0;
    std::uint32_t sizeOfHeaders = 0;
    std::uint32_t checksum = 0;
    std::uint16_t subsystem = 0;
    std::uint16_t dllCharacteristics = 0;

    std::vector<Section> sections;
    std::array<DataDirectory, 16> directories{};

    std::vector<ImportLibrary> imports;
    std::vector<ExportFunction> exports;
    std::optional<TlsInfo> tls;

    // RVA -> file offset, or nullopt when the RVA is not backed by file data.
    [[nodiscard]] std::optional<std::size_t> rvaToOffset(std::uint32_t rva) const;
};

// Parse a PE32 (i386) image. PE32+ (x86-64) images are rejected with a
// descriptive error: LInVx targets 32-bit executables only.
[[nodiscard]] std::expected<ImageInfo, std::string> parsePe32(std::span<const std::byte> bytes);

inline std::expected<ImageInfo, std::string> parsePe32(std::span<const unsigned char> bytes) {
    return parsePe32(std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()));
}

} // namespace linvx
