#!/usr/bin/env bash
# Cross-build Super Mario 3D Land for the Steam Frame (Linux AArch64) from an
# x86_64 Linux host (WSL2 Ubuntu works), check the ELF and assemble the
# package directory.
#
#   tools/steam_frame/build.sh [--cartridge ROM.3ds] [work-dir]
#   SM3DL_FRAME_VR=1 tools/steam_frame/build.sh [work-dir]   the VR build (OpenXR), packaged as SM3DLFrameVR
#
# The host side (Rust tools, ROM extraction, recompiling the ARM code, the
# system font and Mii archive) runs the same way as build.sh does on x86_64
# Linux, via tools/build_linux.py --prepare-only. Pass --cartridge the first
# time, or whenever generated/ or extracted/ are missing. Only the CMake build
# is cross-compiled, with clang and lld against the pinned Steam Runtime
# sniper ARM64 sysroot.
#
# Needs: clang/clang++ 18 and lld, cmake 3.24+, ninja, python3, curl and
# aarch64-linux-gnu-readelf (or llvm-readelf). With qemu-aarch64-static on
# PATH (or SM3DL_QEMU set) the ctest checks run under it as well.
#
# The package holds the game files built from your ROM, so it's for your own
# device only. Never commit or share it.
set -euo pipefail

src="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
cartridge=
if [[ "${1:-}" == --cartridge ]]; then
    cartridge="${2:?ROM path}"
    shift 2
fi
work="${1:-${SM3DL_FRAME_WORK:-$HOME/build/sm3dl-frame}}"
jobs="${SM3DL_FRAME_JOBS:-12}"
mkdir -p -- "$work/cache"
work="$(cd -- "$work" && pwd)"
cache="$work/cache"

sysroot_url="https://repo.steampowered.com/steamrt-images-sniper/snapshots/3.0.20260415.224995/com.valvesoftware.SteamRuntime.Sdk-arm64-sniper-sysroot.tar.gz"
sysroot_sha="8e162d235aeb1e6d283ab028e2c7b933061abc1d59830829c9e311cc73b3dd20"

if [[ -n "$cartridge" || ! -f "$src/generated/sm3dl-eur/alon_eur_payload.inc" || ! -f "$src/extracted/SM3DL-EUR.cxi" ]]; then
    [[ -n "$cartridge" ]] || { echo "generated/ or extracted/ is missing: pass --cartridge ROM.3ds" >&2; exit 2; }
    python3 "$src/tools/build_linux.py" --cartridge "$cartridge" --prepare-only
fi
for file in extracted/SM3DL-EUR.cxi extracted/shared-font.bcfnt extracted/mii.romfs \
            build/upstream/SDL3-3.4.0-linux/CMakeLists.txt build/upstream/dxc-linux-1.8.2505.1/bin/dxc; do
    [[ -e "$src/$file" ]] || { echo "missing $file: run with --cartridge first" >&2; exit 2; }
done

if [[ ! -f "$cache/sniper-arm64-sysroot.tar.gz" ]]; then
    curl --fail --location --retry 3 --output "$cache/sniper-arm64-sysroot.tar.gz.part" "$sysroot_url"
    mv -- "$cache/sniper-arm64-sysroot.tar.gz.part" "$cache/sniper-arm64-sysroot.tar.gz"
fi
echo "$sysroot_sha  $cache/sniper-arm64-sysroot.tar.gz" | sha256sum --check --quiet ||
    { echo "SHA-256 mismatch: sysroot" >&2; exit 2; }
sysroot="$work/sysroot"
if [[ ! -f "$sysroot/.sm3dl-sha256" || "$(cat -- "$sysroot/.sm3dl-sha256")" != "$sysroot_sha" ]]; then
    rm -rf -- "$sysroot"
    mkdir -p -- "$sysroot"
    tar -xzf "$cache/sniper-arm64-sysroot.tar.gz" -C "$sysroot"
    python3 "$src/tools/steam_frame/prepare_sysroot.py" "$sysroot"
    printf '%s\n' "$sysroot_sha" > "$sysroot/.sm3dl-sha256"
fi

qemu="${SM3DL_QEMU:-$(command -v qemu-aarch64-static || true)}"
emulator=()
[[ -n "$qemu" ]] && emulator=("-DCMAKE_CROSSCOMPILING_EMULATOR=$qemu;-L;$sysroot")

