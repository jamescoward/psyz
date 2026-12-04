#!/usr/bin/env bash
# Run a .3dsx in Azahar on a virtual display and report what it did.
#
#   tools/3ds/run.sh [-t SECONDS] [-o OUTDIR] [-i INPUT] APP.3dsx
#
#   -t SECONDS  stop after this long (default 60); exit status 124
#   -o OUTDIR   where results go (default ./t3ds-out); emptied first
#   -i INPUT    input to send, see below
#   -q          don't echo the program's debug messages
#   -s          strict: fail with 126 if the program read or wrote unmapped
#               memory (Azahar logs those accesses and carries on)
#
# The program talks back through svcOutputDebugString (see t3ds.h):
#   any message          copied to OUTDIR/debug.txt and echoed here
#   "@t3ds shot NAME"    both screens saved to OUTDIR/shots/NAME.png
#   "@t3ds exit CODE"    run ends; run.sh exits with CODE
#
# Screenshots are 400x480: the top screen at (0,0), the bottom screen at
# (40,240), both 1:1. OUTDIR/last.png is taken when the run ends, however it
# ends. OUTDIR/azahar_log.txt is Azahar's full log.
#
# INPUT is a list of steps, separated by ';' or newlines, run in order from
# the start of the run:
#   wait SECONDS          sleep
#   waitlog TEXT          wait until a debug message contains TEXT
#   press KEY [SECONDS]   hold a button (default 0.1 s)
#   touch X Y [SECONDS]   touch the bottom screen at X,Y (0-319, 0-239)
#   shot NAME             take a screenshot now
# KEY: a b x y l r zl zr start select home up down left right (d-pad),
#      pad-up pad-down pad-left pad-right (circle pad),
#      cs-up cs-down cs-left cs-right (c-stick)
#
# Exit status: the program's code from "@t3ds exit", 124 on timeout, 125 if
# the program or the emulator ended without "@t3ds exit", 126 for unmapped
# memory accesses with -s, 2 for bad arguments. Unmapped accesses are always
# reported on stderr.
set -uo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$here/images.sh"

timeout_s=60
outdir=./t3ds-out
input=
quiet=0
strict=0
while getopts "t:o:i:qsh" opt; do
    case $opt in
    t) timeout_s=$OPTARG ;;
    o) outdir=$OPTARG ;;
    i) input=$OPTARG ;;
    q) quiet=1 ;;
    s) strict=1 ;;
    *) sed -n '2,/^set /p' "$0" | sed '$d;s/^# \{0,1\}//'; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# = 1 ] || { echo "usage: run.sh [-t SECONDS] [-o OUTDIR] [-i INPUT] [-q] [-s] APP.3dsx" >&2; exit 2; }
app=$1
[ -f "$app" ] || { echo "run.sh: no such file: $app" >&2; exit 2; }
[[ $timeout_s =~ ^[0-9]+$ ]] || { echo "run.sh: -t needs whole seconds" >&2; exit 2; }

"$here/setup.sh" azahar || exit 125

app_dir=$(cd "$(dirname "$app")" && pwd)
app_name=$(basename "$app")
mkdir -p "$outdir"
outdir=$(cd "$outdir" && pwd)
rm -rf "$outdir/.home" "$outdir/shots" "$outdir/debug.txt" "$outdir/last.png" \
    "$outdir/azahar_log.txt" "$outdir/azahar_stdout.txt"
mkdir -p "$outdir/shots" "$outdir/.home"
: >"$outdir/debug.txt"
azlog=$outdir/.home/.local/share/azahar-emu/log/azahar_log.txt

# Mesa's shader cache is kept between runs: it makes start-up faster.
cache=${XDG_CACHE_HOME:-$HOME/.cache}/t3ds/mesa
mkdir -p "$cache"

name=t3ds-$$-$RANDOM
inside='
Xvfb :1 -screen 0 400x480x24 -nolisten tcp >/dev/null 2>&1 &
for _ in $(seq 1 100); do [ -e /tmp/.X11-unix/X1 ] && break; sleep 0.05; done
export DISPLAY=:1
openbox >/dev/null 2>&1 &
mkdir -p "$HOME/.config/azahar-emu"
cp /cfg/qt-config.ini "$HOME/.config/azahar-emu/"
exec azahar -f "/app/$1" >/out/azahar_stdout.txt 2>&1'

if ! docker run -d --rm --name "$name" \
    -v "$app_dir:/app:ro" -v "$here/azahar:/cfg:ro" -v "$outdir:/out" \
    -v "$cache:/mesa-cache" -e MESA_SHADER_CACHE_DIR=/mesa-cache \
    -e HOME=/out/.home --entrypoint bash "$T3DS_AZAHAR_IMAGE" \
    -c "$inside" t3ds "$app_name" >/dev/null; then
    echo "run.sh: could not start the emulator container" >&2
    exit 125
fi

running() { [ "$(docker inspect -f '{{.State.Running}}' "$name" 2>/dev/null)" = true ]; }

