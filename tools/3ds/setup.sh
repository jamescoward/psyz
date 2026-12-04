#!/usr/bin/env bash
# Make sure Docker is running and the images tools/3ds needs are present.
#
#   setup.sh [dkp] [azahar]   start dockerd if needed, pull missing images
#                             (both images if none is named; dkp is skipped
#                             when devkitARM is installed natively, see dkp.sh)
#   setup.sh --pull     also pull images that are already present (update them)
#   setup.sh --stop     stop dockerd again afterwards if this script started it
#                       (for an environment setup script, which must not leave
#                       a daemon running)
#
# Starting dockerd needs root. The images are large: devkitARM about 2 GB,
# Azahar about 7.4 GB.
set -euo pipefail

source "$(dirname "${BASH_SOURCE[0]}")/images.sh"

force_pull=0
stop_after=0
want=()
for arg in "$@"; do
    case "$arg" in
    --pull) force_pull=1 ;;
    --stop) stop_after=1 ;;
    dkp) want+=("$T3DS_DKP_IMAGE") ;;
    azahar) want+=("$T3DS_AZAHAR_IMAGE") ;;
    *) echo "setup.sh: unknown argument $arg" >&2; exit 2 ;;
    esac
done

if [ ${#want[@]} = 0 ]; then
    want=("$T3DS_AZAHAR_IMAGE")
    "$(dirname "${BASH_SOURCE[0]}")/dkp.sh" --native-check || want+=("$T3DS_DKP_IMAGE")
fi

started=0
if ! docker info >/dev/null 2>&1; then
    command -v dockerd >/dev/null || { echo "setup.sh: dockerd is not installed" >&2; exit 1; }
    [ "$(id -u)" = 0 ] || { echo "setup.sh: starting dockerd needs root" >&2; exit 1; }
    log=${TMPDIR:-/tmp}/t3ds-dockerd.log
    echo "setup.sh: starting dockerd (log: $log)" >&2
    nohup dockerd >"$log" 2>&1 &
    started=1
    for _ in $(seq 1 60); do
        docker info >/dev/null 2>&1 && break
        sleep 1
    done
    docker info >/dev/null 2>&1 || { echo "setup.sh: dockerd did not start, see $log" >&2; exit 1; }
fi

for image in "${want[@]}"; do
    if [ $force_pull = 1 ] || ! docker image inspect "$image" >/dev/null 2>&1; then
        echo "setup.sh: pulling $image" >&2
        for attempt in 1 2 3 4; do
            docker pull -q "$image" >/dev/null && break
            [ $attempt = 4 ] && { echo "setup.sh: could not pull $image" >&2; exit 1; }
            sleep $((attempt * 5))
        done
    fi
done

if [ $stop_after = 1 ] && [ $started = 1 ]; then
    pkill -x dockerd || true
    for _ in $(seq 1 30); do
        pgrep -x dockerd >/dev/null || break
        sleep 1
    done
fi
