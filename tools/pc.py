#!/usr/bin/env python3
"""pc.py -- Reads a run of program counters (src/vita_pc.c): the busiest functions and addresses of each thread

Usage: pc.py <pcs.bin> [<elf>] [-t game|gpu|gl] [-n lines] [-a function]    -a: that function, address by address

The ELF is the one the console ran: vita/build-pgo/fifastreet by default.
"""
import argparse
import bisect
import collections
import os
import struct
import subprocess

P = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
T = os.path.join(os.environ["VITASDK"], "bin/arm-vita-eabi-")
a = argparse.ArgumentParser()
a.add_argument("bin")
a.add_argument("elf", nargs="?", default=P + "/vita/build-pgo/fifastreet")
a.add_argument("-t", default="")
a.add_argument("-n", type=int, default=25)
a.add_argument("-a", default="")
a = a.parse_args()

d = open(a.bin, "rb").read()
magic, used, anchor, secs = struct.unpack_from("<4I", d)
assert magic == 0x31534350
rows = list(struct.iter_unpack("<2I", d[16:16 + used * 8]))
syms = []
for line in subprocess.run([T + "nm", "-n", "-C", a.elf], capture_output=True, text=True).stdout.splitlines():
	f = line.split(None, 2)
	if len(f) == 3 and f[1] in "tTwW" and not f[2].startswith("$"):
		syms.append((int(f[0], 16) & ~1, f[2]))
delta = anchor - next(v for v, n in syms if n == "pc_anchor")
starts = [v for v, n in syms]
end = starts[-1] + 0x10000


def name(pc):
	pc -= delta
	if not starts[0] <= pc < end:
		return "(outside: system library)"
	return syms[bisect.bisect_right(starts, pc) - 1][1]


for z, label in enumerate(("game", "gpu", "gl")):
	if a.t and a.t != label:
		continue
	mine = [(pc, lr & ~3) for lr, pc in rows if lr & 3 == z]
	if not mine:
		continue
	idle = sum(1 for pc, lr in mine if not pc)
	print(f"== {label}: {len(mine)} samples, waiting {100 * idle / len(mine):.1f}%")
	run = [(pc, lr) for pc, lr in mine if pc]
	if a.a:
		by = collections.Counter(pc - delta for pc, lr in run if name(pc) == a.a)
		lo, hi = min(by), max(by) + 4
		dis = subprocess.run([T + "objdump", "-d", "-l", "--no-show-raw-insn", f"--start-address={lo - 64}", f"--stop-address={hi + 32}", a.elf], capture_output=True, text=True).stdout
		for line in dis.splitlines():
			at = line.split(":")[0].strip()
			try:
				n = by.get(int(at, 16), 0) if ":\t" in line else 0
			except ValueError:
				n = 0
			print(f"{100 * n / len(mine):5.2f}% " if n else "       ", line)
		continue
	by = collections.Counter(name(pc) for pc, lr in run)
	callers = collections.defaultdict(collections.Counter)
	for pc, lr in run:
		callers[name(pc)][name(lr)] += 1
	for n, c in by.most_common(a.n):
		who = ", ".join(f"{k} {100 * v // c}%" for k, v in callers[n].most_common(2) if k != n)
		print(f"{100 * c / len(mine):5.1f}%  {n[:60]}   {'< ' + who[:110] if who else ''}")
