#pragma once

#include "linvx/pe32.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace linvx {

// Fallback target for imports nothing else answers. Logs (briefly) and
// returns 0. Real Win32/HLE implementations replace it incrementally.
extern "C" std::uintptr_t linvx_unimplemented_stub();

struct BindReport {
    std::size_t answeredByImage = 0; // resolved from a loaded sibling DLL
    std::size_t answeredByNative = 0; // resolved by the native resolver
    std::size_t stubbed = 0;         // pointed at linvx_unimplemented_stub
    std::vector<std::string> missingExports; // dll!name a loaded DLL lacks
};

struct LoadedImage {
    std::filesystem::path path;
    ImageInfo info;
    std::byte* base = nullptr; // mmap reservation, sizeOfImage rounded up
    std::int32_t delta = 0;    // actual base - preferred base
    std::size_t relocationsApplied = 0;
    std::size_t relocationsUnsupported = 0;
    bool dllMainDone = false;
    BindReport bind;

    LoadedImage() = default;
    LoadedImage(const LoadedImage&) = delete;
    LoadedImage& operator=(const LoadedImage&) = delete;
    LoadedImage(LoadedImage&&) = delete;
    LoadedImage& operator=(LoadedImage&&) = delete;
    ~LoadedImage();

    [[nodiscard]] std::byte* atRva(std::uint32_t rva) const noexcept {
        return base == nullptr ? nullptr : base + rva;
    }
    [[nodiscard]] const ExportFunction* findExport(const ImportFunction& fn) const;
};

// Answers an import natively (future Win32/HLE layer). Return nullptr to
// fall back to the stub.
using NativeResolver =
    std::function<void*(std::string_view dll, const ImportFunction& function)>;

namespace win32 {
void* makeNativeTrampoline(void* target);
} // namespace win32

// A stub for an unimplemented import: logs "dll!function" and exits the
// process. Never returns, so stdcall argument cleanup cannot corrupt the
// title's stack (unlike a shared cdecl stub).
void* makeMissingImportStub(const std::string& dll, const std::string& function);

class Loader {
  public:
    explicit Loader(NativeResolver nativeResolver = nullptr, bool wrapNative = false)
        : nativeResolver_(std::move(nativeResolver)), wrapNative_(wrapNative) {}

    // Load `path` and, recursively, the sibling DLLs it imports that sit
    // next to it; then bind every image's imports and set final protections.
    [[nodiscard]] std::expected<const LoadedImage*, std::string> load(
        const std::filesystem::path& path);

    [[nodiscard]] const std::vector<std::unique_ptr<LoadedImage>>& images() const noexcept {
        return images_;
    }

    // Calls DllMain(DLL_PROCESS_ATTACH) of every loaded DLL that has not had
    // it yet, dependencies first. Needs a Windows TEB on this thread (after
    // win32::initProcess), so load() defers to it when called too early.
    void runPendingDllMains();

  private:
    [[nodiscard]] std::expected<LoadedImage*, std::string> loadOne(
        const std::filesystem::path& path);
    [[nodiscard]] std::filesystem::path findSiblingDll(
        const std::filesystem::path& importerDir, std::string_view dll) const;
    void bindImage(LoadedImage& image);
    void protectImage(const LoadedImage& image, bool writable = false) const;

    NativeResolver nativeResolver_;
    bool wrapNative_ = false;
    std::vector<std::unique_ptr<LoadedImage>> images_;
    std::unordered_map<std::string, LoadedImage*> byDllName_; // lower-case basename
    std::unordered_set<std::string> loadingPaths_;            // canonical, cycle guard
    std::vector<LoadedImage*> pendingDllMains_;
};

} // namespace linvx
