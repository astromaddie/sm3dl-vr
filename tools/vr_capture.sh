#!/bin/bash
# Capture and replay one frame of course 1-1 with an SM3DL_VR build, unattended (Git Bash on Windows).
#
#   tools/vr_capture.sh <game dir> <work dir> [seed userdata dir]
#
# <game dir> holds an SM3DL_VR build's SuperMario3DLandRecompiled.exe with the usual dist files.
# Without a seed it starts from an empty save and goes through the first-run dialogs (declining
# StreetPass), the file select, the opening and the World 1 map. That first-run part sometimes hangs
# on a blank title after the StreetPass prompt, so pass the userdata of a run that reached the map. Everything it writes goes under
# <work dir>: userdata, control files, screenshots and the capture. Needs Python with numpy and Pillow.
#
# Presses are two 1-frame taps three frames apart. The game's 30 Hz logic only sees a press edge on
# its own tick, so a single tap is missed about half the time and a long hold is never seen.
set -euo pipefail
GAME=$1 WORK=$2 SEED=${3:-}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
rm -rf "$WORK"
mkdir -p "$WORK/ctl" "$WORK/capture"
if [ -n "$SEED" ]; then cp -r "$SEED" "$WORK/userdata"; else mkdir -p "$WORK/userdata"; fi
rm -f "$WORK"/userdata/*.lock
grep -q '^resolution=' "$WORK/userdata/settings.ini" 2>/dev/null || echo 'resolution=1' >> "$WORK/userdata/settings.ini"
: > "$WORK/ctl/cmd"
win() { cygpath -w "$1"; }
( cd "$GAME" && SM3DL_DATA_DIR="$(win "$WORK/userdata")" SM3DL_NO_DIALOG=1 SM3DL_FPS=1 SM3DL_TEST_HIDDEN=1 \
    SM3DL_CONTROL="$(win "$WORK/ctl")" SM3DL_VR_CAPTURE="$(win "$WORK/capture")" \
    ./SuperMario3DLandRecompiled.exe > "$WORK/game.log" 2>&1 ) &
GAME_PID=$!
trap 'kill $GAME_PID 2>/dev/null || true; taskkill //F //IM SuperMario3DLandRecompiled.exe >/dev/null 2>&1 || true' EXIT
shots=0
step() { # step "<cmd>;<cmd>": run the commands, then wait for a screenshot after them
    local name="s$((shots++))"
    IFS=';' read -ra c <<< "$1"
    printf '%s\n' "${c[@]}" "shot $name" >> "$WORK/ctl/cmd"
    for _ in $(seq 1 600); do [ -f "$WORK/ctl/$name.png" ] && return 0; sleep 0.5; done
    echo "no screenshot $name" >&2; exit 1
}
same() { # the last two screenshots show the same screen (a press that wasn't seen)
    python -c "import sys
from PIL import Image, ImageChops, ImageStat
a, b = (Image.open(p).convert('L').resize((99, 119)) for p in sys.argv[1:])
sys.exit(0 if sum(ImageStat.Stat(ImageChops.difference(a, b)).mean) < 2 else 1)" \
        "$WORK/ctl/s$((shots - 2)).png" "$WORK/ctl/s$((shots - 1)).png"
}
tap() { # press, and press again while the screen doesn't change (up to 4 tries)
    for _ in 1 2 3 4; do
        step "hold $1 1;wait 2;hold $1 1;wait ${2:-150}"
        [ "$shots" -ge 2 ] && same || return 0
    done
}
settle() { # wait without pressing anything until the screen changes (up to 20 s)
    for _ in $(seq 1 20); do
        step "wait 60"
        same || return 0
    done
}
sleep 25
step "wait 10"                            # a first screenshot to compare against
if [ -z "$SEED" ]; then
    tap a 100; tap a 100; tap a 100       # welcome and two StreetPass notes
    tap b 60                              # don't activate StreetPass (never press A here)
    settle                                # a blank lower screen, then "did not activate": presses
    settle                                # in the blank phase leave the title stuck
    tap a 200                             # "did not activate"
fi
tap a 200                                 # title
tap a 200                                 # file select: file A
[ -z "$SEED" ] && tap a 200               # substitute Mii note
for _ in 1 2 3 4 5 6 7 8; do tap a 400; done   # the opening, up to the World 1 map
step "hold right 4;wait 120"              # onto the 1-1 node
tap a 600                                 # enter 1-1
step "wait 300"
touch "$WORK/capture/trigger"
for _ in $(seq 1 120); do [ -f "$WORK/capture/captured" ] && break; sleep 0.5; done
python "$ROOT/tools/vr_analyze.py" jobs "$(win "$WORK/capture")" > "$WORK/jobs.log"
for _ in $(seq 1 240); do [ -f "$WORK/capture/replayed" ] && break; sleep 0.5; done
python "$ROOT/tools/vr_analyze.py" report "$(win "$WORK/capture")"
