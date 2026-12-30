#!/bin/sh
# The d-pad in the menus: dpad.c over the game's own function, on this PC. First as the game has it, then with dpad.c. Every line should say 8, or 4 4
HERE=$(cd "$(dirname "$0")" && pwd)
VITA=$HERE/../../../vita
OUT=$(mktemp -d)
trap 'rm -r "$OUT"' EXIT
set -e
{ printf '#define RECOMP_GENERATED_CODE\n#include "recomp_types.h"\nvoid sub_00089120(void);\n'
awk '/^void sub_00089230\(void\)$/{p=1} p{print} p&&/^}/{exit}' "$VITA"/gen/recomp_0007.c | sed 's/^void sub_00089230(/void sub_00089230_game(/'; } > "$OUT/game.c"
sed -n '/^#include <math/,/not_code_site/p' "$HERE/../native/test.c" > "$OUT/head.inc"
gcc -w -include "$HERE/../native/pc.h" -std=gnu11 -O1 -fno-strict-aliasing -fwrapv -fsigned-char -DRECOMP_NO_REG_CACHE -DRECOMP_NO_PROF_HOOKS -I"$OUT" -I"$VITA/inc" -I"$VITA/ext/include" -I"$VITA/ext/src" -I"$VITA/ext/src/kernel" "$VITA/src/dpad.c" "$OUT/game.c" "$HERE/test.c" -lm -no-pie -Wl,--unresolved-symbols=ignore-all -o "$OUT/test"
FIFS_DPAD=0 "$OUT/test" "$HERE/../../../work/disc/default.xbe"
echo "With dpad.c"
"$OUT/test" "$HERE/../../../work/disc/default.xbe"
echo "Taps shorter than a frame"
gcc -Wall -O1 -I"$VITA/src" "$HERE/taps.c" -o "$OUT/taps"
"$OUT/taps"
