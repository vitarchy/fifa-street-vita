#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "pillow", "lz4"]
# ///
"""padlines.py -- The control diagrams' lines and labels, moved from the Xbox pad to the Vita

Usage: padlines.py show               what every line starts from and ends at, and where it goes on the Vita
       padlines.py build              work/hd/pads/pads.json and pads.h: the bytes to change in the archives as the game reads them
       padlines.py disc <dir> [n]     a folder of links to work/disc with the changed archives in it, for the desktop build
                                      (n = 6 or 7: every loading screen is that one; -6, -7: that one as the game has it)
       padlines.py pack <file>        an HD pack with nothing but the Vita's picture for these screens (FIFS_HD_PACK=<file>;
                                      needs padart.py as work/hd/pads/padart.diff leaves it, and its dependencies: uv run)

Reads work/disc only and writes nothing there. Two of the nine loading screens (f_LOADING_i_0006 "attack", 0007 "defence") are a
picture of the pad with a line from every control to what it does. A screen is one archive inside aptanims/fe.viv and ig.viv
(a BIGF, packed whole with RefPack), and the diagram is three things in it:
  .xsh  the picture with the pad in it      padart.py draws the Vita there, through the HD pack
  .o    the lines: one indexed triangle strip of 16-bit x, y, z (EAGL model, ELF)       new strip, same size
  .apt  the labels: two text fields each (shadow and white), placed on frame 0         new place and alignment
The game reads each screen with one read and unpacks it, so the changes are written as RefPack commands of the same
length as the ones they replace: nothing after them moves, and a patch is (archive, offset, bytes).
"""
import json
import math
import os
import struct
import subprocess
import sys
import tempfile

P = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
DATA = os.path.join(P, "work/disc/data")
OUT = os.path.join(P, "work/hd/pads")

# The diagrams: screen and the archives that hold it (the same bytes in both)
SCREENS = {"f_LOADING_i_0006": ("aptanims/fe.viv", "aptanims/ig.viv"), "f_LOADING_i_0007": ("aptanims/fe.viv", "aptanims/ig.viv")}
SQUEEZE = (960 / 640) / (544 / 480)  # the stage is 640x480 and fills the screen: how much wider than tall a unit of it is seen (as padart.py)

# Where the Xbox pad's controls are in the loading screens' picture (stage units, measured on it)
XBOX = {"lt": (295, 135), "rt": (362, 135), "lstick": (255, 168), "dpad": (274, 207), "back": (230, 202), "start": (239, 212), "rstick": (338, 205),
	"y": (389, 165), "x": (367, 178), "b": (405, 182), "a": (383, 196), "black": (402, 213), "white": (380, 226)}
# What input.c gives each of them; White and Black are the two halves of the rear touch pad: nothing to point at from the front
VITA = {"lt": "l", "rt": "r", "lstick": "lstick", "dpad": "dpad", "back": "select", "start": "start", "rstick": "rstick",
	"y": "triangle", "x": "square", "b": "circle", "a": "cross", "black": None, "white": None}

# The Vita in the picture padart.loading() draws: centre and width on the stage (padart.py takes them from here once
# work/hd/pads/padart.diff is in), and its controls in the
# units of padart.vita(): EA's picture cut to BOX and SCALE times bigger (1123 x 510, centre 561, 255)
CONSOLE = (299, 226, 254)
ART = {"lstick": (136, 309), "rstick": (984, 309), "triangle": (1015, 125), "circle": (1066, 174), "cross": (1015, 221), "square": (963, 174),
	"select": (966, 410), "start": (1027, 410), "l": (132, 30), "r": (990, 30), "dpad": (106, 172)}
RADIUS = {"lstick": 45, "rstick": 45, "triangle": 31, "circle": 31, "cross": 31, "square": 31, "dpad": 80}  # (dpad: the ring round it)
HALF = 1.0     # half the width of a line, as the game's
CORNER = 11.0  # radius of a line's corner, as the game's
LEFT, RIGHT = 164.0, 440.0  # where the lines start, each side of the console


# ---------------------------------------------------------------------------------------------- archives

def big(d):
	"""BIGF directory: {name: (offset, size)}"""
	out, pos = {}, 16
	for _ in range(struct.unpack(">I", d[8:12])[0]):
		offset, size = struct.unpack(">II", d[pos:pos + 8])
		end = d.index(b"\0", pos + 8)
		out[d[pos + 8:end].decode("latin1")] = (offset, size)
		pos = end + 1
	return out


def commands(d):
	"""A RefPack stream's commands: (position, bytes with its literals, where it writes, literals, bytes copied, from how far back)"""
	assert d[1] == 0xfb and not d[0] & 0x81
	size, pos, at, out = int.from_bytes(d[2:5], "big"), 5, 0, []
	while True:
		c = d[pos]
		if c < 0x80:
			n, lit, count, back = 2, c & 3, ((c & 0x1c) >> 2) + 3, ((c & 0x60) << 3) + d[pos + 1] + 1
		elif c < 0xc0:
			n, lit, count, back = 3, d[pos + 1] >> 6, (c & 0x3f) + 4, ((d[pos + 1] & 0x3f) << 8) + d[pos + 2] + 1
		elif c < 0xe0:
			n, lit, count, back = 4, c & 3, ((c & 0x0c) << 6) + d[pos + 3] + 5, ((c & 0x10) << 12) + (d[pos + 1] << 8) + d[pos + 2] + 1
		elif c < 0xfc:
			n, lit, count, back = 1, ((c & 0x1f) << 2) + 4, 0, 0
		else:
			n, lit, count, back = 1, c & 3, 0, 0
		out.append((pos, n + lit, at, lit, count, back))
		pos += n + lit
		at += lit + count
		if c >= 0xfc:
			assert at == size
			return out


def unpack(d):
	out = bytearray()
	for pos, n, at, lit, count, back in commands(d):
		out += d[pos + n - lit:pos + n]
		if back >= count:
			out += out[len(out) - back:len(out) - back + count]
		else:
			for _ in range(count):
				out.append(out[-back])
	return bytes(out)


