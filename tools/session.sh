#!/bin/sh
# Drives the desktop build without a window.
#   session.sh start [seconds] [VARIABLE=value...]   runs it in the background
#   session.sh press <button[+button][:ms]>...       one press after another
#   session.sh shot <file.png>                       newest complete frame
#   session.sh stacks                                where every thread is
#   session.sh stop                                  ends the run this script started
PORT=$(cd "$(dirname "$0")/.." && pwd)
RUN=${SESSION_DIR:-${TMPDIR:-/tmp}/fifastreet-session}
case "$1" in
start)
	shift
	SECONDS_MAX=${1:-300}
	[ $# -gt 0 ] && shift
	mkdir -p "$RUN" "$PORT/work/save"
	[ -f "$RUN/pid" ] && pkill -TERM -P "$(cat "$RUN/pid")" && sleep 1
	rm -f "$RUN"/fb*.*
	: > "$RUN/pad"
	cd "$PORT/work"
	env RECOMP_MUTE=1 RECOMP_HEADLESS=1 RECOMP_PB_EXEC=1 RECOMP_VBLANK=paced RECOMP_AC97_READY=1 \
		RECOMP_USB=1 RECOMP_PAD_LIVE="$RUN/pad" RECOMP_GPU=1 RECOMP_PRESENT_DUMP="$RUN/fb" RECOMP_PRESENT_DUMP_EVERY=60 "$@" \
		timeout -s KILL "$SECONDS_MAX" "${GAME:-./build-pc/fifastreet}" "$PORT/work/disc" "${SAVE:-$PORT/work/save}" > "$RUN/log" 2>&1 &
	echo $! > "$RUN/pid"
	;;
press)
	shift
	for b in "$@"; do
		echo "$b" >> "$RUN/pad"
		sleep 0.7
	done
	;;
shot)
	# The newest dump may still be being written. 2x multisampled surfaces are 1280 wide
	f=$(ls -t "$RUN"/fb*.* | sed -n 2p)
	[ -n "$f" ] || { echo "no frames yet"; exit 1; }
	magick "$f" -resize '640x480!' "$2"
	echo "$f"
	ls -t "$RUN"/fb*.* | tail -n +6 | xargs -r rm -f
	;;
stacks)
	# Where every thread is, printed to the log
	pid=$(pgrep -P "$(cat "$RUN/pid")")
	from=$(wc -l < "$RUN/log")
	python3 -c 'import ctypes, os, sys, time
c = ctypes.CDLL(None)
for t in os.listdir("/proc/%s/task" % sys.argv[1]):
	c.syscall(234, int(sys.argv[1]), int(t), 10)
	time.sleep(0.02)' "$pid"
	tail -n +"$from" "$RUN/log" | grep STACK
	;;
stop)
	pkill -TERM -P "$(cat "$RUN/pid")"
	;;
esac
