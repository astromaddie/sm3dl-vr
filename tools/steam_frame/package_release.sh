#!/usr/bin/env bash
# Packages a Super Mario 3D Land VR release for the Steam Frame:
#
#   tools/steam_frame/package_release.sh 0.1.0
#
# Makes build/release/ with SM3DLVR-v<version>-SteamFrame-install.zip, SHA256SUMS and
# RELEASE-METADATA.json. There's no game in the ZIP: it holds this commit's source,
# build-sm3dl-vr.sh (builds the game from the player's own ROM on an x86-64 Linux or
# WSL PC) and install-sm3dl-vr.sh (puts it on the Frame as a normal library entry).
# Run it from a clean, committed tree.
set -euo pipefail

version="${1:?usage: package_release.sh VERSION}"
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="$root/build/release"
stem="SM3DLVR-v$version-SteamFrame"
# The release files are the committed ones, with LF line ends. The clean check
# reads a CRLF checkout (Windows, seen from WSL) and an LF one alike.
git_() { git -c core.autocrlf=false -c safe.directory='*' -C "$root" "$@"; }

[[ -z "$(git -c core.autocrlf=true -c safe.directory='*' -C "$root" status --porcelain)" ]] || {
    echo "the tree has uncommitted changes: commit first, so the release says what it was built from" >&2; exit 1; }
commit="$(git_ rev-parse HEAD)"

rm -rf "$out"
mkdir -p "$out/$stem/steam"
git_ archive --format=tar.gz -o "$out/$stem/sm3dl-vr-source.tar.gz" HEAD
printf '%s\n' "$commit" > "$out/$stem/SOURCE-REVISION"
git_ show "HEAD:tools/steam_frame/build-sm3dl-vr.sh" > "$out/$stem/build-sm3dl-vr.sh"
git_ show "HEAD:tools/steam_frame/install-sm3dl-vr.sh" > "$out/$stem/install-sm3dl-vr.sh"
git_ show "HEAD:tools/steam_frame/steam_shortcut.py" > "$out/$stem/steam/steam_shortcut.py"
git_ show "HEAD:LICENSE" > "$out/$stem/LICENSE.txt"
cat > "$out/$stem/README.txt" <<EOF
Super Mario 3D Land VR $version for Steam Frame
==============================================

A VR port of Super Mario 3D Land for the Steam Frame, built on Okxmir's
super-mario-3d-land-recompiled. There's no game in this download: the game
code is recompiled from your own ROM on your PC, so you need

  - your own decrypted European ROM (CTR-P-AREP), .3ds, .cci or .cxi
  - an x86-64 Linux PC, or WSL (Ubuntu 24.04) on Windows, with about 6 GB free
  - a Steam Frame you can reach over SSH

From this folder on the PC:

    ./build-sm3dl-vr.sh "Super Mario 3D Land (Europe).3ds" --frame steamos@frame.local

It asks to apt install any build tools you're missing, fetches the pinned
pieces (each checked by SHA-256), builds the game and installs it on the
Frame. Steam on the headset restarts once while it adds "Super Mario 3D
Land VR" to the library.

Already built it? ./install-sm3dl-vr.sh --frame steamos@frame.local PACKAGE
puts a package on the headset, and ./install-sm3dl-vr.sh --frame
steamos@frame.local --uninstall takes it off again. Saves and vr.ini live in
~/.local/share/SM3DLFrame/userdata on the headset and survive both.

The package you build has the game in it, so keep it to your own headset.

Source: https://github.com/astromaddie/sm3dl-vr (built from $commit)
MIT, see LICENSE.txt.
EOF
chmod +x "$out/$stem/build-sm3dl-vr.sh" "$out/$stem/install-sm3dl-vr.sh"

python3 - "$out" "$stem" <<'EOF'
import os, sys, zipfile
out, stem = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(os.path.join(out, stem + "-install.zip"), "w", zipfile.ZIP_DEFLATED) as z:
    for directory, _, names in sorted(os.walk(os.path.join(out, stem))):
        for name in sorted(names):
            path = os.path.join(directory, name)
            info = zipfile.ZipInfo(os.path.relpath(path, out), (2026, 1, 1, 0, 0, 0))
            info.external_attr = (0o100755 if name.endswith(".sh") else 0o100644) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(info, open(path, "rb").read())
EOF
(cd "$out" && sha256sum "$stem-install.zip" > SHA256SUMS)
cat > "$out/RELEASE-METADATA.json" <<EOF
{
  "name": "Super Mario 3D Land VR",
  "version": "$version",
  "source_commit": "$commit",
  "zip_sha256": "$(cut -d' ' -f1 "$out/SHA256SUMS")",
  "contents": "source, build and install scripts; no game code or data",
  "game": "Super Mario 3D Land, Europe (CTR-P-AREP), from the player's own ROM",
  "target": "Valve Steam Frame (Linux arm64, Steam Linux Runtime 4, OpenXR)"
}
EOF
rm -rf "${out:?}/$stem"
ls -la "$out"
