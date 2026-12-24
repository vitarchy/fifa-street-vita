#!/usr/bin/env python3
"""order.py -- Where the console spends its time, as an order for the linker: the busiest functions of the game side by side

Usage: order.py <elf> <pcs.bin>... > vita/pgo/order.txt    (runs of FIFS_PC taken with that ELF)

The Cortex-A9 has 32 KB of instruction cache and few page entries, and the game's code is 10 MB: scattered, its hot
functions keep pushing each other out. The output are objcopy options that rename their sections to .text.sorted.<n>,
which GNU ld's own script places together and in order. CMakeLists.txt applies them to game_lto.o
"""
import bisect
import collections
import os
import struct
import subprocess
import sys

T = os.path.join(os.environ["VITASDK"], "bin/arm-vita-eabi-")
syms = []
for line in subprocess.run([T + "nm", "-n", "-S", sys.argv[1]], capture_output=True, text=True).stdout.splitlines():
	f = line.split()
	if len(f) == 4 and f[2] in "tT":
		syms.append((int(f[0], 16) & ~1, int(f[1], 16), f[3]))
starts = [v for v, z, n in syms]
home = next(v for v, z, n in syms if n == "pc_anchor")
hits = collections.Counter()
for path in sys.argv[2:]:
	d = open(path, "rb").read()
	magic, used, anchor, secs = struct.unpack_from("<4I", d)
	assert magic == 0x31534350
	for lr, pc in struct.iter_unpack("<2I", d[16:16 + used * 8]):
		for at in ((pc, 4), (lr & ~3, 1)):  # the caller is in use too
			i = bisect.bisect_right(starts, at[0] - (anchor - home)) - 1
			if at[0] and 0 <= i < len(syms) - 1 and at[0] - (anchor - home) < syms[i][0] + syms[i][1]:
				hits[syms[i]] += at[1]
size = 0
for n, ((at, z, name), c) in enumerate(hits.most_common()):
	if not name.startswith(("sub_", "recomp_")):
		continue
	size += z
	for kind in (".text.hot.", ".text."):
		print(f"--rename-section {kind}{name}=.text.sorted.{n:04d}")
print(f"{len(hits)} functions, {size // 1024} KB", file=sys.stderr)
