#!/bin/sh
# Steam Frame launcher for Super Mario 3D Land. Steam runs it inside Steam
# Linux Runtime 4 (arm64). Saves and settings live in $XDG_DATA_HOME, outside
# the install folder, so a reinstall keeps them.
here=$(cd "$(dirname "$0")" && pwd)
: "${XDG_DATA_HOME:=$HOME/.local/share}"
export XDG_DATA_HOME
state="$XDG_DATA_HOME/SM3DLFrame"
logs="$state/logs"
mkdir -p "$state/userdata" "$logs"
[ -f "$logs/run.log" ] && mv -f "$logs/run.log" "$logs/run.previous.log"
# First run: English, the same as build.sh --language en.
[ -f "$state/userdata/settings.ini" ] || printf 'language=1\n' > "$state/userdata/settings.ini"
export SM3DL_DATA_DIR="$state/userdata"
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
