#!/usr/bin/env bash
# Check that the 3DS toolchain, emulator, logging, screenshots and input all
# work: builds selftest/main.c, runs it, and checks the result.
#
#   tools/3ds/selftest.sh [OUTDIR]     (default: tools/3ds/selftest/out)
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:-$here/selftest/out}
mkdir -p "$out"
out=$(cd "$out" && pwd)

"$here/cc.sh" -o "$out/selftest.3dsx" "$here/selftest/main.c"

status=0
"$here/run.sh" -s -t 60 -o "$out" -i "waitlog selftest: ready; press a; wait 0.3; touch 100 50" \
    "$out/selftest.3dsx" || status=$?
if [ $status != 0 ]; then
    echo "selftest: FAIL, run.sh exited $status (see $out)" >&2
    exit 1
fi

shot=$out/shots/screens.png
[ -f "$shot" ] || { echo "selftest: FAIL, no screenshot" >&2; exit 1; }

# Check one pixel per screen. Done with ffmpeg in the emulator image, so the
# host needs nothing extra.
source "$here/images.sh"
pixel() { # pixel X Y -> RRGGBB
    docker run --rm -v "$out/shots:/s:ro" --entrypoint ffmpeg "$T3DS_AZAHAR_IMAGE" \
        -loglevel error -i /s/screens.png -vf "crop=1:1:$1:$2" -f rawvideo -pix_fmt rgb24 - |
        od -An -tx1 | tr -d ' \n'
}
top=$(pixel 200 120)
bottom=$(pixel 200 360)
if [ "$top" != ff8000 ] || [ "$bottom" != 0040ff ]; then
    echo "selftest: FAIL, screen colours: top $top (want ff8000), bottom $bottom (want 0040ff)" >&2
    exit 1
fi

echo "selftest: pass ($out)"
