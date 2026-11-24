# Clang/LLD cross toolchain for the Steam Frame (Linux ARM64) against the
# Steam Runtime 3 "sniper" ARM64 SDK sysroot. Adapted from Star Fox Enhanced's
# cmake/toolchains/linux-arm64-steamrt-sniper.cmake. CMake, Ninja and Python
# stay host programs; every target header, library and .pc file comes from the
# sysroot. tools/steam_frame/build.sh fetches and pins the sysroot.
if(NOT DEFINED SM3DL_STEAMRT_SYSROOT OR NOT IS_DIRECTORY "${SM3DL_STEAMRT_SYSROOT}/usr/include")
    message(FATAL_ERROR "Set SM3DL_STEAMRT_SYSROOT to the extracted sniper ARM64 sysroot")
endif()
get_filename_component(SM3DL_STEAMRT_SYSROOT "${SM3DL_STEAMRT_SYSROOT}" REALPATH)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_SYSROOT "${SM3DL_STEAMRT_SYSROOT}")

# Ubuntu ships clang-18 without the unversioned names unless clang is installed too.
find_program(SM3DL_CLANG NAMES clang clang-18 PATHS /usr/lib/llvm-18/bin NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_program(SM3DL_CLANGXX NAMES clang++ clang++-18 PATHS /usr/lib/llvm-18/bin NO_CMAKE_FIND_ROOT_PATH REQUIRED)
set(CMAKE_C_COMPILER "${SM3DL_CLANG}" CACHE FILEPATH "Host Clang")
set(CMAKE_CXX_COMPILER "${SM3DL_CLANGXX}" CACHE FILEPATH "Host Clang++")
set(CMAKE_C_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-gnu)
find_program(SM3DL_AR NAMES llvm-ar llvm-ar-18 aarch64-linux-gnu-ar NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_program(SM3DL_RANLIB NAMES llvm-ranlib llvm-ranlib-18 aarch64-linux-gnu-ranlib NO_CMAKE_FIND_ROOT_PATH REQUIRED)
set(CMAKE_AR "${SM3DL_AR}" CACHE FILEPATH "Archiver")
set(CMAKE_RANLIB "${SM3DL_RANLIB}" CACHE FILEPATH "Ranlib")

# Point Clang at the SDK's own GCC 10 tree so libstdc++ never comes from the host.
file(GLOB _sm3dl_gcc LIST_DIRECTORIES TRUE "${SM3DL_STEAMRT_SYSROOT}/usr/lib/gcc/aarch64-linux-gnu/*")
list(FILTER _sm3dl_gcc INCLUDE REGEX "/[0-9][^/]*$")
if(NOT _sm3dl_gcc)
    message(FATAL_ERROR "No GCC install in the sysroot (usr/lib/gcc/aarch64-linux-gnu)")
endif()
list(SORT _sm3dl_gcc COMPARE NATURAL ORDER DESCENDING)
list(GET _sm3dl_gcc 0 _sm3dl_gcc_dir)
set(CMAKE_C_FLAGS_INIT "--gcc-install-dir=${_sm3dl_gcc_dir}")
set(CMAKE_CXX_FLAGS_INIT "-stdlib=libstdc++ --gcc-install-dir=${_sm3dl_gcc_dir}")
unset(_sm3dl_gcc)
unset(_sm3dl_gcc_dir)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")

set(CMAKE_FIND_ROOT_PATH "${SM3DL_STEAMRT_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_FIND_USE_PACKAGE_REGISTRY OFF)
set(CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY OFF)

set(ENV{PKG_CONFIG_SYSROOT_DIR} "${SM3DL_STEAMRT_SYSROOT}")
set(ENV{PKG_CONFIG_LIBDIR}
    "${SM3DL_STEAMRT_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:${SM3DL_STEAMRT_SYSROOT}/usr/lib/pkgconfig:${SM3DL_STEAMRT_SYSROOT}/usr/share/pkgconfig")
unset(ENV{PKG_CONFIG_PATH})

list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES SM3DL_STEAMRT_SYSROOT)
