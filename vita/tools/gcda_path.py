#!/usr/bin/env python3
"""gcda_path.py -- Moves GCC's counts (.gcda) to another folder, so that they work wherever the sources are

Usage: gcda_path.py <in.gcda> <out.gcda> <old folder> <new folder> <sources>

GCC knows a static function by a checksum of the whole path of its file, its name and its object, and any function
has another of its line, path and name. A build in another folder does not find the counts of the static ones, and says
nothing. Here both are worked out for every function of <sources>, and the old ones are changed for the new ones.
"""
import os
import re
import struct
import sys

TABLE = []
for i in range(256):
	c = i << 24
	for _ in range(8):
		c = (c << 1 ^ 0x04C11DB7 if c & 0x80000000 else c << 1) & 0xFFFFFFFF
	TABLE.append(c)


def crc(value, text):
	for b in text.encode() + b"\0":
		value = (value << 8 & 0xFFFFFFFF) ^ TABLE[value >> 24 ^ b]
	return value


def main():
	source, target, old, new, tree = sys.argv[1:]
	own = os.path.basename(source)[:-5]
	change, ids = {}, {}
	home = next(os.path.relpath(os.path.join(f, own), tree) for f, _, n in os.walk(tree) if own in n)
	thing = "CMakeFiles/fifastreet.dir/" + home
	# Its own file, the headers and the pieces included, as GCC writes them: "../" stays in the path
	files = {home}
	for folder, _, names in os.walk(tree):
		files.update(os.path.relpath(os.path.join(folder, n), tree) for n in names if n.endswith((".h", ".inc")))
	for p in list(files):
		with open(os.path.join(tree, p), encoding="utf-8", errors="replace") as f:
			for name in re.findall(r'^\s*#\s*include\s+"(\.\./[^"]+)"', f.read(), re.M):
				if os.path.exists(os.path.join(tree, os.path.dirname(p), name)):
					files.add(f"{os.path.dirname(p)}/{name}")
	for rel in files:
		with open(os.path.join(tree, rel), encoding="utf-8", errors="replace") as f:
			for number, line in enumerate(f, 1):
				if line[0] in " \t\n#/*}":
					continue
				a, b = crc(number, f"{old}/{rel}"), crc(number, f"{new}/{rel}")
				for name in set(re.findall(r"[A-Za-z_]\w*", line)):
					change[crc(a, name)] = crc(b, name)
					ids[crc(0, name) & 0x7FFFFFFF] = None
					ids[crc(crc(crc(0, f"{old}/{rel}"), name), thing) & 0x7FFFFFFF] = crc(crc(crc(0, f"{new}/{rel}"), name), thing) & 0x7FFFFFFF
	with open(source, "rb") as f:
		d = bytearray(f.read())
	if d[:4] != b"adcg":
		sys.exit(f"{source}: not a little-endian .gcda")
	at, moved, lost = 16, 0, 0
	while at + 8 <= len(d):
		tag, length = struct.unpack_from("<Ii", d, at)
		if not tag:
			break
		if tag == 0x01000000 and length == 12:
			ident, was = struct.unpack_from("<2I", d, at + 8)
			if ident in ids:
				struct.pack_into("<2I", d, at + 8, ids[ident] or ident, change.get(was, was))
				moved += 1
			else:
				lost += 1
		at += 8 + max(length, 0)
	with open(target, "wb") as f:
		f.write(d)
	print(f"{own}: counts of {moved} functions, {lost} not recognised")
	return 1 if lost else 0


sys.exit(main())
