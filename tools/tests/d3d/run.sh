#!/bin/sh
# run.sh -- Checks vita/src/d3d.c against the translated code. Usage: run.sh [calls] [seed]
T=$(cd "$(dirname "$0")" && pwd)
V=$T/../../../vita
B=$(mktemp -d) || exit 1
trap 'rm -rf "$B"' EXIT
CC="gcc -std=gnu11 -fno-strict-aliasing -include $T/shim.h -I$V/inc -I$V/ext/src $CFLAGS"
python3 "$T/extract.py" "$B/original.c" &&
	$CC -O1 -w -fwrapv -c "$B/original.c" -o "$B/original.o" &&
	$CC -O2 -Wall -c "$V/src/d3d.c" -o "$B/d3d.o" &&
	$CC -O2 -w "$T/test.c" "$B/original.o" "$B/d3d.o" -o "$B/test" -lm &&
	"$B/test" "$@"
