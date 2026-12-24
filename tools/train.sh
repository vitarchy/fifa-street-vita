#!/bin/sh
# train.sh -- Plays the desktop build that counts every branch and makes the profile for the Vita build
#
# Usage: train.sh             everything, about 20 minutes: gen, build, run, merge
#        train.sh gen|build   the code the Vita runs, for the desktop, in work/build-train
#        train.sh run         demo matches at random stadiums in two games, menus and a match in another
#        train.sh demos <name> one more game of demo matches: the original stream code can crash at the start here (a race)
#        train.sh merge       vita/pgo/fifastreet.profdata (use: cmake -DLTO=ON -DPGO=<that file>)
#        train.sh clean       deletes work/build-train
# MATCHES=<n> demo matches per game (4), JOBS=<n> compilers (3), VITA=<folder> tree to train (vita), TRAIN=<folder> where (work/build-train)
P="$(cd "$(dirname "$0")/.." && pwd)"
V="${VITA:-$P/vita}"
B="${TRAIN:-$P/work/build-train}"
S="$P/tools/session.sh"

session() {
	SESSION_DIR="$B/$1"
	SAVE="$B/$1/save"
	GAME="$B/build/fifastreet-train"
	LLVM_PROFILE_FILE="$B/raw/$1-%p%c.profraw"
	export SESSION_DIR SAVE GAME LLVM_PROFILE_FILE
	rm -rf "$B/$1"; mkdir -p "$B/$1" "$B/raw"
	cp -r "$P/work/save" "$SAVE"
	"$S" start 1500
}
stadium() { tail -n "+$1" "$SESSION_DIR/log" | grep -aoE 'stadium.[a-z0-9_]+\.big' | head -1; }
# Waits for a match to load after line $1 of the log
loaded() {
	for t in $(seq 60); do
		N="$(stadium "$1")"
		[ -n "$N" ] && return
		sleep 5
	done
	return 1
}

demos() {
	session "$1"
	from=1
	for i in $(seq "${MATCHES:-4}"); do
		loaded "$from" || break
		sleep 100
		"$S" shot "$B/$1-$i.png" > /dev/null
		echo "$1 $i $N $(grep -a 'FPS\] [0-9]' "$SESSION_DIR/log" | tail -1 | cut -c7-45)"
		from=$(wc -l < "$SESSION_DIR/log")
		"$S" press start
	done
	"$S" stop
}

menus() {
	session menus
	sleep 25
	for i in $(seq 12); do grep -aq '\.mus' "$SESSION_DIR/log" && break; "$S" press start; sleep 1; "$S" press a; sleep 2; done
	for b in down up; do "$S" press $b; sleep 1; done
	from=$(wc -l < "$SESSION_DIR/log")
	for i in $(seq 8); do "$S" press a; sleep 2; done
	loaded "$from" || echo "menus: no match"
	sleep 15
	for i in $(seq 15); do "$S" press lup:900 a lright:900 x b lleft:900 rt+a y ldown:600; done
	"$S" shot "$B/menus.png" > /dev/null
	echo "menus $N"
	"$S" stop
}

gen() { nice python3 "$P/tools/train/gen.py" "$V/tools" "$V/gen" "$B/gen"; }
build() {
	cmake -S "$P/tools/train" -B "$B/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DVITA="$V" -DGENERATED_DIR="$B/gen" > /dev/null &&
		nice ninja -C "$B/build" -j"${JOBS:-3}" fifastreet-train > "$B/ninja.log" 2>&1 || { grep -E 'error|undefined' "$B/ninja.log" | head -20; exit 1; }
}
run() {
	rm -rf "$B/raw"
	demos demo1 & sleep 20
	demos demo2 & menus
	wait
}
merge() {
	mkdir -p "$P/vita/pgo"
	# --sparse: what never ran carries no counts, and is compiled as usual. Left out: the waits for the
	# graphics chip and for the next frame, and the header's one-liners, which would hide what is hot
	llvm-profdata merge --sparse --no-function='^sub_00251E30$|^sub_001669E9$|^sub_000A7BF0$|^sub_00259430$|:(xbox_hostaddr|recomp_shim|recomp_fp_top_ptr|recomp_fpcw_ptr|XMM_.*|MMX_.*)$' -o "$P/vita/pgo/fifastreet.profdata" "$B"/raw/*.profraw
}

mkdir -p "$B"
case "$1" in
gen|build|run|menus|merge) "$1" ;;
demos) demos "$2" ;;
clean) rm -rf "$B" ;;
'') gen && build && run && merge ;;
*) sed -n '2,12p' "$0" | sed 's/^# \?//' ;;
esac
