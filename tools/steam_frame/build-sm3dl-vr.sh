#!/usr/bin/env bash
# Builds Super Mario 3D Land VR for the Steam Frame from your own ROM and installs
# it on the headset. Run it on an x86-64 Linux PC, or in WSL on Windows.
#
#   ./build-sm3dl-vr.sh ROM --frame steamos@frame.local    build, then install over SSH
#   ./build-sm3dl-vr.sh ROM                                 build only
#
#   ROM            your decrypted European Super Mario 3D Land (CTR-P-AREP), .3ds, .cci or .cxi
#   --frame HOST   the headset's SSH address; the install restarts Steam on it once
#   --work DIR     where the build goes (default ~/sm3dl-vr-build, needs about 6 GB)
#   --name NAME    a different library name and folder on the Frame (default SM3DLVR)
#
# It unpacks the pinned source next to this script, recompiles the game's ARM code
# from your ROM, cross-compiles it for the Frame against the pinned Steam Runtime
# sysroot and makes the SM3DLFrameVR package. The first run downloads the pinned
# pieces (Clockwork, SDL, the sysroot, OpenXR, the 60 fps patch and Rust if you don't
# have 1.90 or newer) and checks each one's SHA-256. The package has the game in it,
# so it's for your own headset only.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
rom=
frame=
name=
work="$HOME/sm3dl-vr-build"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --frame) frame="${2:?--frame needs an SSH address like steamos@frame.local}"; shift 2 ;;
        --work) work="${2:?--work needs a folder}"; shift 2 ;;
        --name) name="${2:?--name needs a name}"; shift 2 ;;
        -h|--help) sed -n '2,19p' "$0"; exit 0 ;;
        -*) echo "build-sm3dl-vr: unknown option $1" >&2; exit 2 ;;
        *) rom="$1"; shift ;;
    esac
done

say() { printf '%s\n' "$*"; }
die() { printf 'build-sm3dl-vr: %s\n' "$*" >&2; exit 1; }

[[ -n "$rom" ]] || { sed -n '2,19p' "$0"; exit 2; }
[[ -f "$rom" ]] || die "can't find the ROM: $rom"
rom="$(cd "$(dirname "$rom")" && pwd)/$(basename "$rom")"
[[ "$(uname -s)" == Linux && "$(uname -m)" == x86_64 ]] \
    || die "this needs an x86-64 Linux PC or WSL (the tools that unpack and recompile the game only run there)"
mkdir -p "$work"
work="$(cd "$work" && pwd)"

