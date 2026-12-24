#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "pillow", "lz4"]
# ///
"""kits.py -- The players' clothes as the game mixes them in memory, rebuilt from the disc

Usage: kits.py list                      every player of the database: layers and colours
       kits.py verify [dir]              rebuilds every player and looks for each harvested picture (work/hd/harvest)
       kits.py dump <dir> [player...]    the mixed textures, named and written as a FIFS_HD_DUMP run would:
                                         <key>_<w>x<h>_f06.rgba, ready for `hd.py harvest <dir>`
       kits.py keys <file>               key, size, part and players of every texture (12b: player 12 in the second kit)
       kits.py count                     how many different textures there are and what they take at x2
       kits.py faces <file>              keys of every real player's face and hair (a list for hd.py's never.txt)
       kits.py png <player> <out dir>    one player's four textures as PNG

Reads work/disc only; nothing of it leaves this PC.

What the game does (cPlayerTextureManager, 0xB02E0-0xB0BA0)
  Each player of data/database/xdbplayr.adf wears his own clothes: a texture file and two colours
  for each of top, bottom, socks, gloves/shin pads and shoes, and one of eight skins. For every
  player the game builds four 32-bit textures of its own:
    top      256x256  skin's `tops` + tops%04d.xsh: `tops` (1st colour), `secd` (2nd), `detl`
    bottom   256x128  bott%04d.xsh: `bott` (1st colour) + `secd` (2nd) + `detl`,
                      then the socks bott1%03d.xsh: `sock` (1st) + `secd` (2nd) + `detl`
    handleg  128x128  skin's `hdlg` + hdlg%04d.xsh: `hdlg` (1st) + `secd` (2nd) + `detl`
    shoe     128x128  skin's `shoe` + shoe%04d.xsh: `shoe` (1st) + `secd` (2nd) + `detl`
  In his team's second kit (the sixteen teams of xdbteams.adf) the top takes the team's two colours
  and the bottom the second of them, in place of his own; socks, gloves and shoes stay.
  A colour is a row of xdbhsvbc.adf (hue, saturation, value, offset, contrast) put through every
  entry of the layer's palette ("HSV Tune", 0xAA900); the layers are then drawn one over another
  at the place their header gives, blended with the palette's alpha (0x16922B).
  Faces and hair (star%04d.xsh) are textures of their own, slots 0 and 1: nothing here touches them.
  Created players (tattoos, logos, face parts) are not rebuilt: their choices are in the save, not on the disc.
"""
import collections
import math
import os
import struct
import sys

import numpy as np

P = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(P, "tools"))
import texturas  # noqa: E402

DATA = texturas.DATA
HARVEST = os.path.join(P, "work/hd/harvest")
ARCHIVES = ("preloadz.big", "models.big")
# Columns of xdbplayr.adf (found by comparing rows with what the game hands to its mixing functions)
ID, STAR, SKIN = 0, 1, 49
# part: (slot in the player's texture list, texture column, 1st and 2nd colour columns)
PARTS = {"top": (2, 16, 32, 33), "bottom": (3, 21, 35, 36), "handleg": (4, 25, 40, 41), "shoe": (5, 26, 42, 43)}
SOCK = (24, 38, 39)
# xdbteams.adf: a player of the team, the two colours of its second kit (the first kit is each player's own clothes)
TEAM_PLAYER, TEAM_AWAY = 6, 13
NOBODY = 7000  # rows 6000 and 7000 are the created player's: their clothes are in the save


def f32(x):
	return struct.unpack("<f", struct.pack("<f", x))[0]


def bits(v):
	return struct.unpack("<f", struct.pack("<I", v))[0]


# The game's constants, as they are in the XBE (single precision)
K255, K360, K01, K128, K6 = bits(0x3B808081), bits(0x3B360B61), bits(0x3C23D70A), bits(0x3FA3D70A), bits(0x3E2AAAAB)


def walk(path, d):
	"""texturas.walk plus BIG3 (three-byte offsets), which is what preloadz.big is"""
	if d[1:2] == b"\xfb" and d[:1] in (b"\x10", b"\x11"):
		d = texturas.unpack(d)
	if d[:4] != b"BIG3":
		yield from texturas.walk(path, d)
		return
	pos = 16
	for _ in range(struct.unpack(">I", d[8:12])[0]):
		offset, size = int.from_bytes(d[pos:pos + 3], "big"), int.from_bytes(d[pos + 3:pos + 6], "big")
		end = d.index(b"\0", pos + 6)
		yield from walk(path + "/" + d[pos + 6:end].decode("latin1"), d[offset:offset + size])
		pos = end + 1


