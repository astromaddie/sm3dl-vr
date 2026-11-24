#!/bin/sh
# Steam Frame launcher for Super Mario 3D Land. Steam runs it inside Steam
# Linux Runtime 4 (arm64). Saves and settings live in $XDG_DATA_HOME, outside
# the install folder, so a reinstall keeps them. The flat title (SM3DLFrame)
# and the VR one (SM3DLFrameVR) share the saves in SM3DLFrame/userdata; each
# has its own logs and one-shot diag.env, in a folder named after its own.
here=$(cd "$(dirname "$0")" && pwd)
: "${XDG_DATA_HOME:=$HOME/.local/share}"
export XDG_DATA_HOME
state="$XDG_DATA_HOME/$(basename "$here")"
saves="$XDG_DATA_HOME/SM3DLFrame/userdata"
logs="$state/logs"
mkdir -p "$saves" "$logs"
[ -f "$logs/run.log" ] && mv -f "$logs/run.log" "$logs/run.previous.log"
# First run: English, the same as build.sh --language en.
[ -f "$saves/settings.ini" ] || printf 'language=1\n' > "$saves/settings.ini"
export SM3DL_DATA_DIR="$saves"
# A launch from the headset has nobody to click a dialog.
export SM3DL_NO_DIALOG=1
# One-shot diagnostics armed by tools/steam_frame/frame.sh: read, then deleted.
if [ -f "$state/diag.env" ]; then
    . "$state/diag.env"
    rm -f "$state/diag.env"
fi
cd "$here" || exit 1
# An unattended run (diag.env) stops on its own even if its driver goes away.
if [ -n "${SM3DL_RUN_SECONDS:-}" ]; then
    exec timeout -k 10 "$SM3DL_RUN_SECONDS" "$here/SuperMario3DLandRecompiled" "$@" >"$logs/run.log" 2>&1
fi
exec "$here/SuperMario3DLandRecompiled" "$@" >"$logs/run.log" 2>&1
