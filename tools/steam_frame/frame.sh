#!/usr/bin/env bash
# Install and drive Super Mario 3D Land on the Steam Frame over SSH, following
# the shared-Frame protocol (steam-frame-porting, sharing-frame.md): book it,
# check nothing else is running, stop only our own process, release after.
#
#   frame.sh install PACKAGE_DIR       claim, copy, register the Steam shortcut, hash-check, release
#   frame.sh claim [MINUTES]           book the Frame for a run (default 20)
#   frame.sh start [SEED_USERDATA]     launch through Steam with a test save (a copy of SEED, or
#                                      empty), SM3DL_FPS and SM3DL_CONTROL; it stops on its own
#                                      after FRAME_RUN_SECONDS (default 900)
#   frame.sh cmd 'LINE;LINE' [SHOT]    append control lines (hold/wait/tap/log); with SHOT, end with
#                                      "shot SHOT" and fetch it into $FRAME_OUT
#   frame.sh sample SECONDS            per-thread CPU (top -H) and the log so far, into $FRAME_OUT
#   frame.sh stop                      stop our game, fetch the log (and a VR run's dumps), clean
#                                      the test files
#   frame.sh refresh HZ                set the title's per-app SteamVR refresh rate (before launch)
#   frame.sh release                   give the booking back
#
# Everything after claim checks that the booking is still ours first. The
# test save lives in ~/.local/share/<title>/test, never in the player's
# own userdata.
#
# FRAME_HOST (default frame), FRAME_LOCK (default ~/.local/bin/frame-lock.sh),
# FRAME_SESSION (booking name), FRAME_PURPOSE, FRAME_OUT (default ./frame-run),
# FRAME_TITLE (SM3DLFrame, or SM3DLFrameVR for the VR build). diag.env also gets
# SM3DL_VR_DUMP_DIR (the test folder's dumps/); FRAME_DIAG_EXTRA adds more lines.
set -euo pipefail

host="${FRAME_HOST:-frame}"
lock="${FRAME_LOCK:-$HOME/.local/bin/frame-lock.sh}"
me="${FRAME_SESSION:-sm3dl-frame}"
purpose="${FRAME_PURPOSE:-SM3DL Frame port (flat): install and unattended course run}"
title="${FRAME_TITLE:-SM3DLFrame}"
dir="/home/steamos/devkit-game/$title"
state=".local/share/$title"
test="$state/test"
binary="[d]evkit-game/$title/SuperMario3DLandRecompiled"
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
out="${FRAME_OUT:-$PWD/frame-run}"

remote() { ssh -n -o ConnectTimeout=10 "$host" "$@"; }

claim() {
    local result
    if ! result=$("$lock" claim "$me" "$purpose" "${1:-20}"); then
        printf '%s\n' "$result" >&2
        exit 1
    fi
    case "$result" in
        "CLAIMED by $me for"*) printf '%s\n' "$result" ;;
        *) printf '%s\n' "$result" >&2; exit 1 ;;
    esac
}

ours() {
    local status
    status=$("$lock" status)
    case "$status" in
        "HELD by $me for"*) ;;
        *) echo "the Frame isn't booked by $me: $status" >&2; exit 1 ;;
    esac
}

guard() {
    # Exit non-zero if any other title or VR app is running.
    local busy
    busy=$(remote "ps -eo args | grep -E '[S]teamLaunch|[t]respasser-frame|[l]epton-steamlaunch|[d]evkit-game/' | grep -v 'devkit-game/$title/' || true")
    if [[ -n "$busy" ]]; then
        echo "Something else is running on the Frame:" >&2
        printf '%s\n' "$busy" >&2
        return 1
    fi
}

appid() {
    ssh -o ConnectTimeout=10 "$host" "python3 - $title" < "$here/frame_appid.py"
}

stop_own() {
    local pids
    pids=$(remote "pgrep -f '$binary' || true" | tr '\n' ' ')
    if [[ -n "$pids" ]]; then
        remote "kill $pids; sleep 3; pgrep -f '$binary' >/dev/null && kill -9 $pids || true"
        echo "stopped our own process: $pids"
    fi
}

case "${1:-}" in
install)
    package="${2:?package dir}"
    [[ -f "$package/SuperMario3DLandRecompiled" && -f "$package/BUILD-METADATA.json" ]] || {
        echo "not a package: $package" >&2; exit 2; }
    claim 15
    trap '"$lock" release "$me"' EXIT INT TERM
    guard
    remote "pgrep -f '$binary'" && { echo "our game is still running" >&2; exit 1; }
    rsync -a --delete "$package/" "$host:$dir/"
    if ! appid >/dev/null 2>&1; then
        parms=$(printf '{"gameid":"%s","directory":"%s","force_appid":"","argv":["LAUNCH-STEAM-FRAME.sh"],"env":{},"settings":{"steam_play":"0","compat_tool":"SteamLinuxRuntime_4-arm64"},"lepton_args":""}' "$title" "$dir")
        remote "python3 ~/devkit-utils/steam-client-create-shortcut --parms '$parms'"
    fi
    read -r id gameid < <(appid)
    echo "app id $id (game id $gameid)"
    remote "cd $dir && python3 -c 'import hashlib,json;m=json.load(open(\"BUILD-METADATA.json\"));bad=[f for f,h in m[\"files\"].items() if hashlib.sha256(open(f,\"rb\").read()).hexdigest()!=h];print(\"installed copy:\", \"ok\" if not bad else bad, len(m[\"files\"]), \"files\", m[\"source_revision\"][:12], m[\"source_state\"])'"
    ;;
