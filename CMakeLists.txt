cmake_minimum_required(VERSION 3.20)
project(linvx LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# LInVx itself is a 32-bit binary: it runs the title's x86 code natively in
# the same 32-bit address space on Linux (IA32 emulation).
add_compile_options(-m32 -Wall -Wextra -Wpedantic)
# Title code (stdcall) only guarantees 4-byte stack alignment; SysV code
# assumes 16. Realign in every prologue so native calls from title code are safe.
# (-mstackrealign alone still assumes an aligned incoming stack; the
#  -mincoming-stack-boundary=2 flag is what emits the `and $-16,%esp` prologue.)
add_compile_options(-mstackrealign -mincoming-stack-boundary=2)
add_link_options(-m32)

# Optimize release builds aggressively without enabling AVX (the loader and
# title must run on any i686 host CPU).
if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
  add_compile_options(-O3)
endif()

option(LINVX_ENABLE_LTO "Enable link-time optimization for non-debug builds" ON)
if(LINVX_ENABLE_LTO AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  include(CheckIPOSupported)
  check_ipo_supported(RESULT LINVX_IPO_SUPPORTED OUTPUT LINVX_IPO_ERROR LANGUAGES CXX)
  if(LINVX_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    message(STATUS "linvx: LTO unavailable: ${LINVX_IPO_ERROR}")
  endif()
endif()

add_library(linvx_pe32 STATIC src/pe32.cpp src/loader.cpp src/win32.cpp src/teb.cpp src/user32.cpp
                               src/fs_switch.cpp src/asi.cpp src/dxvk_native.cpp src/advapi.cpp
                               src/dsound.cpp src/shlwapi.cpp src/shell32.cpp src/ole32.cpp
                               src/oleaut32.cpp src/wbem.cpp src/wintrust.cpp src/crypt32.cpp
                               src/mscoree.cpp src/ddraw.cpp src/keymap.cpp src/powrprof.cpp
                               src/dinput8.cpp)
set_source_files_properties(src/fs_switch.cpp PROPERTIES COMPILE_OPTIONS "-fno-stack-protector")
target_include_directories(linvx_pe32 PUBLIC include)
target_link_libraries(linvx_pe32 PUBLIC ${CMAKE_DL_LIBS})

option(LINVX_FREEZE_DIAGNOSTICS
  "Compile heavy freeze diagnostics (SIGUSR1 dumps, guest frame logging, critical-section tracing)"
  OFF)
if(LINVX_FREEZE_DIAGNOSTICS)
  target_compile_definitions(linvx_pe32 PUBLIC LINVX_FREEZE_DIAGNOSTICS=1)
  message(STATUS "linvx: freeze diagnostics enabled")
endif()

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(SDL2 QUIET IMPORTED_TARGET sdl2)
endif()
if(TARGET PkgConfig::SDL2)
  target_compile_definitions(linvx_pe32 PUBLIC LINVX_HAVE_SDL2=1)
  target_link_libraries(linvx_pe32 PUBLIC PkgConfig::SDL2)
  # pkg-config reports an absolute 64-bit libdir; point at the 32-bit copy.
  if(EXISTS "/usr/lib32/libSDL2.so")
    set_property(TARGET PkgConfig::SDL2 PROPERTY INTERFACE_LINK_LIBRARIES "/usr/lib32/libSDL2.so")
  endif()
  message(STATUS "linvx: SDL2 found (window creation uses SDL when executing)")
else()
  message(STATUS "linvx: SDL2 not found (windows stay headless)")
endif()

add_executable(pe32dump src/main.cpp)
target_link_libraries(pe32dump PRIVATE linvx_pe32)

add_executable(linvx src/run_main.cpp)
target_link_libraries(linvx PRIVATE linvx_pe32)
# Export pthread_create so host libraries loaded by the title (DXVK/SDL) also
# reset new threads to the process affinity instead of inheriting a title
# thread's restricted affinity mask.
target_link_options(linvx PRIVATE -Wl,--export-dynamic)

add_executable(win32-smoke tests/smoke.cpp)
target_link_libraries(win32-smoke PRIVATE linvx_pe32)

enable_testing()
add_test(NAME pe32dump_help COMMAND pe32dump --help)
add_test(NAME win32_smoke COMMAND win32-smoke)
