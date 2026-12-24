#!/usr/bin/env python3
"""texturas.py -- The disc's textures: what there is, which ones a dump used, and as PNG

Usage: texturas.py list                     table by kind and format
       texturas.py used <dump dir>          names the files of a RECOMP_TEX_DUMP and adds up their memory
       texturas.py png <text> <out dir>     textures whose path contains <text>, as PNG (needs ImageMagick)

Reads work/disc only. Textures live in EA's SHPX files, inside BIGF / C0FB archives with RefPack.
"""
import collections
import glob
import os
import struct
import subprocess
import sys

P = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(P, "../fifa-street-2-vita/profile/tools"))
from refpack import unpack  # noqa: E402

DATA = os.path.join(P, "work/disc/data/")
# SHPX type: name, NV2A colour format, bits per texel
FORMATS = {0x60: ("DXT1", 0x0C, 4), 0x61: ("DXT3", 0x0E, 8), 0x7B: ("P8", 0x0B, 8), 0x7D: ("ARGB", 0x06, 32)}


def walk(path, d):
	if d[:2] == b"\xc0\xfb":
		pos = 6
		for _ in range(struct.unpack(">H", d[4:6])[0]):
			offset, size = int.from_bytes(d[pos:pos + 3], "big"), int.from_bytes(d[pos + 3:pos + 6], "big")
			end = d.index(b"\0", pos + 6)
			yield from walk(path + "/" + d[pos + 6:end].decode("latin1"), d[offset:offset + size])
			pos = end + 1
		return
	if d[1:2] == b"\xfb":
		d = unpack(d)
	if d[:4] != b"BIGF":
		yield path, d
		return
	pos = 16
	for _ in range(struct.unpack(">I", d[8:12])[0]):
		offset, size = struct.unpack(">II", d[pos:pos + 8])
		end = d.index(b"\0", pos + 8)
		yield from walk(path + "/" + d[pos + 8:end].decode("latin1"), d[offset:offset + size])
		pos = end + 1