# The VR build: OpenXR's loader, static, so the package carries no loader .so of its own.
vr="${SM3DL_FRAME_VR:-0}"
openxr_url="https://github.com/KhronosGroup/OpenXR-SDK/archive/refs/tags/release-1.1.63.tar.gz"
openxr_sha="5b8dac0608f49498fe8e95f562fe6bcf0bc781e561f137348a8c251d06a88b6f"
vr_args=()
pins=(--pin "sysroot=$sysroot_sha")
title=SM3DLFrame
build="$work/build"
if [[ "$vr" == 1 ]]; then
    title=SM3DLFrameVR
    build="$work/build-vr"
    if [[ ! -f "$work/openxr/lib/libopenxr_loader.a" ]]; then
        if [[ ! -f "$cache/OpenXR-SDK-release-1.1.63.tar.gz" ]]; then
            curl --fail --location --retry 3 --output "$cache/OpenXR-SDK-release-1.1.63.tar.gz.part" "$openxr_url"
            mv -- "$cache/OpenXR-SDK-release-1.1.63.tar.gz.part" "$cache/OpenXR-SDK-release-1.1.63.tar.gz"
        fi
        echo "$openxr_sha  $cache/OpenXR-SDK-release-1.1.63.tar.gz" | sha256sum --check --quiet ||
            { echo "SHA-256 mismatch: OpenXR SDK" >&2; exit 2; }
        rm -rf -- "$work/openxr-src" "$work/openxr-build"
        mkdir -p -- "$work/openxr-src"
        tar -xzf "$cache/OpenXR-SDK-release-1.1.63.tar.gz" -C "$work/openxr-src" --strip-components=1
        cmake -S "$work/openxr-src" -B "$work/openxr-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
            "-DCMAKE_TOOLCHAIN_FILE=$src/cmake/toolchains/linux-arm64-steamrt-sniper.cmake" \
            "-DSM3DL_STEAMRT_SYSROOT=$sysroot" -DDYNAMIC_LOADER=OFF -DBUILD_TESTS=OFF -DBUILD_API_LAYERS=OFF \
            -DBUILD_WITH_WAYLAND_HEADERS=OFF -DBUILD_WITH_XCB_HEADERS=OFF \
            "-DCMAKE_INSTALL_PREFIX=$work/openxr" -DCMAKE_INSTALL_LIBDIR=lib
        cmake --build "$work/openxr-build" --parallel "$jobs"
        cmake --install "$work/openxr-build"
    fi
    vr_args=(-DSM3DL_VR=ON "-DOpenXR_DIR=$work/openxr/lib/cmake/openxr")
    pins+=(--pin "openxr-sdk-1.1.63=$openxr_sha")
fi

# SDL: X11 only. The Frame's session is X11 (gamescope's Xwayland), and the
# host's wayland-scanner writes protocol code newer than sniper's libwayland.
cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DSM3DL_FAST_BUILD=OFF \
    "-DCMAKE_TOOLCHAIN_FILE=$src/cmake/toolchains/linux-arm64-steamrt-sniper.cmake" \
    "-DSM3DL_STEAMRT_SYSROOT=$sysroot" "-DOPENSSL_ROOT_DIR=$sysroot/usr" \
    -DSDL_WAYLAND=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF "${vr_args[@]}" "${emulator[@]}"
cmake --build "$build" --parallel "$jobs"
if [[ -n "$qemu" ]]; then
    # Under qemu the startup check is slow; the rest take a second each.
    ctest --test-dir "$build" --output-on-failure --no-tests=error --timeout 900
fi

package="$work/package/$title"
rm -rf -- "$package"
mkdir -p -- "$package/licenses"
cp -- "$build/SuperMario3DLandRecompiled" "$package/"
cp -- "$src/extracted/SM3DL-EUR.cxi" "$src/extracted/shared-font.bcfnt" "$src/extracted/mii.romfs" "$package/"
cp -- "$src/tools/steam_frame/LAUNCH-STEAM-FRAME.sh" "$package/"
chmod +x "$package/LAUNCH-STEAM-FRAME.sh" "$package/SuperMario3DLandRecompiled"
bash -n "$package/LAUNCH-STEAM-FRAME.sh"
cp -- "$src/LICENSE" "$package/licenses/Clockwork.txt"
cp -- "$src/licenses/CityHash.txt" "$package/licenses/CityHash.txt"
cp -- "$src/build/upstream/SDL3-3.4.0-linux/LICENSE.txt" "$package/licenses/SDL.txt"
[[ "$vr" == 1 ]] && cp -- "$work/openxr-src/LICENSE" "$package/licenses/OpenXR-SDK.txt"
cp -- "$src/build/upstream/citra_system_archives-f470e0c9d341db73b8a24880295d2eab4cd81660/license.txt" \
    "$package/licenses/SystemArchives.txt"
openssl_license=$(find "$sysroot/usr/share/doc" -maxdepth 2 -path '*libssl*' -name copyright | head -1)
[[ -n "$openssl_license" ]] && cp -- "$openssl_license" "$package/licenses/OpenSSL.txt"

python3 "$src/tools/steam_frame/validate_elf.py" --sysroot "$sysroot" --output "$work/ELF-CHECK.json" \
    "SuperMario3DLandRecompiled=$package/SuperMario3DLandRecompiled"
python3 "$src/tools/steam_frame/write_metadata.py" --source "$src" --package "$package" \
    "${pins[@]}"
echo "Package: $package"