claim)
    claim "${2:-20}"
    ;;
start)
    seed="${2:-}"
    ours
    guard
    remote "pgrep -f '$binary'" && { echo "our previous run is still alive" >&2; exit 1; }
    remote "rm -rf ~/$test && mkdir -p ~/$test/ctl ~/$test/userdata && : > ~/$test/ctl/cmd"
    if [[ -n "$seed" ]]; then
        rsync -a --exclude '*.lock' "$seed/" "$host:$test/userdata/"
        # A seed from Windows has CRLF lines, and the settings parser then reads every switch
        # as off (gpu_renderer included). Drop the stale ROM path too.
        remote "sed -i -e 's/\r\$//' -e 's/^game_path=.*/game_path=/' ~/$test/userdata/settings.ini 2>/dev/null || true"
    fi
    remote "grep -q '^language=' ~/$test/userdata/settings.ini 2>/dev/null || echo language=1 >> ~/$test/userdata/settings.ini"
    # One-shot: the launcher sources this and deletes it.
    remote "mkdir -p ~/$test/dumps && printf 'export SM3DL_DATA_DIR=%s\nexport SM3DL_CONTROL=%s\nexport SM3DL_FPS=1\nexport SM3DL_ALON_TRACE=1\nexport SM3DL_RUN_SECONDS=%s\nexport SM3DL_VR_DUMP_DIR=%s\n%s\n' \"\$HOME/$test/userdata\" \"\$HOME/$test/ctl\" '${FRAME_RUN_SECONDS:-900}' \"\$HOME/$test/dumps\" '${FRAME_DIAG_EXTRA:-}' > ~/$state/diag.env"
    read -r id gameid < <(appid)
    remote "printf 'steam://rungameid/%s\n' $gameid > ~/.steam/steam.pipe"
    for _ in $(seq 1 30); do
        sleep 2
        remote "test -f ~/$state/diag.env" || break
    done
    if remote "test -f ~/$state/diag.env"; then
        remote "rm -f ~/$state/diag.env"
        echo "the launcher never read diag.env: the launch didn't start" >&2
        exit 1
    fi
    echo "launched $title ($id)"
    ;;
cmd)
    ours
    lines="${2:?lines}"
    shot="${3:-}"
    [[ -n "$shot" ]] && lines="$lines;shot $shot"
    printf '%s\n' "$lines" | tr ';' '\n' | ssh -o ConnectTimeout=10 "$host" "cat >> ~/$test/ctl/cmd"
    if [[ -n "$shot" ]]; then
        mkdir -p "$out"
        for _ in $(seq 1 240); do
            if remote "test -s ~/$test/ctl/$shot.png"; then
                sleep 1
                scp -q "$host:$test/ctl/$shot.png" "$out/$shot.png"
                echo "$out/$shot.png"
                exit 0
            fi
            remote "pgrep -f '$binary' >/dev/null" || { echo "the game isn't running" >&2; exit 1; }
            sleep 1
        done
        echo "no screenshot $shot" >&2
        exit 1
    fi
    ;;
sample)
    ours
    seconds="${2:-10}"
    mkdir -p "$out"
    pid=$(remote "pgrep -f '^/home/steamos/$binary'")
    [[ -n "$pid" ]] || { echo "the game isn't running" >&2; exit 1; }
    remote "top -H -b -d $seconds -n 2 -p $pid | awk '/^top -/{n++} n==2' | head -40" > "$out/threads.txt"
    remote "cat /proc/$pid/status | grep -E 'VmRSS|Threads'; cat /proc/$pid/task/*/stat | awk '{print \$2, \$39}' | sort | uniq -c | sort -rn | head -20" > "$out/placement.txt" || true
    scp -q "$host:$state/logs/run.log" "$out/run.log"
    cat "$out/threads.txt"
    ;;
stop)
    ours
    stop_own || true
    mkdir -p "$out"
    scp -q "$host:$state/logs/run.log" "$out/run.log" || true
    scp -q -r "$host:$test/dumps" "$out/" 2>/dev/null || true
    remote "rm -rf ~/$test ~/$state/diag.env"
    echo "log: $out/run.log"
    ;;
refresh)
    hz="${2:?refresh rate}"
    ours
    remote "pgrep -f '$binary'" && { echo "the title is running; set its refresh rate before launch" >&2; exit 1; }
    read -r id gameid < <(appid)
    remote "/opt/steamvr/bin/linuxarm64/vrcmd --set-settings-float steam.app.$id.preferredRefreshRate $hz >/dev/null 2>&1; /opt/steamvr/bin/linuxarm64/vrcmd --settings-float steam.app.$id.preferredRefreshRate"
    ;;
release)
    "$lock" release "$me"
    ;;
*)
    sed -n '2,27p' "$0"
    exit 2
    ;;
esac
