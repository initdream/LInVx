#include "linvx/pe32.hpp"

#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

std::string hex32(std::uint32_t value) {
    return std::format("{:#010x}", value);
}

void printImage(const linvx::ImageInfo& info) {
    std::cout << "machine:        " << hex32(info.machine)
              << (info.machine == linvx::kMachineI386 ? " (i386)" : "") << "\n"
              << "type:           " << (info.isDll ? "DLL" : "executable")
              << (info.isExecutable ? " (executable)" : "") << "\n"
              << "timestamp:      " << hex32(info.timestamp) << "\n"
              << "entry point:    " << hex32(info.entryPointRva) << " (RVA)\n"
              << "image base:     " << hex32(info.imageBase) << "\n"
              << "base of code:   " << hex32(info.baseOfCode) << "\n"
              << "base of data:   " << hex32(info.baseOfData) << "\n"
              << "size of image:  " << hex32(info.sizeOfImage) << "\n"
              << "size of headers:" << hex32(info.sizeOfHeaders) << "\n"
              << "subsystem:      " << info.subsystem << "\n"
              << "checksum:       " << hex32(info.checksum) << "\n";

    std::cout << "\nsections (" << info.sections.size() << "):\n";
    for (const auto& s : info.sections) {
        std::cout << std::format("  {:<9} VA={:#010x} vsize={:#010x} raw={:#010x}@{:#010x} chars={:#010x}\n",
                                 s.name, s.virtualAddress, s.virtualSize, s.sizeOfRawData,
                                 s.pointerToRawData, s.characteristics);
    }

    std::cout << "\ndata directories (present):\n";
    static constexpr const char* kNames[] = {"export",   "import",    "resource", "exception",
                                             "security", "basereloc", "debug",    "architecture",
                                             "globalptr", "tls",      "loadconfig", "boundimport",
                                             "iat",      "delayimport", "clr",    "reserved"};
    for (std::size_t i = 0; i < info.directories.size(); ++i) {
        const auto& d = info.directories[i];
        if (d.present()) {
            std::cout << std::format("  {:<12} RVA={:#010x} size={:#x}\n", kNames[i], d.rva, d.size);
        }
    }

    std::size_t totalImports = 0;
    for (const auto& lib : info.imports) {
        totalImports += lib.functions.size();
    }
    std::cout << "\nimports: " << info.imports.size() << " libraries, " << totalImports
              << " functions\n";
    for (const auto& lib : info.imports) {
        std::cout << "  " << lib.dll << (lib.delay ? " (delay)" : "") << " [" << lib.functions.size()
                  << "]\n";
        for (const auto& fn : lib.functions) {
            if (fn.byOrdinal()) {
                std::cout << std::format("    #{} (ordinal)\n", *fn.ordinal);
            } else {
                std::cout << "    " << fn.name.value_or("?") << "\n";
            }
        }
    }

    if (!info.exports.empty()) {
        std::cout << "\nexports: " << info.exports.size() << "\n";
        for (const auto& fn : info.exports) {
            std::cout << "  " << fn.ordinal << " " << hex32(fn.rva) << " "
                      << fn.name.value_or("-");
            if (fn.forwarder) {
                std::cout << " -> " << *fn.forwarder;
            }
            std::cout << "\n";
        }
    }

    if (info.tls) {
        const auto& tls = *info.tls;
        std::cout << "\nTLS:\n"
                  << "  raw data:  " << hex32(tls.startAddressOfRawData) << " .. "
                  << hex32(tls.endAddressOfRawData) << " (zero-fill " << tls.sizeOfZeroFill
                  << ")\n"
                  << "  index:     " << hex32(tls.addressOfIndex) << "\n"
                  << "  callbacks: " << hex32(tls.addressOfCallBacks);
        for (std::uint32_t cb : tls.callbackRvas) {
            std::cout << " " << hex32(cb);
        }
        std::cout << "\n";
    }
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc >= 2 && std::string(argv[1]) == "--help") {
        std::cout << "usage: pe32dump <file.exe>\n"
                     "Print the sections, directories, imports, exports and TLS of a\n"
                     "32-bit (PE32 / i386) Windows executable.\n";
        return 0;
    }
    if (argc != 2) {
        std::cerr << "usage: pe32dump <file.exe>\n";
        return 2;
    }

    std::ifstream file(argv[1], std::ios::binary);
    if (!file) {
        std::cerr << "pe32dump: cannot open " << argv[1] << "\n";
        return 1;
    }
    std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(file),
                                     std::istreambuf_iterator<char>()};

    auto info = linvx::parsePe32(bytes);
    if (!info) {
        std::cerr << "pe32dump: " << argv[1] << ": " << info.error() << "\n";
        return 1;
    }
    printImage(*info);
    return 0;
}