# ---- the build tools -----------------------------------------------------------
need=()
have() { command -v "$1" >/dev/null 2>&1; }
any() { local t; for t in "$@"; do have "$t" && return 0; done; return 1; }
any clang clang-18 || [[ -x /usr/lib/llvm-18/bin/clang ]] || need+=(clang-18)
any ld.lld ld.lld-18 || [[ -x /usr/lib/llvm-18/bin/ld.lld ]] || need+=(lld-18)
any llvm-ar llvm-ar-18 aarch64-linux-gnu-ar || need+=(llvm-18)
any llvm-readelf llvm-readelf-18 aarch64-linux-gnu-readelf || need+=(llvm-18)
have cmake || need+=(cmake)
have ninja || need+=(ninja-build)
have pkg-config || need+=(pkg-config)
any cc gcc && any c++ g++ || need+=(build-essential)
have curl || need+=(curl)
have ssh || need+=(openssh-client)
have python3 || need+=(python3)
have python3 && { python3 -c 'import PIL' 2>/dev/null || need+=(python3-pil); }
if [[ ${#need[@]} -gt 0 ]]; then
    mapfile -t need < <(printf '%s\n' "${need[@]}" | sort -u)
    say "These Ubuntu packages are missing: ${need[*]}"
    if have apt-get && [[ -t 0 ]]; then
        read -r -p "Install them now with sudo apt-get? [Y/n] " answer
        [[ "$answer" =~ ^[Nn] ]] && die "install them and run this again"
        sudo apt-get update
        sudo apt-get install -y "${need[@]}"
    else
        die "install them (sudo apt install ${need[*]}) and run this again"
    fi
fi
python3 -c 'import sys; sys.exit(sys.version_info < (3, 11))' || die "this needs Python 3.11 or newer (Ubuntu 24.04 has it)"
cmake_version=$(cmake --version | sed -n '1s/[^0-9]*\([0-9][0-9.]*\).*/\1/p')
printf '3.24\n%s\n' "$cmake_version" | sort -V -C || die "this needs CMake 3.24 or newer (yours is $cmake_version)"

# PyPNG: from the system if it's there, else the pinned wheel (pure Python, imported from the .whl).
if ! python3 -c 'import png' 2>/dev/null; then
    wheel="$work/cache/pypng-0.20220715.0-py3-none-any.whl"
    mkdir -p "$work/cache"
    if [[ ! -f "$wheel" ]]; then
        curl --fail --location --retry 3 -o "$wheel.part" \
            https://files.pythonhosted.org/packages/3e/b9/3766cc361d93edb2ce81e2e1f87dd98f314d7d513877a342d31b30741680/pypng-0.20220715.0-py3-none-any.whl
        mv "$wheel.part" "$wheel"
    fi
    echo "4a43e969b8f5aaafb2a415536c1a8ec7e341cd6a3f957fd5b5f32a4cfeed902c  $wheel" | sha256sum --check --quiet \
        || { rm -f "$wheel"; die "SHA-256 mismatch: PyPNG"; }
    export PYTHONPATH="$wheel${PYTHONPATH:+:$PYTHONPATH}"
fi

# Rust 1.90 or newer for Clockwork's tools; the pinned 1.100.0 in the work folder otherwise.
rust_ok() { have cargo && have rustc && printf '1.90\n%s\n' "$(rustc --version | cut -d' ' -f2)" | sort -V -C; }
if ! rust_ok; then
    export RUSTUP_HOME="$work/rust/rustup" CARGO_HOME="$work/rust/cargo"
    export PATH="$CARGO_HOME/bin:$PATH"
    if ! rust_ok; then
        say "Fetching Rust 1.100.0 into $work/rust ..."
        curl --proto '=https' --tlsv1.2 --fail --silent --show-error https://sh.rustup.rs \
            | sh -s -- -y --no-modify-path --profile minimal --default-toolchain 1.100.0
    fi
    rust_ok || die "couldn't set up Rust"
fi

# ---- the source ------------------------------------------------------------------
if [[ -f "$here/sm3dl-vr-source.tar.gz" ]]; then
    revision="$(cat "$here/SOURCE-REVISION")"
    src="$work/src"
    if [[ "$(cat "$src/.sm3dl-vr-revision" 2>/dev/null)" != "$revision" ]]; then
        say "Unpacking the source ($revision) ..."
        rm -rf "$src"
        mkdir -p "$src"
        tar -xzf "$here/sm3dl-vr-source.tar.gz" -C "$src"
        printf '%s\n' "$revision" > "$src/.sm3dl-vr-revision"
    fi
    export SM3DL_SOURCE_REVISION="$revision" SM3DL_SOURCE_STATE=release
elif [[ -f "$here/build.sh" && -f "$here/../../CMakeLists.txt" ]]; then
    src="$(cd "$here/../.." && pwd)"   # run from a checkout of the repo
else
    die "no sm3dl-vr-source.tar.gz next to this script"
fi

# ---- build -------------------------------------------------------------------------
# One compile job per 2 GB of free memory, at most one per core.
mem_gb=$(awk '/MemAvailable/ {print int($2 / 1048576)}' /proc/meminfo)
jobs=$(( mem_gb / 2 ))
(( jobs > $(nproc) )) && jobs=$(nproc)
(( jobs < 1 )) && jobs=1
say "Building with $jobs jobs in $work (the first build takes a while) ..."
SM3DL_FRAME_VR=1 SM3DL_FRAME_JOBS=$jobs bash "$src/tools/steam_frame/build.sh" --cartridge "$rom" "$work/frame"
package="$work/frame/package/SM3DLFrameVR"
[[ -f "$package/SuperMario3DLandRecompiled" ]] || die "the build didn't make a package"

# ---- install -------------------------------------------------------------------------
installer="$src/tools/steam_frame/install-sm3dl-vr.sh"
name_args=()
[[ -n "$name" ]] && name_args=(--name "$name")
if [[ -n "$frame" ]]; then
    bash "$installer" --frame "$frame" "${name_args[@]}" "$package"
else
    cat <<EOF

Built: $package
To put it on your Frame:
    bash "$installer" --frame steamos@<your headset> "$package"
EOF
fi
