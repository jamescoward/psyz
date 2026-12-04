#!/usr/bin/env bash
# Run a command with devkitARM, in the current directory.
#
#   tools/3ds/dkp.sh make
#   tools/3ds/dkp.sh arm-none-eabi-gcc --version
#
# DEVKITPRO and DEVKITARM are set and the toolchain is on PATH. If devkitARM
# is installed natively ($DEVKITPRO, default /opt/devkitpro, holding
# devkitARM and libctru) the command runs here. Otherwise it runs in the
# devkitARM Docker image (set T3DS_DKP_DOCKER=1 to force that), with the
# current directory and this repository mounted at the same paths, so paths
# under them work unchanged. To mount more directories, list them in
# T3DS_MOUNTS, separated by newlines.
#
#   dkp.sh --native-check   exit 0 if the native toolchain will be used
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$here/images.sh"

dkp=${DEVKITPRO:-/opt/devkitpro}
native=0
if [ "${T3DS_DKP_DOCKER:-0}" != 1 ] && [ -x "$dkp/devkitARM/bin/arm-none-eabi-gcc" ] &&
    [ -x "$dkp/tools/bin/3dsxtool" ] && [ -f "$dkp/libctru/lib/libctru.a" ]; then
    native=1
fi
if [ "${1:-}" = --native-check ]; then
    [ $native = 1 ]
    exit
fi
if [ $native = 1 ]; then
    export DEVKITPRO=$dkp DEVKITARM=$dkp/devkitARM
    export PATH=$DEVKITARM/bin:$DEVKITPRO/tools/bin:$PATH
    exec "$@"
fi

"$here/setup.sh" dkp

repo=$(cd "$here/../.." && pwd)
mounts=(-v "$repo:$repo")
case "$PWD/" in
"$repo"/*) ;;
*) mounts+=(-v "$PWD:$PWD") ;;
esac

while IFS= read -r dir; do
    [ -n "$dir" ] && mounts+=(-v "$dir:$dir")
done <<<"${T3DS_MOUNTS:-}"

tty=()
[ -t 0 ] && [ -t 1 ] && tty=(-it)

exec docker run --rm "${tty[@]}" "${mounts[@]}" -w "$PWD" "$T3DS_DKP_IMAGE" \
    bash -c 'export PATH=$DEVKITARM/bin:$DEVKITPRO/tools/bin:$PATH; exec "$@"' dkp "$@"
