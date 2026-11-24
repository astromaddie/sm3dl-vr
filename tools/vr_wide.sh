#!/bin/bash
# Milestone 2 runs with an SM3DL_VR build, unattended (Git Bash on Windows), from a seed save that
# reached the World 1 map (see vr_capture.sh for the route and its press rules).
#
#   tools/vr_wide.sh capture <game dir> <work dir> <seed userdata> [wide params]
#       Into 1-1, then at several points along the course: a capture with the game camera, then
#       one with the capture camera (SM3DL_VR_WIDE, default dist=3,pitch=50,fov=70), each replayed
#       from the same fixed eye poses (vr_analyze.py views). Each lands in <work>/<point>_<cam>/.
#   tools/vr_wide.sh logic <game dir> <work dir> <seed userdata> <script> [wide params]
#       Into 1-1 with the tick-keyed input script (SM3DL_VR_SCRIPT) and the per-tick state log
#       (SM3DL_VR_STATE) in <work>/state.csv. With wide params the capture camera is on all along.
#   VR_CLIP=log|off passes SM3DL_VR_CLIP through (the actor clipping probe; "off" changes logic).
set -euo pipefail
MODE=$1 GAME=$(cd "$2" && pwd) WORK=$3 SEED=$4   # GAME absolute: cleanup matches the exe path
shift 4
SCRIPT=
if [ "$MODE" = logic ]; then SCRIPT=$1; shift; fi
WIDE=${1:-}
[ "$MODE" = capture ] && WIDE=${WIDE:-dist=3,pitch=50,fov=70}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
rm -rf "$WORK"
mkdir -p "$WORK/ctl" "$WORK/capture"
cp -r "$SEED" "$WORK/userdata"
rm -f "$WORK"/userdata/*.lock
grep -q '^resolution=' "$WORK/userdata/settings.ini" 2>/dev/null || echo 'resolution=1' >> "$WORK/userdata/settings.ini"
: > "$WORK/ctl/cmd"
win() { cygpath -w "$1"; }
ENVS=(SM3DL_DATA_DIR="$(win "$WORK/userdata")" SM3DL_NO_DIALOG=1 SM3DL_FPS=1 SM3DL_TEST_HIDDEN=1
      SM3DL_CONTROL="$(win "$WORK/ctl")" SM3DL_VR_STATE="$(win "$WORK/state.csv")")
if [ "$MODE" = capture ]; then
    ENVS+=(SM3DL_VR_CAPTURE="$(win "$WORK/capture")" SM3DL_VR_WIDE="$WIDE,file=$(win "$WORK/wide")")
else
    cp "$SCRIPT" "$WORK/script.txt"
    ENVS+=(SM3DL_VR_SCRIPT="$(win "$WORK/script.txt")")
    [ -n "$WIDE" ] && ENVS+=(SM3DL_VR_WIDE="$WIDE")
    [ -n "${VR_DUMP:-}" ] && ENVS+=(SM3DL_VR_DUMP="$(win "$WORK")")   # heap dumps for finding state
fi
[ -n "${VR_MARIO:-}" ] && ENVS+=(SM3DL_VR_MARIO="$VR_MARIO")          # Mario's position, once found
[ -n "${VR_CLIP:-}" ] && ENVS+=(SM3DL_VR_CLIP="$VR_CLIP")             # clipping probe: log, or off (logic changes)
( cd "$GAME" && env "${ENVS[@]}" ./SuperMario3DLandRecompiled.exe > "$WORK/game.log" 2>&1 ) &
GAME_PID=$!
cleanup() {
    kill $GAME_PID 2>/dev/null || true
    # only the game in <game dir> (other runs may be going from other copies)
    powershell.exe -NoProfile -Command "Get-CimInstance Win32_Process -Filter \"Name='SuperMario3DLandRecompiled.exe'\" |
        Where-Object { \$_.ExecutablePath -like '$(win "$GAME")*' } | ForEach-Object { Stop-Process -Id \$_.ProcessId -Force }" \
        >/dev/null 2>&1 || true
}
trap cleanup EXIT
shots=0
step() {
    local name="s$((shots++))"
    IFS=';' read -ra c <<< "$1"
    printf '%s\n' "${c[@]}" "shot $name" >> "$WORK/ctl/cmd"
    for _ in $(seq 1 600); do [ -f "$WORK/ctl/$name.png" ] && return 0; sleep 0.5; done
    echo "no screenshot $name" >&2; exit 1
}
same() {
    python -c "import sys
from PIL import Image, ImageChops, ImageStat
a, b = (Image.open(p).convert('L').resize((99, 119)) for p in sys.argv[1:])
sys.exit(0 if sum(ImageStat.Stat(ImageChops.difference(a, b)).mean) < 2 else 1)" \
        "$WORK/ctl/s$((shots - 2)).png" "$WORK/ctl/s$((shots - 1)).png"
}
tap() {
    for _ in 1 2 3 4; do
        step "hold $1 1;wait 2;hold $1 1;wait ${2:-150}"
        [ "$shots" -ge 2 ] && same || return 0
    done
}
sleep 25
step "wait 10"
tap a 200                                 # title
tap a 200                                 # file select: file A
# the opening, up to the World 1 map. The map camera has had the same heap address in every run
# from this seed (16fa1ba0 is 1-1's), so press until it shows rather than a fixed count.
for _ in $(seq 1 16); do
    grep -q "active camera 177b4e14" "$WORK/game.log" && break
    tap a 300
done
step "wait 120"
[ "$MODE" = logic ] && touch "$WORK/script.txt.go"   # the script starts when the course camera appears
tap right 120                             # onto the 1-1 node
for _ in 1 2 3; do                        # enter 1-1
    tap a 600
    grep -q "active camera 16fa1ba0" "$WORK/game.log" && break
    tap right 120
done
grep -q "active camera 16fa1ba0" "$WORK/game.log" || { echo "never got into 1-1" >&2; exit 1; }

if [ "$MODE" = logic ]; then
    for _ in $(seq 1 600); do [ -f "$WORK/script.txt.done" ] && break; sleep 0.5; done
    [ -f "$WORK/script.txt.done" ] || { echo "script didn't finish" >&2; exit 1; }
    step "wait 30"
    exit 0
fi

step "wait 300"
capture() { # capture <name>: one capture, replayed from the fixed eye poses, moved to <work>/<name>
    touch "$WORK/capture/trigger"
    for _ in $(seq 1 120); do [ -f "$WORK/capture/captured" ] && break; sleep 0.5; done
    python "$ROOT/tools/vr_analyze.py" views "$(win "$WORK/capture")" > "$WORK/capture/views.log"
    for _ in $(seq 1 240); do [ -f "$WORK/capture/replayed" ] && break; sleep 0.5; done
    python "$ROOT/tools/vr_analyze.py" report "$(win "$WORK/capture")" > "$WORK/capture/report.log" || true
    mkdir -p "$WORK/$1"
    mv "$WORK/capture"/* "$WORK/$1/"
}
point() { # point <name>: the game camera, then the capture camera, a few frames apart
    step "wait 2"
    sleep 1
    cp "$WORK/ctl/s$((shots - 1)).png" "$WORK/$1_screen.png"
    capture "$1_game"
    touch "$WORK/wide"
    step "wait 20"
    capture "$1_wide"
    rm -f "$WORK/wide"
    step "wait 20"
}
point start
step "hold cright 100;wait 30"                       # along the path to the right (the course runs right)
point mid
step "hold cright+a 10;hold cright 90;wait 30"       # on, with a jump
point ahead
step "hold cright+a 10;hold cright 90;hold cright+a 10;hold cright 60;wait 30"
point far
