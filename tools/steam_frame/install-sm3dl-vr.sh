#!/usr/bin/env bash
# Installs a Super Mario 3D Land VR package on a Valve Steam Frame as an ordinary
# Steam library entry.
#
#   ./install-sm3dl-vr.sh [PACKAGE]                      on the Frame itself (a terminal or SSH)
#   ./install-sm3dl-vr.sh --frame steamos@frame.local [PACKAGE]
#                                                        from a computer that can SSH to the Frame:
#                                                        copies the package over and runs this there
#   ./install-sm3dl-vr.sh --uninstall                    takes the library entry and the game
#                                                        folder away again (your saves stay)
#   --name NAME                                          a different library name and folder
#                                                        (default SM3DLVR, shown as Super Mario 3D Land VR)
#
# PACKAGE is the SM3DLFrameVR folder build-sm3dl-vr.sh made (default: the one next to
# this script). It holds the game built from your own ROM, so it's for your own headset.
#
# What it does on the Frame:
#   - copies the package to ~/Games/SM3DLVR (a reinstall replaces it, an upgrade too)
#   - keeps saves and vr.ini where they were, in ~/.local/share/SM3DLFrame/userdata
#   - adds "Super Mario 3D Land VR" to the Steam library, run in Steam Linux Runtime 4,
#     at 90 Hz. Steam restarts once for this, so don't run it while you're playing.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
name=SM3DLVR
label="Super Mario 3D Land VR"
frame=
uninstall=0
package=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --frame) frame="${2:?--frame needs an SSH address like steamos@frame.local}"; shift 2 ;;
        --name) name="${2:?--name needs a name}"; label="$name"; shift 2 ;;
        --uninstall) uninstall=1; shift ;;
        -h|--help) sed -n '2,21p' "$0"; exit 0 ;;
        *) package="$1"; shift ;;
    esac
done
[[ "$name" =~ ^[A-Za-z0-9._-]+$ ]] || { echo "install-sm3dl-vr: --name takes letters, digits, dots, dashes and underscores" >&2; exit 2; }

say() { printf '%s\n' "$*"; }
die() { printf 'install-sm3dl-vr: %s\n' "$*" >&2; exit 1; }

# ---- from a computer: run it on the Frame ------------------------------------
if [[ -n "$frame" ]]; then
    args=()
    [[ "$name" == SM3DLVR ]] || args=(--name "$name")
    tmp="/tmp/sm3dl-vr-install-$$"
    say "Copying the installer to $frame ..."
    ssh "$frame" "mkdir -p $tmp/steam"
    scp -q "$here/install-sm3dl-vr.sh" "$frame:$tmp/"
    scp -q "$here/steam/steam_shortcut.py" "$frame:$tmp/steam/" 2>/dev/null ||
        scp -q "$here/steam_shortcut.py" "$frame:$tmp/steam/"
    if [[ $uninstall == 1 ]]; then
        args+=(--uninstall)
    else
        package="${package:-$here/SM3DLFrameVR}"
        [[ -f "$package/SuperMario3DLandRecompiled" ]] || die "no game in $package: build it first (build-sm3dl-vr.sh)"
        say "Copying the game ($(du -sh "$package" | cut -f1)) ..."
        scp -q -r "$package" "$frame:$tmp/SM3DLFrameVR"
        args+=("$tmp/SM3DLFrameVR")
    fi
    status=0
    ssh -t "$frame" "bash $tmp/install-sm3dl-vr.sh ${args[*]}" || status=$?
    ssh "$frame" "rm -rf $tmp"
    exit $status
fi

steam_root="$HOME/.local/share/Steam"
[[ "$(uname -m)" == "aarch64" && -d "$steam_root" ]] \
    || die "run this on the Steam Frame (or use --frame steamos@<headset> from a computer)"

install_dir="$HOME/Games/$name"
saves="${XDG_DATA_HOME:-$HOME/.local/share}/SM3DLFrame/userdata"
shortcut_tool="$here/steam/steam_shortcut.py"
[[ -f "$shortcut_tool" ]] || shortcut_tool="$here/steam_shortcut.py"
game_running() { pgrep -f "[G]ames/$name/SuperMario3DLandRecompiled" >/dev/null 2>&1; }
any_game_running() { pgrep -f '[r]eaper SteamLaunch' >/dev/null 2>&1; }

# ---- uninstall ---------------------------------------------------------------
if [[ $uninstall == 1 ]]; then
    any_game_running && die "a game is running; quit it first (Steam restarts to drop the entry)"
    python3 "$shortcut_tool" remove "$label"
    rm -rf "$install_dir" "${XDG_DATA_HOME:-$HOME/.local/share}/$name"
    say "$label is gone from the library. Your saves and vr.ini are still in $saves."
    exit 0
fi

package="${package:-$here/SM3DLFrameVR}"
[[ -f "$package/SuperMario3DLandRecompiled" && -f "$package/BUILD-METADATA.json" ]] \
    || die "no game in $package: build it first with build-sm3dl-vr.sh on your PC"
game_running && die "$label is running; quit it first"
any_game_running && die "a game is running; quit it first (Steam restarts once during the install)"
[[ -d "$steam_root/steamapps/common/SteamLinuxRuntime_4-arm64" ]] \
    || say "Heads up: Steam Linux Runtime 4 (arm64) isn't downloaded yet. Steam fetches it the first time you start the game."

# ---- files -------------------------------------------------------------------
say "Installing to $install_dir ..."
mkdir -p "$HOME/Games"
staging="$install_dir.new"
rm -rf "$staging"
cp -r "$package" "$staging"
mkdir -p "$staging/steam"
cp "$shortcut_tool" "$staging/steam/steam_shortcut.py"
cp "$here/install-sm3dl-vr.sh" "$staging/install-sm3dl-vr.sh"
(cd "$staging" && python3 - <<'EOF'
import hashlib, json, sys
m = json.load(open("BUILD-METADATA.json"))
bad = [f for f, h in m["files"].items() if hashlib.sha256(open(f, "rb").read()).hexdigest() != h]
if bad:
    sys.exit("these files don't match the build: %s" % ", ".join(bad))
print("Checked %d files (built from %s)." % (len(m["files"]), m["source_revision"][:12]))
EOF
)
chmod +x "$staging/LAUNCH-STEAM-FRAME.sh" "$staging/SuperMario3DLandRecompiled" "$staging/install-sm3dl-vr.sh"
rm -rf "$install_dir"
mv "$staging" "$install_dir"
mkdir -p "$saves"

# ---- the library entry -----------------------------------------------------------
say "Adding $label to the Steam library (Steam restarts for a moment) ..."
python3 "$install_dir/steam/steam_shortcut.py" add "$label" "$install_dir/LAUNCH-STEAM-FRAME.sh" "$install_dir" \
    --compat SteamLinuxRuntime_4-arm64 --refresh 90

cat <<EOF

Done. Start $label from your Steam library.

Saves and VR settings (vr.ini): $saves
The game's log: ${XDG_DATA_HOME:-$HOME/.local/share}/$name/logs/run.log
Run this again with a new build to upgrade; your saves stay.
To take it off again: $install_dir/install-sm3dl-vr.sh --uninstall
EOF