class Shape:
	"""One picture of a SHPX file, with what the mixing needs from its header"""

	def __init__(self, d, o):
		self.w, self.h, self.cx, self.cy = struct.unpack("<4h", d[o + 4:o + 12])
		v = struct.unpack("<I", d[o + 12:o + 16])[0]
		# x and y: 12 bits each, signed; bit 13: Morton order
		self.x, self.y = (v & 0xFFF) - (v & 0x800) * 2, (v >> 16 & 0xFFF) - (v >> 16 & 0x800) * 2
		self.morton = bool(v & 0x2000)
		assert d[o] == 0x7B and not v & 0x1000, "a palettised picture with its texels after the header"
		self.index = np.frombuffer(d, np.uint8, self.w * self.h, o + 16)
		step = int.from_bytes(d[o + 1:o + 4], "little")
		self.pal = None
		while step:  # (what hangs from it: palette 0x2A, name 0x70...)
			o += step
			step = int.from_bytes(d[o + 1:o + 4], "little")
			if d[o] == 0x2A:    # (a few palettes are shorter than 256 colours)
				self.pal = np.zeros(256, "<u4")
				n = struct.unpack("<H", d[o + 4:o + 6])[0]
				self.pal[:n] = np.frombuffer(d, "<u4", n, o + 16)

	def argb(self, pal=None):
		"""(h, w) of 0xAARRGGBB, rows from the top"""
		a = (self.pal if pal is None else pal)[self.index]
		if self.morton:
			a = a[morton(self.w, self.h).ravel()]
		return a.reshape(self.h, self.w)


_morton = {}


def morton(w, h):
	"""Where texel (x, y) is in memory (as hd.swizzle_map)"""
	if (w, h) not in _morton:
		x, y = np.meshgrid(np.arange(w), np.arange(h))
		out, shift, bit = np.zeros((h, w), np.int64), 0, 1
		while bit < w or bit < h:
			for v, side in ((x, w), (y, h)):
				if bit < side:
					out |= ((v & bit) != 0).astype(np.int64) << shift
					shift += 1
			bit <<= 1
		_morton[w, h] = out
	return _morton[w, h]


