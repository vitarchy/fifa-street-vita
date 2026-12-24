#!/usr/bin/env python3
"""calls.py -- Reads the game's stacks (src/vita_pc.c, FIFS_PC_STACK=1): each function's time with all it calls

Usage: calls.py <stacks.bin> [-d depth] [-m least percent] [-i lines] [-r function]    -i: a flat list of the functions instead of the tree
"""
import argparse, bisect, collections, glob, os, re, struct

P = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
a = argparse.ArgumentParser()
a.add_argument("bin")
a.add_argument("-d", type=int, default=9)
a.add_argument("-m", type=float, default=2)
a.add_argument("-i", type=int, default=0)
a.add_argument("-r", default="", help="the tree from this function on")
a = a.parse_args()
root = int(a.r, 16) if a.r else 0

starts, direct = set(), {}
for p in glob.glob(P + "/work/gen/recomp_0*.c"):
	for l in open(p, errors="replace"):
		m = re.match(r"void sub_([0-9A-F]{8})\(void\)", l)
		if m:
			starts.add(int(m[1], 16))
		for r, t in re.findall(r"PUSH32\(esp, 0x([0-9A-F]+)u\); RECOMP_ABI_CALL\(0x([0-9A-F]+)u", l):
			direct[int(r, 16)] = int(t, 16)
starts = sorted(starts)
inside = lambda v: starts[bisect.bisect_right(starts, v) - 1]

w = struct.unpack(f"<{os.path.getsize(a.bin) // 4}I", open(a.bin, "rb").read())
i, total, incl, tree = 0, 0, collections.Counter(), {}
while i < len(w):
	n = w[i]
	found = w[i + 2:i + 2 + n]
	i += 2 + n
	total += 1
	chain, last = [], None	# innermost first; what an old frame left behind does not fit
	for v in found:
		t = direct.get(v)
		if t is not None and last is not None and t != last:
			continue
		if t is not None and last is None:
			chain.append(t)
		last = inside(v)
		chain.append(last)
	for f in set(chain):
		incl[f] += 1
	if root:
		if root not in chain:
			continue
		chain = chain[:chain.index(root) + 1]
	node = tree
	for f in reversed(chain):
		node = node.setdefault(f, [0, {}])
		node[0] += 1
		node = node[1]
print(total, "samples")


def show(node, depth):
	for f, (c, below) in sorted(node.items(), key=lambda x: -x[1][0]):
		if 100 * c / total >= a.m and depth < a.d:
			print(f"{100 * c / total:5.1f}% {'  ' * depth}{f:06X}")
			show(below, depth + 1)


if a.i:
	for f, c in incl.most_common(a.i):
		print(f"{100 * c / total:5.1f}% {f:06X}")
else:
	show(tree, 0)