def same(a, i, j, limit):
	"""How many bytes of a[i:] and a[j:] are the same, up to limit"""
	if a[i:i + limit] == a[j:j + limit]:
		return limit
	lo, hi = 0, limit
	while hi - lo > 1:
		mid = (lo + hi) // 2
		if a[i:i + mid] == a[j:j + mid]:
			lo = mid
		else:
			hi = mid
	return lo


def recode(new, a, b, length):
	"""new[a:b] as RefPack commands that take exactly <length> bytes, given new[:a] before them. None when there is no way.
	Every cost each prefix can be written in is kept (a bit each), so the right total is found if one exists"""
	n, mask = b - a, (1 << length + 1) - 1
	# The longest copy at each place, for each of the three forms (2, 3 and 4 bytes: 1 K, 16 K and 128 K back)
	seen, found = {}, []
	for i in range(max(0, a - 131072), a):
		seen.setdefault(new[i:i + 3], []).append(i)
	for q in range(a, b):
		best = [(0, 0)] * 3
		limit = min(1028, b - q)
		chain = seen.get(new[q:q + 3], ())
		for k in range(len(chain) - 1, max(-1, len(chain) - 65), -1):
			back = q - chain[k]
			if back > 131072 or limit < 3:
				break
			m = same(new, chain[k], q, limit)
			for f, (reach, top) in enumerate(((1024, 10), (16384, 67), (131072, 1028))):
				if back <= reach and min(m, top) > best[f][0]:
					best[f] = (min(m, top), back)
			if best[0][0] >= min(10, limit) and best[1][0] >= min(67, limit) and best[2][0] >= limit:
				break
		found.append([(f + 2, count, back) for f, (count, back) in enumerate(best) if count >= f + 3])
		seen.setdefault(new[q:q + 3], []).append(q)
	counts = lambda form, count: {count, *range(form + 1, min(count, 8) + 1)}
	reach, ends = [0] * (n + 1), [[] for _ in range(n + 1)]
	reach[0] = 1
	for p in range(n):
		r = reach[p]
		if not r:
			continue
		for k in range(4, min(112, n - p) + 1, 4):
			reach[p + k] |= r << k + 1 & mask
		for lit in range(min(4, n - p)):
			for form, count, back in found[p + lit]:
				for c in counts(form, count):
					reach[p + lit + c] |= r << lit + form & mask
	for q in range(n):
		for form, count, back in found[q]:
			ends[q + count].append((q, form, count, back))
	if not reach[n] >> length & 1:
		return None
	# Back from the end: copies first, so the padding is literals at the start
	out, p, cost = [], n, length
	while p:
		step = None
		options = list(ends[p])
		for c in range(3, 9):
			if p - c >= 0:
				options += [(p - c, form, c, back) for form, count, back in found[p - c] if form + 1 <= c < count]
		for q, form, c, back in options:
			for lit in range(min(4, q + 1)):
				if cost - lit - form >= 0 and reach[q - lit] >> cost - lit - form & 1:
					step = (q - lit, lit + form, lit, c, back, form)
					break
			if step:
				break
		if not step:
			for k in range(min(112, p) // 4 * 4, 0, -4):
				if cost - k - 1 >= 0 and reach[p - k] >> cost - k - 1 & 1:
					step = (p - k, k + 1, k, 0, 0, 1)
					break
		q, used, lit, c, back, form = step
		text = new[a + q:a + q + lit]
		if not c:
			out.append(bytes((0xe0 | lit // 4 - 1,)) + text)
		elif form == 2:
			out.append(bytes(((back - 1 >> 8) << 5 | (c - 3) << 2 | lit, back - 1 & 255)) + text)
		elif form == 3:
			out.append(bytes((0x80 | c - 4, lit << 6 | back - 1 >> 8, back - 1 & 255)) + text)
		else:
			out.append(bytes((0xc0 | (back - 1 >> 16) << 4 | (c - 5 >> 8) << 2 | lit, back - 1 >> 8 & 255, back - 1 & 255, c - 5 & 255)) + text)
		p, cost = q, cost - used
	assert cost == 0
	return b"".join(reversed(out))


def repack(old, new, log=None):
	"""The stream <old> changed so that it unpacks as <new>: the same length, and every command that can stay is left alone.
	Literals are written over; a copy that no longer gives the right bytes is written again with its neighbours"""
	cmds = commands(old)
	out, bad = bytearray(old), []
	for i, (pos, n, at, lit, count, back) in enumerate(cmds):
		out[pos + n - lit:pos + n] = new[at:at + lit]
		to = at + lit
		if any(new[to + j] != new[to + j - back] for j in range(count)):
			bad.append(i)
	spans = []
	for i in bad:
		if spans and i - spans[-1][1] <= 8:
			spans[-1][1] = i
		else:
			spans.append([i, i])
	k = 0
	while k < len(spans):
		first, last = spans[k]
		while True:
			a, b = cmds[first][2], cmds[last + 1][2]
			start, end = cmds[first][0], cmds[last + 1][0]
			piece = recode(new, a, b, end - start)
			if piece:
				break
			# No way in that room: more commands each side, and the spans they reach (written or not) with them
			assert first or last < len(cmds) - 2, "the new data does not fit"
			more = max(2, (last - first) // 8)
			first, last = max(0, first - more), min(len(cmds) - 2, last + more)
			while k and spans[k - 1][1] >= first - 1:
				first = min(first, spans.pop(k - 1)[0])
				k -= 1
			while k + 1 < len(spans) and spans[k + 1][0] <= last + 1:
				last = max(last, spans.pop(k + 1)[1])
		spans[k] = [first, last]
		out[start:end] = piece
		k += 1
	if log:
		log(f"    {len(bad)} of {len(cmds)} commands no longer hold: {len(spans)} stretches written again, "
			f"{sum(cmds[b + 1][0] - cmds[a][0] for a, b in spans)} bytes of {len(old)}")
	assert len(out) == len(old) and unpack(bytes(out)) == new
	return bytes(out)


# ---------------------------------------------------------------------------------------------- the screen's files

class Apt:
	"""The .apt of a screen (EA's Flash): characters and what frame 0 places"""

	def __init__(self, d, const):
		self.d = d
		self.movie = struct.unpack("<I", const[20:24])[0]
		assert self.u32(self.movie) == 9 and self.u32(self.movie + 4) == 0x09876543
		self.chars = self.u32(self.movie + 24)
		frames = self.u32(self.movie + 12)
		self.items = [self.u32(self.u32(frames + 4) + 4 * k) for k in range(self.u32(frames))]

	def u32(self, o):
		return struct.unpack("<I", self.d[o:o + 4])[0]

	def f32(self, o, n=1):
		v = struct.unpack(f"<{n}f", self.d[o:o + 4 * n])
		return v[0] if n == 1 else v

	def text(self, o):
		return self.d[o:self.d.index(b"\0", o)].decode("latin1") if o else ""

	def char(self, i):
		return self.u32(self.chars + 4 * i)

	def placed(self, items=None):
		"""(item, character's number, its record, x, y) of every PlaceObject"""
		for it in items or self.items:
			if self.u32(it) == 3:
				yield it, self.u32(it + 12), self.char(self.u32(it + 12)), self.f32(it + 32), self.f32(it + 36)

	def shapes(self):
		"""Shapes drawn from the .o: (character's record, geometry, x, y on the stage), through one level of sprites"""
		for it, n, c, x, y in self.placed():
			if self.u32(c) == 5 and self.u32(c + 8) == 1:
				frame = self.u32(c + 12)
				inner = [self.u32(self.u32(frame + 4) + 4 * k) for k in range(self.u32(frame))]
				for it2, n2, c2, x2, y2 in self.placed(inner):
					if self.u32(c2) == 1:
						yield c2, self.u32(c2 + 24), x + x2, y + y2
			elif self.u32(c) == 1:
				yield c, self.u32(c + 24), x, y

	def labels(self):
		"""Text fields with a string of the controller's: {string: [white, shadow]}, each (item, record, x, y, bounds, alignment)"""
		out = {}
		for it, n, c, x, y in self.placed():
			if self.u32(c) == 2:
				name = self.text(self.u32(c + 52))
				if name.startswith("~kCONTROLLER_") or name == "~kNOT_APPLICABLE":
					white = self.u32(c + 32) == 0xffffffff
					key = name[2:].replace("CONTROLLER_", "")
					# (the same string twice on a screen: N/A for two controls)
					while key in out and len(out[key]) == 2 and not (white and out[key][0] is None):
						key += "'"
					out.setdefault(key, [None, None])[0 if white else 1] = (it, c, x, y, self.f32(c + 8, 4), self.u32(c + 28))
		return {k: v for k, v in out.items() if v[0] and v[1] and self.f32(v[0][1] + 36) == 16}


def edge(label, align=None):
	"""Where a text field's text starts (0), ends (1) or has its middle (2): Flash leaves 2 units each side"""
	it, c, x, y, (x0, y0, x1, y1), a = label
	a = a if align is None else align
	return x + (x0 + 2, x1 - 2, (x0 + x1) / 2)[a]


class Shape:
	"""One model of the screen's .o (EAGL, an ELF with everything in .data): an indexed triangle strip of 16-bit vertices"""

	def __init__(self, d, number):
		assert d[:4] == b"\x7fELF"
		shoff, shnum = struct.unpack("<I", d[0x20:0x24])[0], struct.unpack("<H", d[0x30:0x32])[0]
		sec = [struct.unpack("<10I", d[shoff + 40 * i:shoff + 40 * i + 40]) for i in range(shnum)]
		names = sec[struct.unpack("<H", d[0x32:0x34])[0]][4]
		name = lambda s: d[names + s[0]:d.index(b"\0", names + s[0])].decode()
		by = {name(s): s for s in sec}
		self.base = by[".data"][4]   # (.data starts here in the file: every pointer is an offset into it)
		self.d = d
		sym, strings = by[".symtab"], by[".strtab"][4]
		self.sym = {}
		for i in range(sym[5] // 16):
			n, value, size, info, other, where = struct.unpack("<IIIBBH", d[sym[4] + 16 * i:sym[4] + 16 * i + 16])
			if where:
				self.sym[d[strings + n:d.index(b"\0", strings + n)].decode()] = value
		vb = [v for k, v in self.sym.items() if k.startswith("__VB:::") and k.endswith(f"_{number}")]
		assert len(vb) == 1
		layout, size, stride, one, self.vertices = self.u32(vb[0], 5)
		assert stride == 6
		self.count = size // 6
		# The render method's list has (count, pointer) for the indices and, four pairs on, for the vertices
		at = d.find(struct.pack("<2I", self.count, self.vertices), self.base) - self.base
		self.icount, self.indices = self.u32(at - 0x20, 2)
		assert self.u32(self.u32(at - 0x24)) == self.icount
		self.model = self.sym[f"__Model:::{number}"]
		self.scale, self.move = self.f32(self.model + 0x4c, 2), self.f32(self.model + 0x5c, 2)
		self.box = self.sym[f"__BBOX:::{number}"]
		# The box again, before and after the model's record, each time with the sphere round it
		self.boxes = [(self.box, 3), (self.model - 0x30, 4), (self.model + 0x6c, 4)]
		for at, step in self.boxes:
			assert self.f32(at, 2) == self.f32(self.box, 2) and self.f32(at + 4 * step, 2) == self.f32(self.box + 12, 2)

	def u32(self, o, n=1):
		v = struct.unpack(f"<{n}I", self.d[self.base + o:self.base + o + 4 * n])
		return v[0] if n == 1 else v

	def f32(self, o, n=1):
		v = struct.unpack(f"<{n}f", self.d[self.base + o:self.base + o + 4 * n])
		return v[0] if n == 1 else v

	def points(self):
		v = struct.unpack(f"<{3 * self.count}h", self.d[self.base + self.vertices:self.base + self.vertices + 6 * self.count])
		return [(v[3 * i] / 32768 * self.scale[0] + self.move[0], v[3 * i + 1] / 32768 * self.scale[1] + self.move[1]) for i in range(self.count)]

	def strip(self):
		return struct.unpack(f"<{self.icount}H", self.d[self.base + self.indices:self.base + self.indices + 2 * self.icount])

	def triangles(self):
		s = self.strip()
		return [s[i:i + 3] for i in range(len(s) - 2) if len(set(s[i:i + 3])) == 3]

	def pack(self, x, y):
		"""A point as the strip holds it"""
		q = [round((v - m) / s * 32768) for v, m, s in zip((x, y), self.move, self.scale)]
		assert all(-32768 <= v < 32768 for v in q)
		return q[0], q[1]


class Screen:
	"""One screen's archive as the game reads it from <archive>, and its parts unpacked"""

	def __init__(self, name, archive):
		self.name, self.archive = name, archive
		d = open(os.path.join(DATA, archive), "rb").read()
		self.at, self.size = big(d)[name + ".big"]
		self.stream = d[self.at:self.at + self.size]
		self.data = unpack(self.stream)
		self.parts = {k.split(".")[-1]: v for k, v in big(self.data).items()}

	def part(self, kind, data=None):
		at, size = self.parts[kind]
		return (data or self.data)[at:at + size]

	def apt(self, data=None):
		return Apt(self.part("apt", data), self.part("const", data))

	def picture(self):
		"""The screen's background (SHPX, 1024 wide, 8 bits and a palette): where it is in the .xsh, and what the HD pack knows
		it by: FNV-1a over its words and its palette's, and format << 24 | width << 12 | height"""
		d = self.part("xsh")
		assert d[:4] == b"SHPX"
		for i in range(struct.unpack("<I", d[8:12])[0]):
			o = struct.unpack("<I", d[20 + 8 * i:24 + 8 * i])[0]
			w, h = struct.unpack("<2H", d[o + 4:o + 8])
			if d[o] == 0x7b and w == 1024:
				pal = o + int.from_bytes(d[o + 1:o + 4], "little") + 16
				key = 2166136261
				for v in struct.unpack(f"<{w * h // 4}I", d[o + 16:o + 16 + w * h]) + struct.unpack("<256I", d[pal:pal + 1024]):
					key = (key ^ v) * 16777619 & 0xffffffff
				return o, key, 0x0b << 24 | w << 12 | h


# ---------------------------------------------------------------------------------------------- what the game's lines point at

class Ink:
	"""The area a shape's triangles cover"""

	def __init__(self, pts, tris):
		self.cells = {}
		self.tris = [tuple(pts[i] for i in t) for t in tris]
		for n, t in enumerate(self.tris):
			xs, ys = [p[0] for p in t], [p[1] for p in t]
			for cx in range(math.floor(min(xs) / 2), math.floor(max(xs) / 2) + 1):
				for cy in range(math.floor(min(ys) / 2), math.floor(max(ys) / 2) + 1):
					self.cells.setdefault((cx, cy), []).append(n)

	def has(self, x, y):
		for n in self.cells.get((math.floor(x / 2), math.floor(y / 2)), ()):
			(ax, ay), (bx, by), (cx, cy) = self.tris[n]
			u = (bx - ax) * (y - ay) - (by - ay) * (x - ax)
			v = (cx - bx) * (y - by) - (cy - by) * (x - bx)
			w = (ax - cx) * (y - cy) - (ay - cy) * (x - cx)
			if (u >= -1e-6 and v >= -1e-6 and w >= -1e-6) or (u <= 1e-6 and v <= 1e-6 and w <= 1e-6):
				return True
		return False

	def ray(self, x, y, heading, limit, step=0.25):
		"""How far the ink goes from a point that way, up to limit"""
		dx, dy = step * math.cos(heading), step * math.sin(heading)
		for k in range(1, int(limit / step) + 1):
			if not self.has(x + k * dx, y + k * dy):
				return (k - 1) * step
		return limit


def strokes(shape):
	"""The game's lines, from its strip. A line's end is a half circle of four triangles round one vertex with nothing
	beyond it. Each line is walked from an end, down its middle, to the other end, or to the closed line it runs into:
	[(end, other end or None, None or the closed line's middle and half its width and height)]"""
	pts, tris = shape.points(), shape.triangles()
	ink, fans = Ink(pts, tris), {}
	for t in tris:
		for i in t:
			fans.setdefault(i, []).append(t)
	ends = []
	for c, fan in fans.items():
		rim = {}
		for t in fan:
			for i in t:
				if i != c:
					rim[i] = rim.get(i, 0) + 1
		tips = [i for i, n in rim.items() if n == 1]
		if len(fan) != 4 or len(rim) != 5 or len(tips) != 2 or any(abs(math.dist(pts[i], pts[c]) - HALF) > 0.1 for i in rim):
			continue
		tip = max(rim, key=lambda i: min(math.dist(pts[i], pts[t]) for t in tips))
		out = math.atan2(pts[tip][1] - pts[c][1], pts[tip][0] - pts[c][0])
		if math.dist([(a + b) / 2 for a, b in zip(pts[tips[0]], pts[tips[1]])], pts[c]) < 0.1 and not ink.has(pts[c][0] + 1.6 * math.cos(out), pts[c][1] + 1.6 * math.sin(out)):
			ends.append((pts[c], out + math.pi))
	out, done = [], set()
	for n, (start, heading) in enumerate(ends):
		if n in done:
			continue
		(x, y), path, ring = start, [], None
		while not ring:
			# The way the ink goes on furthest; at the end, nowhere
			far, turn = max((ink.ray(x, y, heading + t, 4), -abs(t)) for t in (0, 0.07, -0.07, 0.15, -0.15, 0.3, -0.3))
			if far < 1.25:
				break
			heading += next(t for t in (0, 0.07, -0.07, 0.15, -0.15, 0.3, -0.3) if abs(t) == -turn and ink.ray(x, y, heading + t, 4) == far)
			x, y = x + 0.5 * math.cos(heading), y + 0.5 * math.sin(heading)
			# (and back to the middle, but where another line crosses: there is ink on every side)
			left, right = ink.ray(x, y, heading - math.pi / 2, 1.5, 0.125), ink.ray(x, y, heading + math.pi / 2, 1.5, 0.125)
			if max(left, right) < 1.5:
				off = max(-0.2, min(0.2, (right - left) / 2))
				x, y = x + off * math.cos(heading + math.pi / 2), y + off * math.sin(heading + math.pi / 2)
			# Round a closed line and back where it was: the ring round the d-pad
			back = [k for k in range(0, len(path) - 60, 2) if math.dist(path[k], (x, y)) < 0.5]
			if back:
				xs, ys = [q[0] for q in path[back[0]:]], [q[1] for q in path[back[0]:]]
				ring = ((min(xs) + max(xs)) / 2, (min(ys) + max(ys)) / 2, (max(xs) - min(xs)) / 2, (max(ys) - min(ys)) / 2)
			path.append((x, y))
		m = min(range(len(ends)), key=lambda k: math.dist(ends[k][0], (x, y)))
		assert ring or m != n and math.dist(ends[m][0], (x, y)) < 2.5, (start, x, y)
		if not ring:
			done.add(m)
		out.append((start, None if ring else ends[m][0], ring))
	return out


def nearest(table, x, y):
	name = min(table, key=lambda k: math.dist(table[k], (x, y)))
	return name, math.dist(table[name], (x, y))


def diagram(screen):
	"""Every label of a screen with its line: {string: (label, shadow, start of the line, its end, Xbox control, distance to it)}"""
	apt = screen.apt()
	labels = apt.labels()
	# (the lines are the shape with nothing but positions: vertex layout 7)
	(record, number, ox, oy), = [s for s in apt.shapes() if f"__VB:::__GPvb_7_0_{s[1]}".encode() in screen.part("o")]
	shape = Shape(screen.part("o"), number)
	lines = []
	for a, b, ring in strokes(shape):
		a, b = (a[0] + ox, a[1] + oy), b and (b[0] + ox, b[1] + oy)
		lines += [(a, b or (ring[0] + ox, ring[1] + oy))] + ([(b, a)] if b else [])
	out = {}
	for key, (white, shadow) in labels.items():
		# The line leaves from the side the text is aligned to; above or below it when it is centred
		spot, wide = (edge(white), white[3] + 11.5), 4 if white[5] == 2 else 1
		start, end = min(lines, key=lambda l: math.hypot((l[0][0] - spot[0]) / wide, l[0][1] - spot[1]))
		assert math.hypot((start[0] - spot[0]) / wide, start[1] - spot[1]) < 30, key
		lines = [l for l in lines if start not in l]
		out[key] = (white, shadow, start, end) + nearest(XBOX, *end)
	assert not lines, lines
	return out, shape, record, (ox, oy)


# ---------------------------------------------------------------------------------------------- the same diagram for the Vita

# How each control is reached: the side its label is on, the height its line leaves at (in the units of ART; None: the
# control's own) and how it gets there: straight to its rim ("rim"), straight into it ("in", the sticks), along and round a
# corner onto it from above or below ("down", "up": Square is behind Circle and Select behind Start), or to the ring ("ring")
ROUTES = {"l": ("left", -72, "down"), "dpad": ("left", None, "ring"), "lstick": ("left", None, "in"),
	"r": ("right", -72, "down"), "square": ("right", 56, "down"), "triangle": ("right", 121, "rim"), "circle": ("right", 182, "rim"),
	"cross": ("right", 242, "rim"), "rstick": ("right", None, "in"), "start": ("right", None, "rim"), "select": ("right", 476, "up")}
TOP = {"l": 12, "r": 12}                          # (how far down the shoulder buttons a line ends)
FLAT = {"select": (25, 12.5), "start": (25, 12.5)}  # (half the size of the two that are not round)


def place(x, y):
	"""A point of padart.vita()'s picture on the stage"""
	cx, cy, wide = CONSOLE
	return cx + (x - 561) * wide / 1123, cy + (y - 255) * wide / 1123 * SQUEEZE


def route(control):
	"""The line to one of the Vita's controls: (its points from the label's end, ring or None)"""
	side, row, how = ROUTES[control]
	sign = -1 if side == "left" else 1         # (which way the label is from the control)
	x, y = place(*ART[control])
	rx, ry = (v - o for v, o in zip(place(*(a + r for a, r in zip(ART[control], FLAT.get(control, (RADIUS.get(control, 0),) * 2)))), (x, y)))
	start = (LEFT if side == "left" else RIGHT, place(0, row)[1] if row is not None else y)
	if how == "rim":
		# (a line's round end is HALF long: half a unit of air between it and the button)
		return [start, (x + sign * (rx * math.sqrt(1 - ((start[1] - y) / ry) ** 2) + HALF + 0.5), start[1])], None
	if how == "in":
		return [start, (x + sign * 0.55 * rx, y)], None
	if how == "ring":
		return [start, (x + sign * rx, y)], (x, y, rx, ry)
	down = 1 if how == "down" else -1
	end = place(0, TOP[control])[1] if control in TOP else y - down * (ry + HALF + 0.5)
	corner = [(x + sign * CORNER * (1 - math.sin(t)), start[1] + down * CORNER * (1 - math.cos(t))) for t in (math.pi / 2 * k / 12 for k in range(13))]
	return [start] + corner + [(x, end)], None


def strip(shape, origin, lines, rings):
	"""The game's kind of strip for these lines: a quad for each stretch, a triangle where two meet, a half circle of four
	at each end. As the bytes of the shape's indices and vertices (what is left over: the last index again, and the
	game's own vertices, which nothing uses), and the box round it"""
	tris = []

	def stretch(a, b):
		d = math.dist(a, b)
		nx, ny = -(b[1] - a[1]) / d * HALF, (b[0] - a[0]) / d * HALF
		return (a[0] + nx, a[1] + ny), (a[0] - nx, a[1] - ny), (b[0] + nx, b[1] + ny), (b[0] - nx, b[1] - ny)

	def end(c, a, b):
		# (from corner a round to corner b, on the side away from the line)
		h = math.atan2(a[1] - c[1], a[0] - c[0])
		turn = math.remainder(math.atan2(b[1] - c[1], b[0] - c[0]) - h, math.tau)
		rim = [a] + [(c[0] + HALF * math.cos(h + turn * k / 4), c[1] + HALF * math.sin(h + turn * k / 4)) for k in (1, 2, 3)] + [b]
		tris.extend((c, p, q) for p, q in zip(rim, rim[1:]))

	for pts in lines:
		quads = [stretch(a, b) for a, b in zip(pts, pts[1:])]
		for q in quads:
			tris.append(q)
		for p, q, r in zip(quads, quads[1:], pts[1:]):
			# (the gap on the outside of the bend)
			side = 0 if math.dist(p[2], q[0]) > math.dist(p[3], q[1]) else 1
			tris.append((r, p[2 + side], q[side]))
		a, b = quads[0], quads[-1]
		end(pts[0], (a[0][0] + 1e-9 * (a[0][1] - a[1][1]), a[0][1] - 1e-9 * (a[0][0] - a[1][0])), a[1])
		end(pts[-1], (b[3][0] + 1e-9 * (b[3][1] - b[2][1]), b[3][1] - 1e-9 * (b[3][0] - b[2][0])), b[2])
	for x, y, rx, ry in rings:
		pts = [(x + rx * math.cos(math.tau * k / 64), y + ry * math.sin(math.tau * k / 64)) for k in range(65)]
		quads = [stretch(a, b) for a, b in zip(pts, pts[1:])]
		tris.extend(quads)
		tris.extend((r, p[2], q[0]) for p, q, r in zip(quads, quads[1:] + quads[:1], pts[1:]))
	seen, index = {}, []
	for t in tris:
		ids = [seen.setdefault(shape.pack(px - origin[0], py - origin[1]), len(seen)) for px, py in t]
		if len(set(ids)) == len(ids):
			# (the last index and the first twice: no triangle between this piece and the one before)
			index += ([index[-1], ids[0]] if index else []) + ids
	assert len(index) <= shape.icount and len(seen) <= shape.count, (len(index), len(seen))
	used = (len(index), len(seen))
	index += [index[-1]] * (shape.icount - len(index))
	old = shape.d[shape.base + shape.vertices + 6 * len(seen):shape.base + shape.vertices + 6 * shape.count]
	xs = [struct.unpack("<f", struct.pack("<f", v / 32768 * shape.scale[0] + shape.move[0]))[0] for v, _ in seen]
	ys = [struct.unpack("<f", struct.pack("<f", v / 32768 * shape.scale[1] + shape.move[1]))[0] for _, v in seen]
	return struct.pack(f"<{len(index)}H", *index), b"".join(struct.pack("<3h", x, y, 0) for x, y in seen) + old, (min(xs), min(ys), max(xs), max(ys)), used


def design(screen):
	"""A screen's diagram for the Vita: the bytes to change in its unpacked archive [(offset, bytes)] and what was decided"""
	found, shape, record, origin = diagram(screen)
	apt = screen.apt()
	assert len({v[4] for v in found.values()}) == len(found), "two lines to one control"
	# How far a label is from the start of its line, as the game has them (the middle one of all of them)
	middle = lambda v: sorted(v)[len(v) // 2]
	gap = middle([abs(edge(w) - start[0]) for w, s, start, end, control, off in found.values() if w[5] < 2])
	drop = middle([start[1] - w[3] for w, s, start, end, control, off in found.values() if w[5] < 2])
	changes, lines, rings, notes = [], [], [], {}
	a0, o0 = screen.parts["apt"][0], screen.parts["o"][0] + shape.base
	for key, (white, shadow, start, end, control, off) in found.items():
		to = VITA[control]
		assert to, f"{key}: the Vita has no {control} on its front"
		pts, ring = route(to)
		lines.append(pts)
		rings += [ring] if ring else []
		align = 1 if ROUTES[to][0] == "left" else 0
		x = pts[0][0] + (-gap if align else gap)
		for label in (white, shadow):
			it, c, lx, ly, bounds, was = label
			# (the shadow keeps its place under the white text)
			nx = lx + x + edge(label) - edge(white) - edge(label, align)
			ny = ly + pts[0][1] - drop - white[3]
			changes.append((a0 + it + 32, struct.pack("<2f", nx, ny)))
			if was != align:
				changes.append((a0 + c + 28, struct.pack("<I", align)))
		notes[key] = {"xbox": control, "vita": to, "align": align, "text": [round(x, 2), round(pts[0][1] - drop, 2)],
			"was": {"align": white[5], "text": [round(edge(white), 2), round(white[3], 2)], "line": [[round(v, 1) for v in start], [round(v, 1) for v in end]]},
			"line": [[round(v, 2) for v in pts[0]], [round(v, 2) for v in pts[-1]]]}
	index, vertices, box, used = strip(shape, origin, lines, rings)
	changes += [(o0 + shape.indices, index), (o0 + shape.vertices, vertices)]
	# The box round the lines: in the .o three times (twice with its sphere) and, a unit wider, in the .apt
	cx, cy = (box[0] + box[2]) / 2, (box[1] + box[3]) / 2
	far = max(math.hypot(x / 32768 * shape.scale[0] + shape.move[0] - cx, y / 32768 * shape.scale[1] + shape.move[1] - cy)
		for x, y in struct.iter_unpack("<2h2x", vertices[:6 * used[1]]))
	for at, step in shape.boxes:
		changes += [(o0 + at, struct.pack("<2f", *box[:2])), (o0 + at + 4 * step, struct.pack("<2f", *box[2:]))]
		if step == 4:
			old = shape.f32(shape.box, 6)
			assert all(abs(v - (old[k] + old[k + 3]) / 2) < 1e-3 for k, v in enumerate(shape.f32(at + 32, 2)))
			changes.append((o0 + at + 32, struct.pack("<4f", cx, cy, 0, far)))
	assert all(abs(a - b) < 1.01 for a, b in zip(apt.f32(record + 8, 4), shape.f32(shape.box, 2) + shape.f32(shape.box + 12, 2)))
	changes.append((a0 + record + 8, struct.pack("<4f", box[0] - 1, box[1] - 1, box[2] + 1, box[3] + 1)))
	return changes, {"labels": notes, "indices": [used[0], shape.icount], "vertices": [used[1], shape.count],
		"lines": [[[round(v, 2) for v in q] for q in pts] for pts in lines], "rings": [[round(v, 2) for v in r] for r in rings]}


def changed(screen, changes):
	"""The screen's unpacked archive with the changes made"""
	new = bytearray(screen.data)
	for at, b in changes:
		new[at:at + len(b)] = b
	return bytes(new)


# ---------------------------------------------------------------------------------------------- the changes, as the game reads them

def fnv(d):
	h = 2166136261
	for b in d:
		h = (h ^ b) * 16777619 & 0xffffffff
	return h


def runs(old, new):
	"""Where two streams differ: [(offset, new bytes)], one run where they are less than 8 bytes apart"""
	out, i, n = [], 0, len(old)
	while i < n:
		if old[i] == new[i]:
			i += 1
			continue
		j = last = i
		while j < n and j - last < 8:
			if old[j] != new[j]:
				last = j
			j += 1
		out.append((i, new[i:last + 1]))
		i = last + 1
	return out


def screens(log=None):
	"""Every diagram in every archive that holds it: [(screen, its stream for the Vita, what was decided)]"""
	done, out = {}, []
	for name, archives in SCREENS.items():
		for archive in archives:
			screen = Screen(name, archive)
			if screen.stream not in done:
				changes, notes = design(screen)
				if log:
					log(f"{name}: {notes['indices'][0]} of {notes['indices'][1]} indices, {notes['vertices'][0]} of {notes['vertices'][1]} vertices")
				done[screen.stream] = (repack(screen.stream, changed(screen, changes), log), notes)
			out.append((screen, *done[screen.stream]))
	return out


def show():
	for name, archives in SCREENS.items():
		screen = Screen(name, archives[0])
		found, shape, record, origin = diagram(screen)
		changes, notes = design(screen)
		print(f"{name}: {len(found)} labels; the lines are {shape.icount} indices and {shape.count} vertices at ({origin[0]:.2f}, {origin[1]:.2f}), "
			f"{notes['indices'][0]} and {notes['vertices'][0]} for the Vita")
		for key, (white, shadow, start, end, control, off) in found.items():
			n = notes["labels"][key]
			print(f"  {key:15} {'left  right centre'.split()[white[5]]:6} at ({edge(white):6.1f}, {white[3]:6.1f})  line ({start[0]:6.1f}, {start[1]:6.1f}) -> ({end[0]:6.1f}, {end[1]:6.1f})"
				f"  {control:6} ({off:4.1f} away)  =>  {n['vita']:8} {'left  right'.split()[n['align']]:5} at ({n['text'][0]:6.1f}, {n['text'][1]:6.1f})"
				f"  line ({n['line'][0][0]:6.1f}, {n['line'][0][1]:6.1f}) -> ({n['line'][1][0]:6.1f}, {n['line'][1][1]:6.1f})")


def build():
	os.makedirs(OUT, exist_ok=True)
	blob, table, where, entries, patches, about = bytearray(), [], {}, [], [], {}
	for screen, new, notes in screens(print):
		if new not in where:
			found = runs(screen.stream, new)
			where[new] = (len(table), len(found), found)
			for at, b in found:
				table.append((at, len(b), len(blob)))
				blob += b
		first, count, found = where[new]
		entries.append((screen, first, count, *screen.picture()[1:]))
		patches += [{"file": screen.archive, "offset": screen.at + at, "bytes": b.hex()} for at, b in found]
		about[screen.name] = notes
		print(f"  {screen.archive} at {screen.at:#x}: {count} runs, {sum(len(b) for at, b in found)} bytes of {screen.size}")
	doc = {"about": "The control diagrams' lines and labels for the Vita: bytes to put over the game's archives as they are read "
		"(tools/padlines.py build). entries: each screen in each archive, one read of <size> bytes at <offset>, FNV-1a of "
		"the game's own bytes there, and the picture of the HD pack that has the Vita in it (without it the lines must stay "
		"as they are); patches: file, offset in it, new bytes (hex). screens: what was decided, in stage units (640x480)",
		"console": {"centre": CONSOLE[:2], "width": CONSOLE[2]},
		"entries": [{"file": s.archive, "screen": s.name, "offset": s.at, "size": s.size, "fnv1a": f"{fnv(s.stream):08x}",
			"picture": {"key": f"{key:08x}", "dims": f"{dims:08x}"}} for s, first, count, key, dims in entries],
		"screens": about, "patches": patches}
	with open(os.path.join(OUT, "pads.json"), "w") as f:
		json.dump(doc, f, separators=(",", ":"))
		f.write("\n")
	o = ["// pads.h -- written by tools/padlines.py build: not to be edited",
		"// The control diagrams of the loading screens (" + ", ".join(SCREENS) + "): their lines and labels moved from the Xbox pad",
		"// to the Vita's controls, as bytes to put over the game's archives when they are read. The game reads a screen with one",
		"// read of <size> bytes at <at>; <sum> is FNV-1a of the game's own bytes there, so another disc is left as it is.",
		"// <picture>, <dims>: the screen's background in the HD pack, where padart.py draws the Vita; without it the pad stays",
		"#include <stdint.h>", "",
		"typedef struct { uint32_t at, size, data; } PadsRun;    // offset in the screen, bytes, where in pads_bytes",
		"typedef struct { const char *file; uint32_t at, size, sum, picture, dims, first, count; } PadsEntry;    // (its runs: pads_runs[first]...)", "",
		f"static const uint8_t pads_bytes[{len(blob)}] = {{"]
	o += ["\t" + "".join(f"{b}," for b in blob[k:k + 40]) for k in range(0, len(blob), 40)]
	o += ["};", "", f"static const PadsRun pads_runs[{len(table)}] = {{"]
	o += ["\t" + " ".join(f"{{{at},{size},{data}}}," for at, size, data in table[k:k + 8]) for k in range(0, len(table), 8)]
	o += ["};", "", f"static const PadsEntry pads_entries[{len(entries)}] = {{"]
	o += [f'\t{{"{s.archive}", {s.at:#x}, {s.size}, 0x{fnv(s.stream):08x}, 0x{key:08x}, 0x{dims:08x}, {first}, {count}}},   // {s.name}'
		for s, first, count, key, dims in entries]
	o += ["};", ""]
	with open(os.path.join(OUT, "pads.h"), "w") as f:
		f.write("\n".join(o))
	print(f"{OUT}/pads.json and pads.h: {len(entries)} screens, {len(table)} runs, {len(blob)} bytes")


def disc(out, force=0):
	"""A folder like work/disc, all links but the archives with a diagram: those are copies with the changes made.
	force: every loading screen is that one (under each one's name, at the end of the archive); below zero, as the game has it"""
	src = os.path.join(P, "work/disc")
	new = {archive: bytearray(open(os.path.join(DATA, archive), "rb").read()) for archives in SCREENS.values() for archive in archives}
	for screen, stream, notes in screens():
		if force >= 0:
			new[screen.archive][screen.at:screen.at + screen.size] = stream
		if abs(force) == int(screen.name[-1]):
			d, data = new[screen.archive], unpack(stream if force > 0 else screen.stream)
			for k in range(1, 10):
				other = screen.name[:-1] + str(k)
				piece = repack(stream if force > 0 else screen.stream, data.replace(screen.name.encode(), other.encode()))
				d += bytes(-len(d) % 2048)
				entry = d.index(other.encode() + b".big\0", 16, struct.unpack(">I", d[12:16])[0] + 16) - 8
				d[entry:entry + 8] = struct.pack(">2I", len(d), len(piece))
				d += piece
			d[4:8] = struct.pack("<I", len(d))
	for root in ("", "data", "data/aptanims"):
		os.makedirs(os.path.join(out, root))
		for f in sorted(os.listdir(os.path.join(src, root))):
			rel = os.path.join(root, f)
			if rel[5:] in new:
				with open(os.path.join(out, rel), "wb") as g:
					g.write(new[rel[5:]])
			elif rel not in ("data", "data/aptanims"):
				os.symlink(os.path.join(src, rel), os.path.join(out, rel))
	print(f"{out}: " + ", ".join(new) + (f" changed, every loading screen is number {abs(force)}" + (" as the game has it" if force < 0 else "") if force else " changed"))


def pack(out):
	"""An HD pack with one picture: the diagrams' background with the Vita in it, as padart.py draws it"""
	import lz4.block
	import numpy as np
	sys.path.insert(0, os.path.join(P, "tools"))
	import hd
	import padart
	import texturas
	if getattr(padart, "padlines", None) is None:
		sys.exit("padart.py still draws the console where the Xbox pad was: work/hd/pads/padart.diff first")
	index = {}
	for name, archives in SCREENS.items():
		screen = Screen(name, archives[0])
		o, key, dims = screen.picture()
		if (key, dims) in index:
			continue        # (the two screens have the same picture)
		t = texturas.Tex(name, screen.part("xsh"), o)
		assert key == hd.key_function()(t.pal, 256, hd.key_function()(t.data, t.size0 // 4, 2166136261)) and dims == t.nv << 24 | t.w << 12 | t.h
		im = padart.loading(hd.disc_rgba(t), int(name[-1]))
		with tempfile.TemporaryDirectory() as tmp:
			im.save(os.path.join(tmp, "t.png"))
			subprocess.run([hd.DDS, os.path.join(tmp, "t.png"), os.path.join(tmp, "t.dds")], check=True, stdout=subprocess.DEVNULL)
			dds = open(os.path.join(tmp, "t.dds"), "rb").read()
		fmt = 0x0C if dds[84:88] == b"DXT1" else 0x0F
		amin = 255 if fmt == 0x0C else max(0, int(np.array(im)[..., 3].min()) - 24)
		# (flags: 1 packed with LZ4, 2 shown from the first frame, as hd.py pack marks padart's pictures)
		index[key, dims] = ((len(dds) - 128, im.width, im.height, fmt, 1, amin, 3), lz4.block.compress(dds[128:], mode="high_compression", compression=12, store_size=False))
	off, rows = 16 + 28 * len(index), []
	for (key, dims), (rest, payload) in sorted(index.items()):
		rows.append(struct.pack("<5I2H4B", key, dims, off, len(payload), *rest))
		off += len(payload)
	with open(out, "wb") as f:
		f.write(b"FSHD" + struct.pack("<3I", 1, len(index), 0) + b"".join(rows) + b"".join(payload for _, (rest, payload) in sorted(index.items())))
	print(f"{out}: {len(index)} picture" + "s" * (len(index) != 1) + ", " + ", ".join(f"{k:08x}_{d >> 24:02x}_{d >> 12 & 4095}x{d & 4095}" for k, d in index))


def main():
	a = sys.argv[1:]
	if a == ["show"]:
		show()
	elif a == ["build"]:
		build()
	elif a[:1] == ["disc"] and len(a) in (2, 3):
		disc(a[1], int(a[2]) if len(a) == 3 else 0)
	elif a[:1] == ["pack"] and len(a) == 2:
		pack(a[1])
	else:
		sys.exit(__doc__)


if __name__ == "__main__":
	main()
