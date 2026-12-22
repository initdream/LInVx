#!/usr/bin/env bash
# Build vendored DXVK-native backends as 32-bit libraries with SDL2 WSI.
# Usage: scripts/build-dxvk-native.sh [upstream|sarek|all]
#   upstream (default): third_party/dxvk-native -> build/dxvk-native/lib/
#   sarek:              third_party/dxvk-sarek  -> build/dxvk-sarek/lib/
#   all:                build both backends
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
backend="${1:-upstream}"

usage() {
  echo "usage: $0 [upstream|sarek|all]" >&2
}

if [ "$backend" = "-h" ] || [ "$backend" = "--help" ]; then
  echo "usage: $0 [upstream|sarek|all]"
  echo "  upstream  build third_party/dxvk-native (default)"
  echo "  sarek     build third_party/dxvk-sarek (Mali-compat fork)"
  echo "  all       build both backends"
  exit 0
fi
if [ "$#" -gt 1 ]; then
  usage
  exit 2
fi
case "$backend" in
  upstream|sarek|all) ;;
  *)
    echo "unknown DXVK backend: $backend" >&2
    usage
    exit 2
    ;;
esac

apply_patch_once() {
  local src="$1"
  local patch_file="$2"
  local marker_file="$3"
  local marker="$4"
  if [ -f "$patch_file" ] && ! grep -qF "$marker" "$src/$marker_file"; then
    patch -d "$src" -p1 < "$patch_file"
  fi
}

common_meson_args=(
  --buildtype=release
  --libdir lib
  --force-fallback-for=libdisplay-info
  -Dc_link_args=-m32
  -Dcpp_link_args=-m32
  "-Dc_args=-m32 -include stdint.h -mstackrealign -mincoming-stack-boundary=2"
  "-Dcpp_args=-m32 -include stdint.h -mstackrealign -mincoming-stack-boundary=2"
)

build_backend() {
  local label="$1"
  local src="$2"
  local build_dir="$3"
  local prefix="$4"
  shift 4

  if [ ! -f "$src/meson.build" ]; then
    echo "missing vendored $label source at $src (run: git submodule update --init --recursive)" >&2
    exit 1
  fi

  local meson_args=(
    --prefix "$prefix"
    "${common_meson_args[@]}"
    "$@"
  )
  if [ -f "$build_dir/build.ninja" ]; then
    meson setup --wipe "$build_dir" "$src" "${meson_args[@]}"
  else
    rm -rf "$build_dir"
    meson setup "$build_dir" "$src" "${meson_args[@]}"
  fi
  meson compile -C "$build_dir" -j"$(nproc)"
  # Old DXVK-native versions installed regular .so files here; Meson expects
  # its own SONAME symlinks and refuses to overwrite non-symlinks.
  rm -rf "$prefix/lib"
  meson install -C "$build_dir"

  echo "$label libraries installed to $prefix/lib:"
  ls -lh "$prefix"/lib/libdxvk_d3d9.so "$prefix"/lib/libdxvk_d3d11.so "$prefix"/lib/libdxvk_dxgi.so
  file "$prefix"/lib/libdxvk_d3d9.so
}

build_upstream() {
  local src="$root/third_party/dxvk-native"
  # On 32-bit x86 the title (MSVC) expects COM methods and Win32 exports to
  # use the stdcall calling convention; upstream DXVK Native stubs these out.
  apply_patch_once "$src" "$root/scripts/dxvk-native-32bit-stdcall.patch" \
    "include/native/windows/windows_base.h" "__attribute__((stdcall))"
  apply_patch_once "$src" "$root/scripts/dxvk-native-sdl2-borderless.patch" \
    "src/wsi/sdl2/wsi_window_sdl2.cpp" "LINVX_DXVK_WINDOWED"
  apply_patch_once "$src" "$root/scripts/dxvk-native-d3d9-driver-version.patch" \
    "src/d3d9/d3d9_adapter.cpp" "LINVX_D3D9_DRIVER_VERSION"
  apply_patch_once "$src" "$root/scripts/dxvk-native-exe-path.patch" \
    "src/util/util_env.cpp" "LINVX_DXVK_EXE_PATH"
  apply_patch_once "$src" "$root/scripts/dxvk-native-thread-id.patch" \
    "src/util/thread.cpp" "LINVX_DXVK_THREAD_ID"

  build_backend "DXVK-native" "$src" "$root/build/dxvk-native-build" "$root/build/dxvk-native" \
    -Dnative_sdl2=enabled -Dnative_sdl3=disabled -Dnative_glfw=disabled \
    -Dnative_xcb=disabled -Dnative_wayland=disabled
}

build_sarek() {
  local src="$root/third_party/dxvk-sarek"
  apply_patch_once "$src" "$root/scripts/dxvk-sarek-32bit-stdcall.patch" \
    "include/native/windows/windows_base.h" "__attribute__((stdcall))"
  apply_patch_once "$src" "$root/scripts/dxvk-sarek-sdl2-borderless.patch" \
    "src/wsi/sdl2/wsi_window_sdl2.cpp" "LINVX_DXVK_WINDOWED"
  apply_patch_once "$src" "$root/scripts/dxvk-sarek-d3d9-driver-version.patch" \
    "src/d3d9/d3d9_adapter.cpp" "LINVX_D3D9_DRIVER_VERSION"
  apply_patch_once "$src" "$root/scripts/dxvk-sarek-exe-path.patch" \
    "src/util/util_env.cpp" "LINVX_DXVK_EXE_PATH"
  apply_patch_once "$src" "$root/scripts/dxvk-sarek-thread-id.patch" \
    "src/util/thread.cpp" "LINVX_DXVK_THREAD_ID"

  build_backend "DXVK-Sarek" "$src" "$root/build/dxvk-sarek-build" "$root/build/dxvk-sarek" \
    -Dnative_sdl2=enabled -Dnative_sdl3=disabled -Dnative_glfw=disabled
}

case "$backend" in
  upstream) build_upstream ;;
  sarek) build_sarek ;;
  all)
    build_upstream
    build_sarek
    ;;
esac
