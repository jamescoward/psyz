#!/usr/bin/env bash
# Compile and link C files into a .3dsx, with the flags of devkitPro's 3DS
# template. For anything bigger (shaders, romfs, banners) write a Makefile
# and run it with dkp.sh.
#
#   tools/3ds/cc.sh -o build/test.3dsx test.c [more.c ...] [-I dir] [-D X] [-l citro3d]
#
# libctru and libm are always linked; tools/3ds is on the include path for
# t3ds.h.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

out=
args=()
libs=()
while [ $# -gt 0 ]; do
    case "$1" in
    -o) out=$2; shift 2 ;;
    -l) libs+=("-l$2"); shift 2 ;;
    -l*) libs+=("$1"); shift ;;
    *) args+=("$1"); shift ;;
    esac
done
[ -n "$out" ] && [ ${#args[@]} -gt 0 ] || {
    echo "usage: cc.sh -o OUT.3dsx SRC.c... [compiler flags] [-l LIB]" >&2
    exit 2
}
case "$out" in *.3dsx) ;; *) echo "cc.sh: output must end in .3dsx" >&2; exit 2 ;; esac
mkdir -p "$(dirname "$out")"
elf=${out%.3dsx}.elf

# Mount the directories of the output and of each source file.
dirs=$(cd "$(dirname "$out")" && pwd)
for a in "${args[@]}"; do
    [ -f "$a" ] && dirs+=$'\n'$(cd "$(dirname "$a")" && pwd)
done
export T3DS_MOUNTS=$(printf '%s\n%s\n' "${T3DS_MOUNTS:-}" "$dirs" | sort -u)

arch="-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft"
cflags="-g -Wall -O2 -mword-relocations -ffunction-sections $arch -D__3DS__"

script='set -e
cflags=$1 arch=$2 elf=$3 out=$4 inc=$5; shift 5
arm-none-eabi-gcc $cflags -I"$DEVKITPRO/libctru/include" -I"$inc" \
    -specs=3dsx.specs $arch "$@" -L"$DEVKITPRO/libctru/lib" -lctru -lm -o "$elf"
3dsxtool "$elf" "$out"'

exec "$here/dkp.sh" bash -c "$script" cc "$cflags" "$arch" "$elf" "$out" "$here" \
    "${args[@]}" "${libs[@]}"
