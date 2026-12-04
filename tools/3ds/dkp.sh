#!/usr/bin/env bash
# Run a command in the devkitARM image, in the current directory.
#
#   tools/3ds/dkp.sh make
#   tools/3ds/dkp.sh arm-none-eabi-gcc --version
#
# The current directory and this repository are mounted at the same paths
# inside the container, so paths under them work unchanged. DEVKITPRO and
# DEVKITARM are set and the toolchain is on PATH. To mount more directories,
# list them in T3DS_MOUNTS, separated by newlines.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$here/images.sh"
"$here/setup.sh"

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
