#!/bin/sh
# Checks the graphics thread's NEON code on this PC, as ARM code; the A15 only spares us a division routine
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mktemp -d)
trap 'rm -r "$OUT"' EXIT
awk '/^uint32_t consts_load_neon/{p=1} p{print} p&&/^}/{exit}' "$HERE/../../../vita/ext/src/kernel/nv2a_vsh_interp.c" > "$OUT/loader.inc"
clang --target=arm-linux-gnueabihf -mcpu=cortex-a15 -mfpu=neon -mthumb -O2 -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -static -fuse-ld=lld -I"$OUT" "$HERE/test.c" -o "$OUT/test"
qemu-arm-static "$OUT/test"
awk '/^void yuy2_row_neon/{p=1} p{print} p&&/^}/{exit}' "$HERE/../../../vita/ext/src/kernel/nv2a_gpu_gl.inc" > "$OUT/yuy2.inc"
clang --target=arm-linux-gnueabihf -mcpu=cortex-a15 -mfpu=neon -mthumb -O2 -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -static -fuse-ld=lld -I"$OUT" "$HERE/yuy2.c" -o "$OUT/yuy2"
qemu-arm-static "$OUT/yuy2"
