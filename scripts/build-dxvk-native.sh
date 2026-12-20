#!/usr/bin/env bash
# Build the vendored upstream DXVK (third_party/dxvk-native, native Linux
# build support) as 32-bit libraries (libdxvk_d3d9.so, libdxvk_d3d11.so,
# libdxvk_dxgi.so) with the SDL2 WSI.
# Output: build/dxvk-native/lib/
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
src="$root/third_party/dxvk-native"
build_dir="$root/build/dxvk-native-build"
prefix="$root/build/dxvk-native"

if [ ! -d "$src" ]; then
  echo "missing vendored DXVK at $src (run: git submodule update --init --recursive)" >&2
  exit 1
fi

# On 32-bit x86 the title (MSVC) expects COM methods and Win32 exports to
# use the stdcall calling convention (callee pops arguments); upstream DXVK
# Native's slim Windows headers stub these macros out for the 64-bit ABI.
# Apply the stdcall patch.
patch_file="$root/scripts/dxvk-native-32bit-stdcall.patch"
if [ -f "$patch_file" ] && \
   ! grep -q "__attribute__((stdcall))" "$src/include/native/windows/windows_base.h"; then
  patch -d "$src" -p1 < "$patch_file"
fi

# Borderless desktop fullscreen / windowed override for the SDL2 WSI.
borderless_patch="$root/scripts/dxvk-native-sdl2-borderless.patch"
if [ -f "$borderless_patch" ] && \
   ! grep -q "LINVX_DXVK_WINDOWED" "$src/src/wsi/sdl2/wsi_window_sdl2.cpp"; then
  patch -d "$src" -p1 < "$borderless_patch"
fi

# Report a readable decoded Vulkan driver version from GetAdapterIdentifier.
driver_version_patch="$root/scripts/dxvk-native-d3d9-driver-version.patch"
if [ -f "$driver_version_patch" ] && \
   ! grep -q "LINVX_D3D9_DRIVER_VERSION" "$src/src/d3d9/d3d9_adapter.cpp"; then
  patch -d "$src" -p1 < "$driver_version_patch"
fi

# Force-include <stdint.h> for older/newer libstdc++ differences, and keep
# the 32-bit stack alignment flags. Upstream DXVK selects native builds when
# targeting non-Windows platforms and requires an explicit native WSI backend.
meson_args=(
  --prefix "$prefix"
  --buildtype=release
  --libdir lib
  --force-fallback-for=libdisplay-info
  -Dnative_sdl2=enabled
  -Dnative_sdl3=disabled
  -Dnative_glfw=disabled
  -Dnative_xcb=disabled
  -Dnative_wayland=disabled
  -Dc_link_args=-m32
  -Dcpp_link_args=-m32
  "-Dc_args=-m32 -include stdint.h -mstackrealign -mincoming-stack-boundary=2"
  "-Dcpp_args=-m32 -include stdint.h -mstackrealign -mincoming-stack-boundary=2"
)

if [ -f "$build_dir/build.ninja" ]; then
  meson setup --wipe "$build_dir" "$src" "${meson_args[@]}"
else
  rm -rf "$build_dir"
  meson setup "$build_dir" "$src" "${meson_args[@]}"
fi

meson compile -C "$build_dir" -j"$(nproc)"
# Old DXVK-native versions installed regular .so files here; Meson expects its
# own SONAME symlinks and refuses to overwrite non-symlinks. Reinstall cleanly.
rm -rf "$prefix/lib"
meson install -C "$build_dir"

echo "DXVK native libraries installed to $prefix/lib:"
ls -lh "$prefix"/lib/libdxvk_d3d9.so "$prefix"/lib/libdxvk_d3d11.so "$prefix"/lib/libdxvk_dxgi.so
file "$prefix"/lib/libdxvk_d3d9.so
