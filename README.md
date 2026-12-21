# LInVx

LInVx is a native 32-bit Windows PE loader for Linux. It maps 32-bit (PE32 / i386) executables and their DLLs directly into a 32-bit Linux process and runs the title's x86 code natively — no Wine, interpreter, or JIT. Win32 imports are answered by an in-tree native compatibility layer, while Direct3D 9/11 and DXGI calls are forwarded to vendored DXVK-native with SDL2 windows.

**This repository contains no game files, code or assets.** You supply your own legally obtained files. LInVx is not affiliated with or endorsed by any game developer or publisher.

**[Build from source](#building-from-source)**

---

## Quick start

1. Install the prerequisites listed under [Building from source](#building-from-source).
2. Fetch the submodules and build the loader and DXVK-native libraries:

   ```sh
   git submodule update --init --recursive
   cmake -S . -B build
   cmake --build build -j
   ./scripts/build-dxvk-native.sh
   ```

   The optional DXVK-Sarek backend can be built with
   `./scripts/build-dxvk-native.sh sarek`, or both backends with
   `./scripts/build-dxvk-native.sh all`.

3. Run a 32-bit Windows game with the full path to its executable:

   ```sh
   ./build/linvx --execute /path/to/game.exe
   ```

   The executable, its sibling DLLs, and its data files should stay in their normal installation layout. The default window is borderless desktop fullscreen; add `--windowed` for a normal resizable window.

4. Run the test suite:

   ```sh
   ctest --test-dir build --output-on-failure
   ```

---

## Command line

| Command / option | What it does |
|---|---|
| `linvx <file.exe>` | Loads the PE32 image and sibling DLLs, applies relocations, binds imports, and prints a report; does not execute |
| `linvx --execute <file.exe>` | Runs the entry point on a dedicated thread with a Windows TEB; native Win32 calls switch between the title and host contexts |
| `--windowed` | Uses a normal resizable window instead of borderless desktop fullscreen |
| `--timeout SECONDS` | Optional wall-clock timeout for execution (default: no timeout) |
| `--dxvk-backend upstream\|sarek` | Selects the DXVK-native backend (default: `upstream`) |
| `--help` | Shows usage information |
| `pe32dump <file.exe>` | Dumps PE headers, sections, data directories, imports, exports, and TLS information |

Useful environment variables:

| Variable | Purpose |
|---|---|
| `LINVX_DXVK_BACKEND` | Default DXVK backend when `--dxvk-backend` is not passed: `upstream` or `sarek` |
| `LINVX_DXVK_DIR` | Override where LInVx looks for `libdxvk_d3d9.so`, `libdxvk_d3d11.so`, and `libdxvk_dxgi.so` (the directory itself or its `lib/` parent); takes precedence over backend search paths |
| `LINVX_TRACE` | Enable API-level tracing to stderr |
| `LINVX_TRACE_DSOUND` | Enable DirectSound tracing |
| `LINVX_TRACE_AUDIO_ALL` | Enable verbose DirectSound tracing for all objects |
| `LINVX_AUDIO_DUMP` | Prefix for dumping DirectSound raw input, mixed output, and callback logs |

---

## How it works

- **32-bit from the start.** LInVx is built as a 32-bit Linux executable (`-m32`) and runs in the same 32-bit address space as the title. On x86-64 Linux this uses IA32 emulation, so no CPU emulator or JIT is involved. PE32+ (x86-64) images are rejected.
- **PE32 loader.** Maps images at their preferred base when available, copies sections, applies base relocations, loads sibling DLLs recursively with case-insensitive name matching, binds imports and exports, builds the PEB loader module lists, populates per-module TLS blocks, and calls `DllMain(DLL_PROCESS_ATTACH)`.
- **Native Win32 compatibility layer.** Implements `stdcall` Win32 APIs used by the title: memory and heap management, virtual memory, TLS/FLS, critical sections and synchronization objects, threads, files and directory enumeration, codepage conversions, module handles and `GetProcAddress`, version/system queries, time/date, registry, shell folders, windowing/messages, DirectSound playback/notifications, DirectDraw, DirectInput8, and serialization/crypto-related helpers. Unimplemented imports resolve to named stubs that log `dll!function` instead of corrupting the title stack.
- **Title/host context switching.** Title code runs with `FS` pointing at its Windows TEB. Generated trampolines switch back to the host TLS around every native Win32 call and restore the title context on return. Each thread created through `CreateThread` receives its own TEB and guarded title stack.
- **Graphics through DXVK-native.** The default vendored upstream DXVK submodule in `third_party/dxvk-native` is built in native Linux mode with the 32-bit `stdcall` header patch and SDL2 WSI. DXVK is given the loaded PE executable as a Windows-style path, so its built-in per-game profiles, `[<exe>]` configuration sections, Vulkan application name, and shader cache identity follow the title rather than the LInVx launcher. An optional DXVK-Sarek backend from `third_party/dxvk-sarek` is a DXVK 3.0.2-based fork with Mali/legacy-feature compatibility fallbacks; select it with `--dxvk-backend sarek` or `LINVX_DXVK_BACKEND=sarek`. Imports from `d3d9.dll`, `d3d11.dll`, and `dxgi.dll` resolve to tail-jump trampolines into the real DXVK libraries. `CreateWindowEx` creates an SDL window and returns it as the `HWND` expected by DXVK; without a display, windows fall back to headless behavior.
- **Diagnostics.** Fatal faults report the fault address, registers, and top of stack, then exit with status 139. Heavy freeze instrumentation — `SIGUSR1` stack dumps, guest frame snapshots, and critical-section tracing — is compiled only with `-DLINVX_FREEZE_DIAGNOSTICS=ON` (off by default).

The loader is title-agnostic. The current reference workload is 32-bit GTA IV; several official releases have been validated through gameplay. Other 32-bit Windows titles work to the extent that the Win32 APIs and subsystems they use are implemented.

---

## Something goes wrong?

| Symptom | What to do |
|---|---|
| `DXVK-native library libdxvk_d3d9.so not found` | Build the default backend with `./scripts/build-dxvk-native.sh`, or set `LINVX_DXVK_DIR` to the directory containing the `libdxvk_*.so` files |
| `DXVK-Sarek library libdxvk_d3d9.so not found` | Build the optional backend with `./scripts/build-dxvk-native.sh sarek`, or point `LINVX_DXVK_DIR` at its library directory |
| Window does not appear / `SDL_Init failed` | Check that a display server is reachable (`DISPLAY` or `WAYLAND_DISPLAY`), that 32-bit SDL2 was found when configuring CMake, and that a Vulkan driver is installed. Try `--windowed` to rule out fullscreen issues |
| `missing import dll!function` or `unimplemented import called` | The title used a Win32/COM API that is not implemented yet. Re-run with `LINVX_TRACE=1` and capture the log to identify the missing symbol |
| Crash with `linvx: fault` and exit 139 | Check that all sibling DLLs and game data are in their original layout. The fault dump shows EIP/ESP and the stacked return address; a trace can show the last API called before the fault |
| Freeze or hang | Configure a separate build with `cmake -S . -B build-freeze -DLINVX_FREEZE_DIAGNOSTICS=ON` and `cmake --build build-freeze -j` to enable the extra thread and critical-section dumps |
| Missing files or saves | Launch with the full path to the executable and keep its directory layout intact. Relative paths are resolved in the title's working directory |
| Large trace output | `LINVX_TRACE=1` is verbose; redirect stderr to a file and prefer targeted trace variables when troubleshooting |

---

## Building from source

Linux with IA32 emulation enabled (standard on x86-64 distributions), a 32-bit C++23 toolchain (`gcc`/`g++`, i686 glibc headers and libraries), CMake 3.20+, Meson, Ninja, pkg-config, 32-bit SDL2 development files, and Vulkan loader/driver support.

```sh
git submodule update --init --recursive
cmake -S . -B build
cmake --build build -j
./scripts/build-dxvk-native.sh
ctest --test-dir build --output-on-failure
```

`scripts/build-dxvk-native.sh` applies the 32-bit calling-convention, driver-version, and SDL2 borderless-window patches to the vendored DXVK source and installs `libdxvk_d3d9.so`, `libdxvk_d3d11.so`, and `libdxvk_dxgi.so` under `build/dxvk-native/lib/`.

Optional DXVK-Sarek builds:

```sh
./scripts/build-dxvk-native.sh sarek   # -> build/dxvk-sarek/lib/
./scripts/build-dxvk-native.sh all     # build upstream and DXVK-Sarek
```

If SDL2 is not found during configuration, LInVx still builds, but windows remain headless and DXVK's SDL2 WSI cannot initialize.

Optional freeze diagnostics:

```sh
cmake -S . -B build-freeze -DLINVX_FREEZE_DIAGNOSTICS=ON
cmake --build build-freeze -j
```

That build adds the `SIGUSR1` dump handler, guest frame snapshots, critical-section tracking/event ring, and `LINVX_TRACE_THREADS`. Normal builds omit all of it.

---

## Repository layout

```
CMakeLists.txt              Build configuration, C++23, -m32 by default
include/linvx/pe32.hpp      PE32 structures and parser API
include/linvx/loader.hpp    Loader: mapping, relocations, sibling DLLs, binding
include/linvx/win32.hpp     Native Win32 resolver, context, PEB/TEB layout
src/pe32.cpp                PE headers, sections, imports, exports, TLS
src/loader.cpp              Loader implementation
src/run_main.cpp            linvx executable (report and --execute runner)
src/main.cpp                pe32dump utility
src/win32.cpp               Kernel32/WinMM core implementations and synthetic PEB exports
src/teb.cpp                 TEB/PEB/process parameters, loader lists, TLS blocks
src/fs_switch.cpp           Host<->Windows FS switching and native-call trampolines
src/user32.cpp              Windows, messages, input, and GDI/USER32 surface
src/advapi.cpp              In-memory registry, CryptoAPI, tokens and SIDs
src/shell32.cpp             Shell folder and known-folder helpers
src/shlwapi.cpp             Path string helpers
src/ole32.cpp               COM/OLE helpers and GUID creation
src/dsound.cpp              DirectSound playback, buffers and notifications
src/ddraw.cpp               DirectDraw surface and display queries
src/dinput8.cpp             DirectInput8 keyboard/mouse support
src/crypt32.cpp             Certificate and message compatibility helpers
src/wintrust.cpp            Trust/WinVerify compatibility helpers
src/mscoree.cpp             .NET runtime shim
src/powrprof.cpp            Power-related queries
src/dxvk_native.cpp         dlopen + tail trampolines into vendored DXVK-native
scripts/build-dxvk-native.sh 32-bit Meson build of vendored DXVK backends
scripts/*.patch             DXVK-native and DXVK-Sarek 32-bit stdcall/WSI patches
third_party/dxvk-native     Vendored upstream DXVK-native (git submodule)
third_party/dxvk-sarek      Optional DXVK-Sarek Mali-compat fork (git submodule)
tests/smoke.cpp             win32-smoke native API and resolver tests
```

## Design notes

- Title code is compiled with MSVC conventions and only guarantees 4-byte stack alignment, so native API implementations are built with `-mstackrealign -mincoming-stack-boundary=2` to keep SysV code safe during title-to-native calls.
- `src/fs_switch.cpp` is compiled without stack-protector instrumentation because its entry points run while `FS` points at the title's Windows TEB; it uses raw syscalls and plain memory only.
- The native layer provides realistic Windows structures (TEB, PEB, process parameters, loader module lists, and synthetic system DLL export images) so titles that inspect them directly, not just through imported APIs, see a consistent 32-bit Windows environment.
- DXVK-native is loaded dynamically rather than linked at build time. LInVx sets `DXVK_WSI_DRIVER=SDL2` when it is not already set and initializes SDL video before loading DXVK, because DXVK's SDL2 WSI queries SDL's Vulkan helpers during device creation.

---

## Credits and license

- **[DXVK](https://github.com/doitsujin/dxvk)** by doitsujin and contributors, vendored as `third_party/dxvk-native` for D3D9/D3D11/DXGI translation over Vulkan.
- **[DXVK-Sarek](https://github.com/zeyadadev/DXVK-Sarek)** by zeyadadev and contributors, optionally vendored as `third_party/dxvk-sarek` for Mali/legacy-feature compatibility fallbacks.
- **[SDL2](https://www.libsdl.org/)** for window creation, input, and the DXVK-native WSI backend.
- All contributors to LInVx and its native compatibility layer.

Licensed under **GPL-3.0-or-later**. See [LICENSE](LICENSE).