class Disc:
	def __init__(self):
		self.files = {}
		for f in ARCHIVES:
			for path, d in walk(f, open(DATA + f, "rb").read()):
				if d[:4] == b"SHPX":
					self.files.setdefault(path.split("/")[-1], d)
		self.colours = {r[0]: r[2:7] for r in table("xdbhsvbc.adf")}
		self.players = [r for r in table("xdbplayr.adf") if NOBODY not in (r[ID], r[PARTS["top"][1]])]
		# A national team's second kit: its players' tops and bottoms take the team's two colours.
		# Players are numbered in twenties, a team each
		self.away = {}
		for t in table("xdbteams.adf"):
			for player in range(t[TEAM_PLAYER] // 20 * 20, t[TEAM_PLAYER] // 20 * 20 + 20):
				self.away[player] = t[TEAM_AWAY:TEAM_AWAY + 2]
		self._shapes, self._tuned = {}, {}

	def shape(self, name, tag):
		"""Picture `tag` of file `name`, or None"""
		if (name, tag) not in self._shapes:
			d, found = self.files.get(name), None
			if d:
				for i in range(struct.unpack("<I", d[8:12])[0]):
					if d[16 + 8 * i:20 + 8 * i] == tag.encode():
						found = Shape(d, struct.unpack("<I", d[20 + 8 * i:24 + 8 * i])[0])
						break
			self._shapes[name, tag] = found
		return self._shapes[name, tag]

	def layer(self, name, tag, colour=None):
		"""The picture as 32 bits, its palette through the colour; None if the file has no such picture"""
		s = self.shape(name, tag)
		if s is None:
			return None
		pal = s.pal
		if colour is not None and any(self.colours[colour]):   # (0xAE410 leaves it alone when the five numbers are 0)
			k = (s.pal.tobytes(), colour)
			if k not in self._tuned:
				self._tuned[k] = np.array([tune(int(c), self.colours[colour]) for c in s.pal], "<u4")
			pal = self._tuned[k]
		return s.argb(pal), s.x, s.y

	def recipe(self, row, part, away=False):
		"""What decides one of a player's textures: (part, skin, file, 1st colour, 2nd colour[, socks, 1st, 2nd])"""
		_, tex, c1, c2 = PARTS[part]
		if away and part in ("top", "bottom"):
			# (seen in the harvested pictures of two teams: the top takes both colours, the bottom the second one twice)
			c1, c2 = self.away[row[ID]] if part == "top" else (self.away[row[ID]][1],) * 2
		else:
			c1, c2 = row[c1], row[c2]
		if part == "bottom":
			return (part, 0, row[tex], c1, c2) + tuple(row[c] for c in SOCK)
		return part, row[SKIN], row[tex], c1, c2

	def mix(self, recipe):
		"""(h, w) of 0xAARRGGBB: a player's texture as 0xB02E0 / 0xB0630 / 0xB04B0 / 0xB0570 leave it"""
		part, skin, tex, c1, c2 = recipe[:5]
		name = {"top": "tops", "bottom": "bott", "handleg": "hdlg", "shoe": "shoe"}[part]
		file = "%s%04d.xsh" % (name, tex)
		if part == "bottom":
			out = self.layer(file, "bott", c1)[0].copy()   # (the trousers themselves are the ground)
			layers = [self.layer(file, "secd", c2), self.layer(file, "detl")]
			sock = "bott%04d.xsh" % recipe[5]
			layers += [self.layer(sock, "sock", recipe[6]), self.layer(sock, "secd", recipe[7]), self.layer(sock, "detl")]
		else:
			out = self.layer("skin%04d.xsh" % skin, name)[0].copy()
			layers = [self.layer(file, name, c1), self.layer(file, "secd", c2), self.layer(file, "detl")] if tex else []
		for layer in layers:
			if layer:
				blit(out, *layer)
		return out


def table(name):
	"""Rows of a database file: 16-bit fields after a header of 24 bytes and two bits of type for each field"""
	d = open(DATA + "database/" + name, "rb").read()
	fields, rows = struct.unpack("<2I", d[:8])
	head = 0x18 + (((fields + 3) // 4 + 3) & ~3)
	return [struct.unpack(f"<{fields}h", d[head + i * fields * 2:head + (i + 1) * fields * 2]) for i in range(rows)]


def rgb_hsv(r, g, b):
	"""0xAA4D0. Single-precision values in memory, double precision in between, as the x87 does at 53 bits"""
	top, low = max(r, g, b), min(r, g, b)
	if top == 0:
		return 0.0, 0.0, 0.0
	delta = f32(top - low)
	s = delta / top
	if s == 0:
		h = 0.0
	else:
		h = (g - b) / delta if r == top else (b - r) / delta + 2.0 if g == top else (r - g) / delta + 4.0
		h *= K6
		if h < 0:
			h += 1.0
		h = 1.0 if h >= 1.0 else 0.0 if h <= 0 else h
	return f32(h), f32(min(max(s, 0.0), 1.0)), min(max(top, 0.0), 1.0)


def hsv_rgb(h, s, v):
	"""0xAA6C0"""
	if not v > 0:
		return 0.0, 0.0, 0.0
	if not s > 0:
		v = min(v, 1.0)
		return v, v, v
	i = math.floor(h * 6.0)
	f = f32(h * 6.0) - i
	p, q, t = f32((1.0 - s) * v), f32((1.0 - s * f) * v), f32((1.0 - (1.0 - f) * s) * v)
	if not 0 <= i <= 5:
		return 0.0, 0.0, 0.0
	return tuple(min(max(c, 0.0), 1.0) for c in ((v, t, p), (q, v, p), (p, v, t), (p, q, v), (t, p, v), (v, p, q))[i])


def tune(c, colour):
	"""0xAA900, "HSV Tune": one palette entry (0xAARRGGBB) through a colour of xdbhsvbc.adf"""
	hue, sat, val, offset, contrast = colour
	h, s, v = rgb_hsv(f32((c >> 16 & 255) * K255), f32((c >> 8 & 255) * K255), f32((c & 255) * K255))
	x = hue * K360 + h
	h = f32(x)
	if x < 0:
		h = f32(h + 1.0)
	if not h < 1.0:
		h = f32(h - 1.0)
	if sat < 0:
		s = f32((sat + 100.0) * s * K01)
	elif v != 0:
		s = f32(((100.0 - sat) * s + sat) * K01)
	s = 1.0 if s >= 1.0 else 0.0 if s <= 0 else s
	v = f32((val + 100.0) * v * K01) if val < 0 else f32(((100.0 - val) * v + val) * K01)
	v = 1.0 if v >= 1.0 else 0.0 if v <= 0 else v
	out = []
	k = float(contrast)
	off = float(offset) * K128 + 128.0
	for n, x in enumerate(hsv_rgb(h, s, v)):
		x = f32(x * 255.0 - 128.0)
		if k < 0:
			y = (100.0 + k) * K01 * x
		else:
			k = min(k, 99.0)
			y = x * 100.0 / (100.0 - k)
		# (red gets the offset in double precision, green and blue the one already stored as single)
		y += off if n == 0 else f32(off)
		y = 255.0 if y >= 255.0 else 0.0 if y <= 0 else y
		out.append(int(f32(y) if n < 2 else y))    # (blue goes from the x87 stack straight to the integer)
	return c & 0xFF000000 | out[0] << 16 | out[1] << 8 | out[2]


def blit(dst, src, x, y):
	"""0x16922B over a rectangle: nothing where alpha is 0, a copy where it is 255, a blend in between"""
	h, w = src.shape
	x0, y0, x1, y1 = max(x, 0), max(y, 0), min(x + w, dst.shape[1]), min(y + h, dst.shape[0])
	if x1 <= x0 or y1 <= y0:
		return
	s = src[y0 - y:y1 - y, x0 - x:x1 - x].astype(np.uint32)
	d = dst[y0:y1, x0:x1]
	sa = s >> 24
	out = np.maximum(sa, d >> 24) << 24
	for shift in (16, 8, 0):
		out |= (((s >> shift & 255) * sa + (d >> shift & 255) * (255 - sa) + 128) >> 8 & 255) << shift
	d[...] = np.where(sa == 255, s, np.where(sa == 0, d, out))


_key = None


def key(a):
	"""The key the pack finds it by (nv2a_gpu_gl.inc, gpu_hd_key): FNV-1a over the words of the texture as it is in memory, Morton order"""
	global _key
	if _key is None:
		import hd
		_key = hd.key_function()
	h, w = a.shape
	m = np.empty(w * h, "<u4")
	m[morton(w, h).ravel()] = a.ravel()
	return _key(m.tobytes(), w * h, 2166136261)


def rgba(a):
	"""The bytes a FIFS_HD_DUMP file holds: R, G, B, A, rows from the top"""
	return np.dstack([a >> 16 & 255, a >> 8 & 255, a & 255, a >> 24]).astype(np.uint8)


def everything(disc, players=None, away=True):
	"""{(key, w, h): (picture, part, [who wears it])} for every player's four textures, in his own clothes and in his team's second kit"""
	out, mixed = {}, {}
	for row in disc.players:
		if players and row[ID] not in players:
			continue
		for second in (False, True) if away and row[ID] in disc.away else (False,):
			for part in PARTS:
				recipe = disc.recipe(row, part, second)
				if recipe not in mixed:    # (two players dressed alike share the picture)
					a = disc.mix(recipe)
					mixed[recipe] = (key(a), a.shape[1], a.shape[0])
					out.setdefault(mixed[recipe], (a, part, []))
				who = f"{row[ID]}{'b' if second else ''}"
				if who not in out[mixed[recipe]][2] and not (second and str(row[ID]) in out[mixed[recipe]][2]):
					out[mixed[recipe]][2].append(who)
	return out


def main():
	a = sys.argv[1:]
	if a[:1] == ["list"]:
		disc = Disc()
		for r in disc.players:
			print(f"player {r[ID]:4} star{r[STAR]:04} skin {r[SKIN]}  top {r[16]:4} {r[32]:2}/{r[33]:2}  bottom {r[21]:3} {r[35]:2}/{r[36]:2}  "
				f"socks {r[24]:4} {r[38]:2}/{r[39]:2}  handleg {r[25]:3} {r[40]:2}/{r[41]:2}  shoe {r[26]:3} {r[42]:2}/{r[43]:2}"
				+ ("  second kit %d/%d" % disc.away[r[ID]] if r[ID] in disc.away else ""))
	elif a[:1] == ["verify"] and len(a) <= 2:
		made = everything(Disc())
		folder = a[1] if a[1:] else HARVEST
		found = collections.Counter()
		names = [f for f in sorted(os.listdir(folder)) if f.endswith("_f06.rgba")]
		for f in names:
			k, size, _ = f[:-5].split("_")
			w, h = map(int, size.split("x"))
			m = made.get((int(k, 16), w, h))
			same = m is not None and rgba(m[0]).tobytes() == open(os.path.join(folder, f), "rb").read()
			found[size, "same" if same else "key only" if m else "not rebuilt"] += 1
			if m and not same:
				print(f, "has the key of a rebuilt picture but other texels")
		for (size, what), n in sorted(found.items()):
			print(f"{size:8} {what:12} {n}")
		print(f"{len(made)} textures rebuilt from the disc; {sum(n for (_, what), n in found.items() if what == 'same')} of the {len(names)} harvested 32-bit pictures are among them, bit for bit")
	elif a[:1] == ["dump"] and len(a) >= 2:
		os.makedirs(a[1], exist_ok=True)
		made = everything(Disc(), set(map(int, a[2:])))    # (no players named: all of them)
		for (k, w, h), (pic, part, who) in made.items():
			with open(os.path.join(a[1], f"{k:08X}_{w}x{h}_f06.rgba"), "wb") as f:
				f.write(rgba(pic).tobytes())
		print(f"{len(made)} textures in {a[1]}")
	elif a[:1] == ["keys"] and len(a) == 2:
		made = everything(Disc())
		with open(a[1], "w") as f:
			for (k, w, h), (pic, part, who) in sorted(made.items(), key=lambda m: (m[1][1], m[1][2])):
				f.write(f"{k:08X} {w}x{h} {part} {' '.join(who)}\n")
		print(f"{len(made)} keys in {a[1]}")
	elif a[:1] == ["count"]:
		disc = Disc()
		made = everything(disc)
		total = 0
		for part in PARTS:
			pics = [pic for pic, p, who in made.values() if p == part]
			h, w = pics[0].shape
			clear = sum(1 for pic in pics if (pic >> 24 != 255).any())
			# (DXT1 4 bits a texel, DXT5 8 where there is alpha; a third more with smaller levels)
			hd = w * 2 * h * 2 // 2 * 4 // 3
			size = (len(pics) + clear) * hd
			total += size
			print(f"{part:8} {len(pics):4} different  {w}x{h}  {clear} with alpha  {w * h * 4 // 1024} KB each as the game's  "
				f"{hd // 1024} KB each at x2 as DXT1  {size / 1048576:6.1f} MB at x2")
		own = everything(disc, away=False)
		print(f"{len(disc.players)} players, {len(made)} textures, {total / 1048576:.1f} MB at x2 before LZ4 "
			f"({len(own)} of them without the second kits: " + ", ".join(f"{sum(1 for m in own.values() if m[1] == part)} {part}" for part in PARTS) + ")")
	elif a[:1] == ["faces"] and len(a) == 2:
		disc = Disc()
		with open(a[1], "w") as f:
			f.write("# Faces and hair of the real players as the game hands them to the GPU (32 bits, from star%04d.xsh): never to be enlarged\n")
			n = 0
			for name in sorted(disc.files):
				for tag in ("face", "hair") if name.startswith("star") else ():
					shape = disc.shape(name, tag)
					if shape and shape.morton:
						f.write(f"{key(shape.argb()):08x}  # {name} {tag} {shape.w}x{shape.h}\n")
						n += 1
		print(f"{n} keys in {a[1]}")
	elif a[:1] == ["png"] and len(a) == 3:
		from PIL import Image
		disc = Disc()
		os.makedirs(a[2], exist_ok=True)
		for row in disc.players:
			if row[ID] == int(a[1]):
				for part in PARTS:
					for second in (False, True) if row[ID] in disc.away and part in ("top", "bottom") else (False,):
						pic = disc.mix(disc.recipe(row, part, second))
						Image.fromarray(rgba(pic)).save(os.path.join(a[2], f"player{row[ID]:04}{'b' if second else ''}_{part}_{key(pic):08X}.png"))
	else:
		sys.exit(__doc__)


if __name__ == "__main__":
	main()
