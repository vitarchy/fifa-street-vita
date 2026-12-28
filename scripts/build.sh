#!/bin/sh
# build.sh -- Builds the FIFA Street VPK from the files of your own disc, in one command
#
# Copyright (C) 2026 vitarchy
#
# This program is free software: you can redistribute it and/or modify it under the terms of the
# GNU General Public License, version 3. See the LICENSE file for details.
#
# usage: scripts/build.sh <folder with default.xbe and data/> [build folder]
#
# What it does, each step skipped when its result is already there:
#   1. checks default.xbe (FIFA Street for Xbox, Europe)
#   2. fetches xboxrecomp and vitaGL at the commits this release was made with, and applies this port's patches
#   3. translates the game's executable to C and prepares that code for the Vita
#   4. builds vitaGL and the port: <build folder>/fifastreet.vpk
#
# Needs: git, cmake, ninja, python3 (with capstone), clang and lld (23 or newer), and VitaSDK
# ($VITASDK) with: vdpm vitaShaRK math-neon SceShaccCgExt taihen
# JOBS sets the number of compilers (default: one per GB of free memory).
# The generated code is a translation of the game: it stays in the build folder and must not be shared.
set -eu

XBOXRECOMP_URL=https://github.com/sp00nznet/xboxrecomp
XBOXRECOMP_COMMIT=e71693bb389e604cefd2f39dc35cc18b1a8ff5c2
VITAGL_URL=https://github.com/Rinnegatamante/vitaGL
XBE_SHA256=8a67bfb82f8a7b99c957c17803a5626b5f27f93dfff4bc32ea3815941aa220a0

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }
fail() { printf 'error: %s\n' "$*" >&2; exit 1; }

[ $# -ge 1 ] || fail "usage: $0 <folder with default.xbe and data/> [build folder]"
DISC=$(realpath "$1")
REPO=$(realpath "$(dirname "$0")/..")
BUILD=$(realpath -m "${2:-$REPO/build}")

for tool in git cmake ninja make python3 clang ld.lld; do
	command -v $tool > /dev/null || fail "$tool is missing"
done
python3 -c 'import capstone' 2> /dev/null || fail "python3 needs the capstone module (pip install capstone)"
# The profile of the translated code was written by LLVM 23, and a clang older than its profile refuses it
clang --target=armv7a-none-eabihf "-fprofile-instr-use=$REPO/vita/pgo/fifastreet.profdata" -fsyntax-only -x c /dev/null 2> /dev/null ||
	fail "clang $(clang -dumpversion) cannot read vita/pgo/fifastreet.profdata or has no ARM target: clang and lld 23 or newer are needed"
[ -n "${VITASDK:-}" ] && [ -x "$VITASDK/bin/arm-vita-eabi-gcc" ] || fail "VITASDK is not set (see https://vitasdk.org)"
export PATH="$VITASDK/bin:$PATH"
for lib in vitashark mathneon SceShaccCgExt taihen_stub; do
	[ -f "$VITASDK/arm-vita-eabi/lib/lib$lib.a" ] || fail "lib$lib.a missing in VitaSDK: vdpm vitaShaRK math-neon SceShaccCgExt taihen"
done
if [ -z "${JOBS:-}" ]; then
	free_mb=$(awk '/MemAvailable/ { print int($2 / 1024) }' /proc/meminfo 2> /dev/null || echo 4096)
	JOBS=$((free_mb / 1000))
	cores=$(nproc)
	[ "$JOBS" -le "$cores" ] || JOBS=$cores
	[ "$JOBS" -ge 1 ] || JOBS=1
fi
mkdir -p "$BUILD/tmp"
export TMPDIR="$BUILD/tmp"

# 1. The executable: every address in this port is one of this file's
[ -f "$DISC/default.xbe" ] || fail "$DISC/default.xbe: no such file"
echo "$XBE_SHA256  $DISC/default.xbe" | sha256sum -c --quiet - || fail "this default.xbe is not the one of FIFA Street for Xbox, Europe"

# 2. Sources at known commits
fetch() { # url commit folder patch
	[ ! -f "$3/.patched" ] || return 0
	say "Fetching $(basename "$1")"
	rm -rf "$3"
	git clone --quiet --filter=blob:none "$1" "$3"
	git -C "$3" -c advice.detachedHead=false checkout --quiet "$2"
	git -C "$3" apply "$4"
	touch "$3/.patched"
}
fetch "$XBOXRECOMP_URL" "$XBOXRECOMP_COMMIT" "$BUILD/xboxrecomp" "$REPO/patches/xboxrecomp.patch"
fetch "$VITAGL_URL" "$(cat "$REPO/vitagl/BASE")" "$BUILD/vitaGL" "$REPO/vitagl/vitagl-fifastreet.patch"

# 3. The game's code, translated to C and then prepared for the Vita (vita/tools/postgen.py)
if [ ! -f "$BUILD/gen/.done" ]; then
	say "Translating the game's executable (some minutes)"
	rm -rf "$BUILD/gen"; mkdir -p "$BUILD/gen"
	(cd "$BUILD/xboxrecomp"
	python3 -m tools.xbe_parser "$DISC/default.xbe" --json "$BUILD/analysis.json"
	python3 -m tools.disasm "$DISC/default.xbe" -v --force --seed-functions "$REPO/pc/config/seeds.json"
	python3 -m tools.func_id "$DISC/default.xbe" -v
	python3 -m tools.abi_analysis "$DISC/default.xbe" -v
	python3 -m tools.recomp "$DISC/default.xbe" --all --split 250 --game-name "FIFA Street" --gen-dir "$BUILD/gen") > "$BUILD/recomp.log" 2>&1 ||
		{ tail -20 "$BUILD/recomp.log"; fail "the translation failed (log: $BUILD/recomp.log)"; }
	rm -f "$BUILD/gen/recomp_types.h"	# the Vita has its own (vita/inc)
	touch "$BUILD/gen/.done"
fi
# Again whenever these change: they say which of the game's functions the port replaces. Only the files that differ are touched
if [ ! -f "$BUILD/gen-vita/.done" ] || [ -n "$(find "$REPO/vita/src" "$REPO/vita/tools" -newer "$BUILD/gen-vita/.done" \( -name '*.c' -o -name '*.py' \))" ]; then
	mkdir -p "$BUILD/gen-vita"
	rm -rf "$BUILD/gen-new"
	touch "$BUILD/gen-stamp"
	NATIVE=native,d3d,dpad python3 "$REPO/vita/tools/postgen.py" "$BUILD/gen" "$BUILD/gen-new" > "$BUILD/postgen.log"
	for f in "$BUILD/gen-new"/*; do
		cmp -s "$f" "$BUILD/gen-vita/${f##*/}" || cp "$f" "$BUILD/gen-vita/"
	done
	rm -rf "$BUILD/gen-new"
	mv "$BUILD/gen-stamp" "$BUILD/gen-vita/.done"
