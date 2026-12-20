#include "linvx/pe32.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <utility>

namespace linvx {
namespace {

using Bytes = std::span<const std::byte>;

[[nodiscard]] bool inRange(Bytes bytes, std::size_t offset, std::size_t size) {
    return offset <= bytes.size() && size <= bytes.size() - offset;
}

template <typename T>
[[nodiscard]] std::optional<T> readAt(Bytes bytes, std::size_t offset) {
    if (!inRange(bytes, offset, sizeof(T))) {
        return std::nullopt;
    }
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

[[nodiscard]] std::optional<std::string> readCStringAtOffset(Bytes bytes, std::size_t offset) {
    if (offset >= bytes.size()) {
        return std::nullopt;
    }
    std::string out;
    for (std::size_t i = offset; i < bytes.size() && i < offset + 4096; ++i) {
        const char c = static_cast<char>(bytes[i]);
        if (c == '\0') {
            return out;
        }
        out.push_back(c);
    }
    return std::nullopt;
}

} // namespace

std::optional<std::size_t> ImageInfo::rvaToOffset(std::uint32_t rva) const {
    if (rva < sizeOfHeaders) {
        return rva;
    }
    for (const Section& s : sections) {
        const std::uint32_t span = std::max(s.virtualSize, s.sizeOfRawData);
        if (rva >= s.virtualAddress && rva < s.virtualAddress + span) {
            const std::uint32_t delta = rva - s.virtualAddress;
            if (delta >= s.sizeOfRawData) {
                return std::nullopt; // zero-fill tail is not in the file
            }
            return static_cast<std::size_t>(s.pointerToRawData + delta);
        }
    }
    return std::nullopt;
}

namespace {

[[nodiscard]] std::optional<std::string> readCStringAtRva(Bytes bytes, const ImageInfo& info,
                                                           std::uint32_t rva) {
    const auto offset = info.rvaToOffset(rva);
    if (!offset) {
        return std::nullopt;
    }
    return readCStringAtOffset(bytes, *offset);
}

template <typename T>
[[nodiscard]] std::optional<T> readAtRva(Bytes bytes, const ImageInfo& info, std::uint32_t rva) {
    const auto offset = info.rvaToOffset(rva);
    if (!offset) {
        return std::nullopt;
    }
    return readAt<T>(bytes, *offset);
}

[[nodiscard]] std::expected<std::vector<ImportFunction>, std::string>
parseThunks(Bytes bytes, const ImageInfo& info, std::uint32_t thunkRva, const std::string& dll) {
    std::vector<ImportFunction> functions;
    for (std::uint32_t index = 0; index < 1u << 20; ++index) {
        const auto thunk = readAtRva<std::uint32_t>(bytes, info, thunkRva + index * 4);
        if (!thunk) {
            return std::unexpected(std::format("import thunk table for {} runs past the image", dll));
        }
        if (*thunk == 0) {
            break;
        }
        ImportFunction fn;
        if ((*thunk & 0x80000000u) != 0) {
            fn.ordinal = static_cast<std::uint16_t>(*thunk & 0xffffu);
        } else {
            const auto hint = readAtRva<std::uint16_t>(bytes, info, *thunk);
            auto name = readCStringAtRva(bytes, info, *thunk + 2);
            if (!hint || !name) {
                return std::unexpected(std::format("import hint/name for {} is unreadable", dll));
            }
            fn.hint = *hint;
            fn.name = std::move(*name);
        }
        functions.push_back(std::move(fn));
    }
    return functions;
}

[[nodiscard]] std::expected<std::vector<ImportLibrary>, std::string>
parseImports(Bytes bytes, const ImageInfo& info, const DataDirectory& dir, bool delay) {
    std::vector<ImportLibrary> libraries;
    if (!dir.present()) {
        return libraries;
    }
    for (std::uint32_t index = 0; index < (1u << 16); ++index) {
        // Normal descriptors are 20 bytes:
        //   OriginalFirstThunk, TimeDateStamp, ForwarderChain, Name, FirstThunk.
        // Delay descriptors are 32 bytes (ImgDelayDescr):
        //   Attributes, Name, ModuleHandle, DelayImportAddressTable (IAT),
        //   DelayImportNameTable (INT), BoundDelayLoadTable, UnloadInformation, TimeStamp.
        // Their address fields may be stored as RVAs or VAs (Attributes bit 0);
        // normalize by range: a value at/above ImageBase is a VA.
        const std::uint32_t stride = delay ? 32u : 20u;
        const std::uint32_t rva = dir.rva + index * stride;
        const auto field = [&](std::uint32_t off) -> std::optional<std::uint32_t> {
            return readAtRva<std::uint32_t>(bytes, info, rva + off);
        };
        const auto toRva = [&](std::uint32_t value) {
            return value >= info.imageBase ? value - info.imageBase : value;
        };

        std::uint32_t offt = 0;
        std::uint32_t nameRva = 0;
        std::uint32_t ft = 0;
        if (delay) {
            const auto attributes = field(0);
            const auto name = field(4);
            const auto iat = field(12);
            const auto int_ = field(16);
            if (!attributes || !name || !iat || !int_) {
                return std::unexpected("delay import descriptor runs past the image");
            }
            if (*name == 0 && *iat == 0 && *int_ == 0) {
                break;
            }
            nameRva = toRva(*name);
            ft = toRva(*iat);
            offt = toRva(*int_);
        } else {
            const auto originalFirstThunk = field(0);
            const auto nameRaw = field(12);
            const auto firstThunk = field(16);
            if (!originalFirstThunk || !nameRaw || !firstThunk) {
                return std::unexpected("import descriptor runs past the image");
            }
            if (*originalFirstThunk == 0 && *nameRaw == 0 && *firstThunk == 0) {
                break;
            }
            offt = *originalFirstThunk;
            nameRva = *nameRaw;
            ft = *firstThunk;
        }

        auto dll = readCStringAtRva(bytes, info, nameRva);
        if (!dll) {
            return std::unexpected("import DLL name is unreadable");
        }
        auto functions = parseThunks(bytes, info, offt != 0 ? offt : ft, *dll);
        if (!functions) {
            return std::unexpected(functions.error());
        }
        libraries.push_back(ImportLibrary{std::move(*dll), delay, std::move(*functions), ft, offt});
    }
    return libraries;
}

[[nodiscard]] std::expected<std::vector<ExportFunction>, std::string>
parseExports(Bytes bytes, const ImageInfo& info, const DataDirectory& dir) {
    std::vector<ExportFunction> exports;
    if (!dir.present()) {
        return exports;
    }
    struct ExportDirectory {
        std::uint32_t characteristics, timeDateStamp, majorMinor, name, base, numberOfFunctions,
            numberOfNames, addressOfFunctions, addressOfNames, addressOfNameOrdinals;
    };
    const auto field = [&](std::uint32_t off) -> std::optional<std::uint32_t> {
        return readAtRva<std::uint32_t>(bytes, info, dir.rva + off);
    };
    const auto c0 = field(0), c1 = field(4), c2 = field(8), c3 = field(12), c4 = field(16);
    const auto c5 = field(20), c6 = field(24), c7 = field(28), c8 = field(32), c9 = field(36);
    if (!c0 || !c1 || !c2 || !c3 || !c4 || !c5 || !c6 || !c7 || !c8 || !c9) {
        return std::unexpected("export directory is unreadable");
    }
    const ExportDirectory header{*c0, *c1, *c2, *c3, *c4, *c5, *c6, *c7, *c8, *c9};

    exports.resize(header.numberOfFunctions);
    for (std::uint32_t i = 0; i < header.numberOfFunctions; ++i) {
        const auto rva = readAtRva<std::uint32_t>(bytes, info, header.addressOfFunctions + i * 4);
        if (!rva) {
            return std::unexpected("export function table runs past the image");
        }
        auto& fn = exports[i];
        fn.ordinal = header.base + i;
        fn.rva = *rva;
        if (*rva >= dir.rva && *rva < dir.rva + dir.size) {
            fn.forwarder = readCStringAtRva(bytes, info, *rva);
        }
    }
    for (std::uint32_t i = 0; i < header.numberOfNames; ++i) {
        const auto nameRva = readAtRva<std::uint32_t>(bytes, info, header.addressOfNames + i * 4);
        const auto ordinalIndex = readAtRva<std::uint16_t>(bytes, info, header.addressOfNameOrdinals + i * 2);
        if (!nameRva || !ordinalIndex || *ordinalIndex >= exports.size()) {
            return std::unexpected("export name table runs past the image");
        }
        exports[*ordinalIndex].name = readCStringAtRva(bytes, info, *nameRva);
    }
    return exports;
}

[[nodiscard]] std::expected<std::optional<TlsInfo>, std::string>
parseTls(Bytes bytes, const ImageInfo& info, const DataDirectory& dir) {
    if (!dir.present()) {
        return std::nullopt;
    }
    const auto field = [&](std::uint32_t off) -> std::uint32_t {
        return readAtRva<std::uint32_t>(bytes, info, dir.rva + off).value_or(0);
    };
    TlsInfo tls;
    tls.startAddressOfRawData = field(0);
    tls.endAddressOfRawData = field(4);
    tls.addressOfIndex = field(8);
    tls.addressOfCallBacks = field(12);
    tls.sizeOfZeroFill = field(16);
    tls.characteristics = field(20);

    if (tls.addressOfCallBacks != 0) {
        const std::uint32_t callbacksRva = tls.addressOfCallBacks - info.imageBase;
        for (std::uint32_t i = 0; i < 256; ++i) {
            const auto va = readAtRva<std::uint32_t>(bytes, info, callbacksRva + i * 4);
            if (!va || *va == 0) {
                break;
            }
            tls.callbackRvas.push_back(*va - info.imageBase);
        }
    }
    return tls;
}

} // namespace

std::expected<ImageInfo, std::string> parsePe32(Bytes bytes) {
    if (bytes.size() < 64) {
        return std::unexpected("file is too small to be a PE image");
    }
    const auto dosMagic = readAt<std::uint16_t>(bytes, 0);
    if (!dosMagic || *dosMagic != 0x5a4d) { // 'MZ'
        return std::unexpected("missing MZ signature");
    }
    const auto peOffsetRaw = readAt<std::int32_t>(bytes, 0x3c);
    if (!peOffsetRaw || *peOffsetRaw < 0) {
        return std::unexpected("missing e_lfanew in the DOS header");
    }
    const std::size_t pe = static_cast<std::size_t>(*peOffsetRaw);

    const auto signature = readAt<std::uint32_t>(bytes, pe);
    if (!signature || *signature != 0x00004550u) { // 'PE\0\0'
        return std::unexpected("missing PE signature");
    }
    const std::size_t fileHeader = pe + 4;
    const auto machine = readAt<std::uint16_t>(bytes, fileHeader);
    const auto numberOfSections = readAt<std::uint16_t>(bytes, fileHeader + 2);
    const auto timestamp = readAt<std::uint32_t>(bytes, fileHeader + 4);
    const auto sizeOfOptionalHeader = readAt<std::uint16_t>(bytes, fileHeader + 16);
    const auto characteristics = readAt<std::uint16_t>(bytes, fileHeader + 18);
    if (!machine || !numberOfSections || !timestamp || !sizeOfOptionalHeader || !characteristics) {
        return std::unexpected("truncated PE file header");
    }
    if (*machine == 0x8664) {
        return std::unexpected("PE32+ (x86-64) image: LInVx is a 32-bit (i386) loader");
    }
    if (*machine != kMachineI386) {
        return std::unexpected(std::format("unsupported machine {:#06x} (expected i386 {:#06x})",
                                           *machine, kMachineI386));
    }

    const std::size_t optional = fileHeader + 20;
    const auto magic = readAt<std::uint16_t>(bytes, optional);
    if (!magic) {
        return std::unexpected("missing optional header");
    }
    if (*magic == kMagicPe32Plus) {
        return std::unexpected("PE32+ optional header: LInVx is a 32-bit (PE32) loader");
    }
    if (*magic != kMagicPe32) {
        return std::unexpected(std::format("bad optional header magic {:#06x} (expected PE32 {:#06x})",
                                           *magic, kMagicPe32));
    }
    if (*sizeOfOptionalHeader < 96) {
        return std::unexpected("PE32 optional header is too small");
    }

    ImageInfo info;
    info.machine = *machine;
    info.numberOfSections = *numberOfSections;
    info.timestamp = *timestamp;
    info.isExecutable = (*characteristics & 0x0002u) != 0;
    info.isDll = (*characteristics & 0x2000u) != 0;
    info.is32BitMachine = true;

    const auto u32 = [&](std::size_t off) -> std::uint32_t {
        return readAt<std::uint32_t>(bytes, optional + off).value_or(0);
    };
    const auto u16 = [&](std::size_t off) -> std::uint16_t {
        return readAt<std::uint16_t>(bytes, optional + off).value_or(0);
    };
    info.entryPointRva = u32(16);
    info.baseOfCode = u32(20);
    info.baseOfData = u32(24);
    info.imageBase = u32(28);
    info.sectionAlignment = u32(32);
    info.fileAlignment = u32(36);
    info.sizeOfImage = u32(56);
    info.sizeOfHeaders = u32(60);
    info.checksum = u32(64);
    info.subsystem = u16(68);
    info.dllCharacteristics = u16(70);

    const std::uint32_t numberOfRvaAndSizes = u32(92);
    for (std::size_t i = 0; i < info.directories.size() && i < numberOfRvaAndSizes; ++i) {
        const std::size_t off = optional + 96 + i * 8;
        if (off + 8 > optional + *sizeOfOptionalHeader) {
            break;
        }
        info.directories[i].rva = readAt<std::uint32_t>(bytes, off).value_or(0);
        info.directories[i].size = readAt<std::uint32_t>(bytes, off + 4).value_or(0);
    }

    const std::size_t sectionTable = optional + *sizeOfOptionalHeader;
    for (std::uint16_t i = 0; i < *numberOfSections; ++i) {
        const std::size_t off = sectionTable + static_cast<std::size_t>(i) * 40;
        if (!inRange(bytes, off, 40)) {
            return std::unexpected("section table runs past the image");
        }
        Section section;
        char nameBytes[9]{};
        std::memcpy(nameBytes, bytes.data() + off, 8);
        section.name = nameBytes;
        section.virtualSize = readAt<std::uint32_t>(bytes, off + 8).value_or(0);
        section.virtualAddress = readAt<std::uint32_t>(bytes, off + 12).value_or(0);
        section.sizeOfRawData = readAt<std::uint32_t>(bytes, off + 16).value_or(0);
        section.pointerToRawData = readAt<std::uint32_t>(bytes, off + 20).value_or(0);
        section.characteristics = readAt<std::uint32_t>(bytes, off + 36).value_or(0);
        info.sections.push_back(std::move(section));
    }

    auto imports = parseImports(bytes, info, info.directories[kDirImport], false);
    if (!imports) {
        return std::unexpected(imports.error());
    }
    info.imports = std::move(*imports);

    auto delayImports = parseImports(bytes, info, info.directories[kDirDelayImport], true);
    if (!delayImports) {
        return std::unexpected(delayImports.error());
    }
    for (auto& lib : *delayImports) {
        info.imports.push_back(std::move(lib));
    }

    auto exports = parseExports(bytes, info, info.directories[kDirExport]);
    if (!exports) {
        return std::unexpected(exports.error());
    }
    info.exports = std::move(*exports);

    auto tls = parseTls(bytes, info, info.directories[kDirTls]);
    if (!tls) {
        return std::unexpected(tls.error());
    }
    info.tls = std::move(*tls);

    return info;
}

} // namespace linvx