class Tex:
	def __init__(self, path, d, o):
		self.path, self.type = path, d[o]
		self.w, self.h = struct.unpack("<2H", d[o + 4:o + 8])
		self.levels = (struct.unpack("<H", d[o + 14:o + 16])[0] >> 12) + 1
		self.fmt, self.nv, self.bits = FORMATS[self.type]
		step = int.from_bytes(d[o + 1:o + 4], "little")
		self.size0 = self.w * self.h * self.bits // 8
		self.data = d[o + 16:o + 16 + self.size0]
		self.pal = d[o + step + 16:o + step + 16 + 1024].ljust(1024, b"\0") if self.type == 0x7B else b""

	def key(self):
		"""gpu_tex_hash() of nv2a_gpu_gl.inc"""
		p = struct.unpack(f"<{self.size0 // 4}I", self.data[:self.size0 // 4 * 4])
		h = 2166136261
		for i in range(0, len(p), len(p) // 128 if len(p) > 128 else 1):
			h = ((h ^ p[i]) * 16777619) & 0xFFFFFFFF
		h = ((h ^ p[-1]) * 16777619) & 0xFFFFFFFF
		if self.pal:
			pal = struct.unpack("<256I", self.pal)
			for i in range(0, 256, 7):
				h = ((h ^ pal[i]) * 16777619) & 0xFFFFFFFF
		return h

	def gpu_bytes(self):
		"""What the port gives the GPU: DXT as it is with its levels down to 4x4, the rest as RGBA8 without levels"""
		if self.fmt not in ("DXT1", "DXT3"):
			return self.w * self.h * 4
		total, w, h = 0, self.w, self.h
		for level in range(self.levels):
			if level and (w < 4 or h < 4):
				break
			total += max(w, 4) * max(h, 4) * self.bits // 8
			w, h = w // 2, h // 2
		return total

	def rgba(self):
		w, h, d = self.w, self.h, self.data
		out = bytearray(w * h * 4)
		if self.bits != 4 and self.fmt != "DXT3":
			for y in range(h):
				for x in range(w):
					# Sizes that are not a power of two (clothes) are plain rows
					i = y * w + x if w & (w - 1) or h & (h - 1) else swizzle(x, y, w, h)
					c = self.pal[d[i] * 4:d[i] * 4 + 4] if self.pal else d[i * 4:i * 4 + 4]
					out[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes((c[2], c[1], c[0], c[3]))
			return bytes(out)
		block = 8 if self.fmt == "DXT1" else 16
		for n in range(w * h // 16):
			b = d[n * block:n * block + block]
			c0, c1, bits = struct.unpack("<HHI", b[-8:])
			c = [(((v >> 11) * 255 + 15) // 31, ((v >> 5 & 63) * 255 + 31) // 63, ((v & 31) * 255 + 15) // 31, 255) for v in (c0, c1)]
			if block == 16 or c0 > c1:
				c += [tuple((2 * p + q) // 3 for p, q in zip(*c)), tuple((p + 2 * q) // 3 for p, q in zip(*c))]
			else:
				c += [tuple((p + q) // 2 for p, q in zip(*c)), (0, 0, 0, 0)]
			for t in range(16):
				r = list(c[bits >> 2 * t & 3])
				if block == 16:
					r[3] = (b[t // 2] >> 4 * (t & 1) & 15) * 17
				o = ((n // (w // 4) * 4 + t // 4) * w + n % (w // 4) * 4 + t % 4) * 4
				out[o:o + 4] = bytes(r)
		return bytes(out)


def swizzle(x, y, w, h):
	out, bit, shift = 0, 1, 0
	while bit < w or bit < h:
		for v, side in ((x, w), (y, h)):
			if bit < side:
				out |= (v & bit and 1) << shift
				shift += 1
		bit <<= 1
	return out


def kind(path):
	name = path.split("/")[-2]
	if path.startswith("stadium/"):
		return "estadios"
	if path.startswith("models"):
		tag = path.split("/")[-1].strip()
		return {"star": "caras" if tag == "face" else "pelo", "tops": "camisetas", "bott": "pantalones", "ball": "balones"}.get(name[:4], "otros modelos")
	if path.startswith("frontend/ingame"):
		return "marcador"
	return "retratos" if name == "portl.xsh" else "menús"


def textures():
	for f in sorted(glob.glob(DATA + "**/*.*", recursive=True)):
		if "/audio/" in f or f.endswith(".mad"):
			continue
		for path, d in walk(f[len(DATA):], open(f, "rb").read()):
			if d[:4] != b"SHPX":
				continue
			for i in range(struct.unpack("<I", d[8:12])[0]):
				name = d[16 + 8 * i:20 + 8 * i].decode("latin1").strip("\0 ")
				yield Tex(path + "/" + name, d, struct.unpack("<I", d[20 + 8 * i:24 + 8 * i])[0])


def table(rows):
	"""rows: (kind, tex)"""
	seen = collections.defaultdict(lambda: [0, 0, 0, collections.Counter()])
	for k, t in rows:
		e = seen[k, t.fmt]
		e[0] += 1
		e[1] += t.gpu_bytes()
		e[2] += t.levels > 1
		e[3][f"{t.w}x{t.h}"] += 1
	for (k, fmt), (n, size, mips, sizes) in sorted(seen.items()):
		print(f"{k:14} {fmt:5} {n:5}  {size / 1048576:7.2f} MB GPU  mips {mips:4}  " + " ".join(f"{s}:{c}" for s, c in sizes.most_common(6)))
	print(f"total {sum(e[0] for e in seen.values())}, {sum(e[1] for e in seen.values()) / 1048576:.2f} MB")


def main():
	if sys.argv[1:] == ["list"]:
		table((kind(t.path), t) for t in textures())
	elif sys.argv[1:2] == ["used"] and len(sys.argv) == 3:
		keys = {}
		for t in textures():
			keys.setdefault((t.key(), t.w, t.h, t.nv), t)
		rows, other = {}, []
		for name in sorted(os.listdir(sys.argv[2])):
			va, size, fmt, key = name.split(".")[0].split("_")
			w, h = map(int, size.split("x"))
			t = keys.get((int(key, 16), w, h, int(fmt[1:], 16)))
			if t:
				rows[name] = (kind(t.path), t)
			else:
				other.append(name)
		table(rows.values())
		print(f"{len(set(id(t) for _, t in rows.values()))} different; not on the disc: {len(other)}")
		for name, (k, t) in rows.items():
			print(name, k, t.path)
		for name in other:
			print(name, "?")
	elif sys.argv[1:2] == ["png"] and len(sys.argv) == 4:
		os.makedirs(sys.argv[3], exist_ok=True)
		for t in textures():
			if sys.argv[2] in t.path:
				out = os.path.join(sys.argv[3], t.path.replace("/", "_") + ".png")
				subprocess.run(["magick", "-size", f"{t.w}x{t.h}", "-depth", "8", "rgba:-", out], input=t.rgba(), check=True)
	else:
		sys.exit(__doc__)


if __name__ == "__main__":
	main()