fi

# 4. vitaGL, then the port
if [ ! -f "$BUILD/vitaGL/libvitaGL.a" ]; then
	say "Building vitaGL"
	make -C "$BUILD/vitaGL" -j "$JOBS" NO_SPLASHSCREEN=1 LOG_ERRORS=1 HAVE_SHARK_LOG=1 HAVE_VERTEX_LAYOUT_CACHE=1 HAVE_SHADER_CACHE=1 \
		STORE_DEPTH_STENCIL=1 USE_SCRATCH_MEMORY=1 > "$BUILD/vitagl.log" 2>&1 || { tail -20 "$BUILD/vitagl.log"; fail "vitaGL did not build"; }
	mkdir -p "$BUILD/vitaGL-inc"
	cp "$BUILD/vitaGL/source/vitaGL.h" "$BUILD/vitaGL-inc/"
fi
say "Building the port with $JOBS jobs"
cmake -S "$REPO/vita" -B "$BUILD/vita" -G Ninja -DCMAKE_BUILD_TYPE=Release -DGEN_DIR="$BUILD/gen-vita" \
	-DVITAGL_LIB="$BUILD/vitaGL/libvitaGL.a" -DVITAGL_INC="$BUILD/vitaGL-inc" \
	-DNATIVE=native,d3d,dpad -DHOST_OPT=-O3 -DGCOV=use -DLTO=ON "-DPGO=$REPO/vita/pgo/fifastreet.profdata" > "$BUILD/vita.log"
ninja -C "$BUILD/vita" -j "$JOBS" >> "$BUILD/vita.log" 2>&1 || { grep -E 'error|undefined' "$BUILD/vita.log" | head -20; fail "the build failed (log: $BUILD/vita.log)"; }
cp "$BUILD/vita/fifastreet.vpk" "$BUILD/fifastreet.vpk"
say "Done: $BUILD/fifastreet.vpk"