# The window lags the emulated screens a little, and right after boot it can
# still be black when the program asks for a screenshot. So a capture that is
# all black is retried for up to ~0.75 s, well inside the program's 1 s hold.
shot_inside='
for try in 1 2 3 4 5 6; do
    ffmpeg -loglevel error -y -f x11grab -draw_mouse 0 -video_size 400x480 \
        -i :1 -frames:v 1 "$1" || exit 1
    ffmpeg -loglevel quiet -i "$1" -f rawvideo -pix_fmt rgb24 - 2>/dev/null |
        tr -d "\000" | head -c 1 | grep -q . && exit 0
    sleep 0.1
done'

shot() { # shot NAME
    docker exec "$name" bash -c "$shot_inside" shot "/out/$1" </dev/null ||
        echo "run.sh: screenshot $1 failed" >&2
}

xdo() { docker exec "$name" env DISPLAY=:1 xdotool "$@" </dev/null; }

keysym() {
    case $1 in
    a) echo a ;; b) echo s ;; x) echo z ;; y) echo x ;;
    l) echo q ;; r) echo w ;; zl) echo 1 ;; zr) echo 2 ;;
    start) echo m ;; select) echo n ;; home) echo b ;;
    up) echo t ;; down) echo g ;; left) echo f ;; right) echo h ;;
    pad-up) echo Up ;; pad-down) echo Down ;; pad-left) echo Left ;; pad-right) echo Right ;;
    cs-up) echo i ;; cs-down) echo k ;; cs-left) echo j ;; cs-right) echo l ;;
    *) return 1 ;;
    esac
}

run_input() {
    local step cmd a1 a2 a3 k
    while IFS= read -r step; do
        read -r cmd a1 a2 a3 <<<"$step"
        case $cmd in
        "") ;;
        wait) sleep "$a1" ;;
        waitlog)
            local text=${step#*waitlog }
            until grep -qF -- "$text" "$outdir/debug.txt"; do sleep 0.1; done ;;
        press)
            k=$(keysym "$a1") || { echo "run.sh: unknown key $a1" >&2; continue; }
            xdo keydown "$k" sleep "${a2:-0.1}" keyup "$k" ;;
        touch)
            xdo mousemove $((40 + a1)) $((240 + a2)) mousedown 1 sleep "${a3:-0.1}" mouseup 1 ;;
        shot) shot "shots/$a1.png" ;;
        *) echo "run.sh: unknown input step: $step" >&2 ;;
        esac
    done < <(tr ';' '\n' <<<"$input")
}

input_pid=
cleanup() {
    [ -n "$input_pid" ] && kill "$input_pid" 2>/dev/null
    docker kill "$name" >/dev/null 2>&1
    [ -f "$azlog" ] && cp "$azlog" "$outdir/azahar_log.txt"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

if [ -n "$input" ]; then
    run_input &
    input_pid=$!
fi

status=
seen=0
deadline=$((SECONDS + timeout_s))
while :; do
    if [ -f "$azlog" ]; then
        mapfile -t msgs < <(sed -n 's/.*OutputDebugString:[0-9]*: //p' "$azlog" | tail -n +$((seen + 1)))
        for m in "${msgs[@]}"; do
            seen=$((seen + 1))
            printf '%s\n' "$m" >>"$outdir/debug.txt"
            [ $quiet = 1 ] || printf '%s\n' "$m"
            read -r tag cmd arg _ <<<"$m"
            [ "$tag" = "@t3ds" ] || continue
            case $cmd in
            shot)
                if [[ $arg =~ ^[A-Za-z0-9_-]+$ ]]; then shot "shots/$arg.png"
                else echo "run.sh: bad screenshot name '$arg'" >&2; fi ;;
            exit)
                [[ $arg =~ ^[0-9]+$ ]] && status=$arg || status=1
                break 2 ;;
            esac
        done
    fi
    if [ -f "$azlog" ] && grep -q 'Kernel <Info> .*Cleaning up process' "$azlog"; then
        echo "run.sh: the program ended without @t3ds exit" >&2
        status=125
        break
    fi
    if ! running; then
        echo "run.sh: the emulator quit without @t3ds exit (see $outdir/azahar_log.txt)" >&2
        status=125
        break
    fi
    if [ $SECONDS -ge $deadline ]; then
        echo "run.sh: timed out after ${timeout_s}s" >&2
        status=124
        break
    fi
    sleep 0.1
done

running && shot last.png

if [ -f "$azlog" ]; then
    bad=$(grep -c 'UnmappedAccess' "$azlog")
    if [ "$bad" -gt 0 ]; then
        echo "run.sh: $bad unmapped memory access(es), first:" >&2
        grep -m1 'UnmappedAccess' "$azlog" | sed 's/.*UnmappedAccess:[0-9]*: /  /' >&2
        [ $strict = 1 ] && [ "$status" = 0 ] && status=126
    fi
fi
exit "$status"
