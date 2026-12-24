#!/bin/sh
# Compares native.c with the translated code, on this PC. Usage: run.sh [cases for each function] [seed]
HERE=$(cd "$(dirname "$0")" && pwd)
VITA=$HERE/../../../vita
OUT=$(mktemp -d)
trap 'rm -r "$OUT"' EXIT
set -e
python3 -B "$HERE/extract.py" "$VITA/gen" "$VITA/src/native.c" > "$OUT/original.c"
FLAGS="-w -DFIFS_NATIVE_MAD -include $HERE/pc.h -std=gnu11 -O1 -fno-strict-aliasing -fwrapv -fsigned-char -fno-math-errno -ffp-contract=off -DRECOMP_NO_REG_CACHE -DRECOMP_NO_PROF_HOOKS -I$VITA/inc -I$VITA/ext/include -I$VITA/ext/src -I$VITA/ext/src/kernel"
gcc $FLAGS -c "$OUT/original.c" -o "$OUT/original.o"
gcc $FLAGS $SANITIZE -c "$VITA/src/native.c" -o "$OUT/native.o"
gcc $FLAGS -c "$HERE/test.c" -o "$OUT/test.o"
gcc $SANITIZE "$OUT"/*.o -lm -no-pie -Wl,--unresolved-symbols=ignore-all -o "$OUT/test"
"$OUT/test" "$HERE/../../../work/disc/default.xbe" "$@" || echo "DIFFERENT with the plain code"
echo "The same with the console's vector code"
gcc $FLAGS $SANITIZE -D__ARM_NEON -DRECOMP_NO_SIMD_NEON -I"$HERE/neon" -c "$VITA/src/native.c" -o "$OUT/native.o"
gcc $SANITIZE "$OUT"/*.o -lm -no-pie -Wl,--unresolved-symbols=ignore-all -o "$OUT/test"
"$OUT/test" "$HERE/../../../work/disc/default.xbe" "$@" || echo "DIFFERENT with the vector code"
echo "The video functions' vector code as ARM code (qemu), against their plain code"
awk '/^\/\* ---- /{p=/Videos: /} p' "$VITA/src/native.c" > "$OUT/video.inc"
ARM="clang --target=arm-linux-gnueabihf -mcpu=cortex-a15 -mfpu=neon -mthumb -O2 -ffreestanding -fno-stack-protector -fno-builtin -fno-strict-aliasing -fsigned-char -DFIFS_NATIVE_MAD -I$OUT -I$HERE/arm"
$ARM -c "$HERE/arm/side.c" -o "$OUT/arm_neon.o"
$ARM -DPLAIN -c "$HERE/arm/side.c" -o "$OUT/arm_plain.o"
$ARM -c "$HERE/arm/test.c" -o "$OUT/arm_test.o"
clang --target=arm-linux-gnueabihf -nostdlib -static -fuse-ld=lld "$OUT/arm_neon.o" "$OUT/arm_plain.o" "$OUT/arm_test.o" -o "$OUT/arm_test"
qemu-arm-static "$OUT/arm_test"
