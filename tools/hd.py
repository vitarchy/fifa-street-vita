#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "pillow", "lz4"]
# ///
"""hd.py -- The HD texture pack: the disc's textures at twice their size, as DXT, in one file

Usage: hd.py plan                  what would go in, by kind, and each stadium's memory
       hd.py build [kind...]       upscales what is missing from work/hd/cache (stop it and run it again: it goes on)
       hd.py levels [kind...]      remakes the smaller levels of what is built, without the model (see "levels" below)
       hd.py pack                  work/hd/hd.pak from the cache (HD_PACK=<file>: another file, to try a pack before it replaces that one)
       hd.py lists                 work/hd/hd.lst: which of them each stadium has (goes next to the pack)
       hd.py sheet <kind> <out.png> [n]   the game's texture next to the pack's, n of them
       hd.py harvest <dump dir>    moves to work/hd/harvest what a FIFS_HD_DUMP run wrote and the disc does not hold

Reads work/disc and work/hd/harvest only; nothing of it leaves this PC. The port reads the pack
(nv2a_gpu_gl.inc, gpu_hd_*): FIFS_HD_PACK=<file>, on the Vita ux0:data/fifastreet/hd.pak.

Where the pictures come from
  disc     every SHPX picture (tools/texturas.py). Their bytes in memory are the disc's, so the
           key (FNV-1a over the words of level 0, then the palette's) is worked out without playing.
  harvest  what the game makes in memory and the disc does not hold: kits (layers, tint and skin put
           together, one per player), the scoreboard's sheet (it carries both teams' flags), letter
           sheets and each line of text (the game draws every string into a texture of its own).
           A desktop run with FIFS_HD_DUMP=work/hd/harvest writes them as
           <key>_<w>x<h>_f<fmt>.rgba. Only what was seen in those runs is in the pack: other
           teams, strings and languages keep the game's own pictures.

What goes in (KINDS below)
  never    faces, hair and portraits of real players (project rule), from the disc or harvested:
           a harvested picture that looks like a disc face or hair is dropped, and so is every key
           in NEVER_KEYS (menu art with players) and in work/hd/never.txt. Kit layers and the scoreboard's flags as the disc holds them: the
           game mixes them in memory and the GPU never sees them apart.
  skipped  under 16 texels a side or 1024 in all (512 for a stadium's own pictures: its wire fences
           are tiles of 32x16); over 512 a side (the screen is 960x544), or
           over 256x256 if it is DXT already (it would take four times its memory), but for the
           pitches, which do go in (about 1 MB each, outside the budget); with no
           detail to enlarge (gradients, light maps, flat colour: DETAIL).
  x2       the rest. Sides that are not a power of two are stretched to one (the coordinates are
           0-1, and the Vita wants powers of two for smaller levels).
  format   DXT1 when every texel is opaque, DXT5 otherwise.
  levels   smaller levels for what is drawn in the scene (stadiums, ball, kits); none for menus,
           scoreboard and text, drawn at about one texel a pixel: with levels the GPU would pick
           the half-size one and the gain would be lost.
           Stadiums and balls: only the levels above the game's size are the enlarged picture. The
           level of the game's size is the game's own picture, and below it come the game's own
           smaller levels, as many as the port gives the GPU (the disc's for DXT, none for palettised
           and 32-bit textures). At 960x544 most of a stadium is drawn at a pixel or less for each
           of the game's texels, where the GPU reads those levels: averaged from the enlarged picture
           they had less grain than the game's own, and a chain longer than the game's blurred what
           the game leaves sharp far away (on the console the far side of the pitches was smoother
           with the pack than without it).

Memory (the Vita has about 16 MB of main memory and 2-3 MB of video memory free in a match)
  The port gives the GPU palettised and 32-bit textures as RGBA, 4 bytes a texel, without levels;
  DXT ones as they are. So at x2:
    from palette or 32 bits   DXT1 2 bytes for each texel of the game's (half), DXT5 4 (the same);
                              a third more with levels
    from DXT1 / DXT3          4 times what it took
  Only the stadiums' DXT textures cost memory, and BUDGET is what each stadium may take over the
  game's own: the ones that gain least for their size are left as they are until it fits.
"""
import collections
import ctypes
import glob
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

import lz4.block
import numpy as np
from PIL import Image, ImageFilter

P = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(P, "tools"))
import texturas  # noqa: E402

HD = os.path.join(P, "work/hd")
CACHE = os.path.join(HD, "cache")
HARVEST = os.path.join(HD, "harvest")
PACK = os.environ.get("HD_PACK") or os.path.join(HD, "hd.pak")
ESRGAN = os.environ.get("ESRGAN", "realesrgan-ncnn-vulkan")
DDS = os.path.join(P, "../fifa-street-2-vita/profile/tools/dds_encode")
MODELS = os.environ.get("ESRGAN_MODELS", "models")

BUDGET = 16 << 20  # bytes a stadium's pictures may take on the GPU, all together
SIDE = 1024        # the longest side of a stadium's picture at x4 (the pitches are 2048)
DETAIL = 1.2       # mean difference (0-255) between a picture and itself blurred; below it there is nothing to enlarge
HIDDEN = 1.0       # the same difference, over see-through texels alone: above it their colour is a picture too
PAD = 8            # texels added round a picture before the model sees it (wrapped or repeated), cut off afterwards
BATCH = 48         # pictures a Real-ESRGAN run
MODEL_ALPHA = "realesr-animevideov3-x4"
# kind: (order, model, smaller levels, wrapped edges)
# smaller levels: False none, True averaged from the picture, "game" the game's own from its size down
KINDS = {
	"marcador": (0, "realesr-animevideov3-x4", False, False),
	"texto": (1, "realesr-animevideov3-x4", False, False),
	"menús": (2, "realesr-animevideov3-x4", False, False),
	"estadios": (3, "4xLSDIRCompactC3", "game", True),
	# (4xNomos8kSC left the balls nearly as soft as a plain enlargement: 1.1 times its edges; this one 1.8)
	"balones": (4, "4xLSDIRCompactC3", "game", True),
	"ropa": (5, "4xNomos8kSC", True, False),
}
NEVER = ("caras", "pelo", "retratos", "camisetas", "pantalones", "otros modelos")
# Menu art with real players in it, by key (found by eye in the sheets)
NEVER_KEYS = {0x4cdb231d}  # f_MAIN_i_0100 / 9: the three players of the main menu
# Faces in a picture that does get enlarged, by key: those parts are only made bigger, never redrawn by a model
FACES = {0x4d03748e: [(304, 130, 362, 206), (394, 78, 464, 169), (500, 116, 564, 186)],  # f_bg_press, the title screen
	0xba3f2cf1: [(411, 130, 470, 206), (502, 78, 572, 169), (608, 116, 672, 186)]}  # f_bg_press_w
# NV2A colour format -> SHPX type of texturas.py
NV = {0x0C: "DXT1", 0x0E: "DXT3", 0x0B: "P8", 0x06: "ARGB"}

KEY_C = "#include <stdint.h>\nuint32_t hd_key(const uint32_t *p, uint32_t n, uint32_t h) { uint32_t i; for (i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u; return h; }\n"


def key_function():
	so = os.path.join(HD, "hd_key.so")
	if not os.path.exists(so):
		os.makedirs(HD, exist_ok=True)
		subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-x", "c", "-", "-o", so], input=KEY_C.encode(), check=True)
	f = ctypes.CDLL(so).hd_key
	f.restype = ctypes.c_uint32
	return f


class Tex(texturas.Tex):
	"""A disc texture with its smaller levels too: they follow level 0 in the file"""

	def __init__(self, path, d, o):
		super().__init__(path, d, o)
		self.more = d[o + 16 + self.size0:o + int.from_bytes(d[o + 1:o + 4], "little")] if self.levels > 1 and self.fmt in ("DXT1", "DXT3") else b""


texturas.Tex = Tex


class Pic:
	"""One picture of the pack: where it comes from and what it becomes"""
	why = ""  # why it is left out
	times = 2  # how much bigger it gets: 2 or 4

	def out_size(self, times=0):
		def side(v):
			p = 4
			while p < v * (times or self.times) * 3 // 4:
				p *= 2
			return p
		return side(self.w), side(self.h)

	def name(self):
		return f"{self.key:08x}_{self.nv:02x}_{self.w}x{self.h}"

	def gpu_now(self):
		if self.fmt in ("DXT1", "DXT3"):
			return self.w * self.h * (1 if self.fmt == "DXT3" else 0.5) * (4 / 3 if self.levels > 1 else 1)
		return self.w * self.h * 4

	def given(self):
		"""How many levels of the game's picture the port gives the GPU: the disc's for DXT, down to 4x4; one for the rest"""
		n = 1
		while self.tex and self.fmt in ("DXT1", "DXT3") and n < self.levels and self.w >> n >= 4 and self.h >> n >= 4:
			n += 1
		return n

	def above(self):
		"""How many levels of the pack's picture are larger than the game's: the rest are the game's own (0: not that kind of chain)"""
		w, h = self.out_size()
		k = (w // self.w).bit_length() - 1
		return k if KINDS[self.kind][2] == "game" and k > 0 and (self.w << k, self.h << k) == (w, h) else 0

	def gpu_hd(self, times=0):
		w, h = self.out_size(times)
		texel = 0.5 if self.opaque else 1
		if KINDS[self.kind][2] == "game":
			own = self.w * self.h * texel * (4 / 3 if self.given() > 1 else 1)
			return own + sum((w >> k) * (h >> k) * texel for k in range(8) if w >> k > self.w)
		return w * h * texel * (4 / 3 if KINDS[self.kind][2] else 1)


def swizzle_map(w, h):
	x, y = np.meshgrid(np.arange(w), np.arange(h))
	out, shift, bit = np.zeros((h, w), np.int64), 0, 1
	while bit < w or bit < h:
		for v, side in ((x, w), (y, h)):
			if bit < side:
				out |= ((v & bit) != 0).astype(np.int64) << shift
				shift += 1
		bit <<= 1
	return out


def dxt_rgba(fmt, w, h, data):
	"""DXT blocks ("DXT1", "DXT3" or "DXT5") as an array (h, w, 4), RGBA"""
	head = bytearray(128)
	head[:4] = b"DDS "
	struct.pack_into("<7I", head, 4, 124, 0x81007, h, w, len(data), 0, 1)
	struct.pack_into("<2I4s", head, 76, 32, 4, fmt.encode())
	struct.pack_into("<I", head, 108, 0x1000)
	return np.array(Image.open(io.BytesIO(bytes(head) + data)).convert("RGBA"))


def disc_rgba(t, rows=False):
	"""A texturas.Tex as an array (h, w, 4), RGBA; rows: its texels read as plain rows"""
	w, h = t.w, t.h
	if t.fmt in ("DXT1", "DXT3"):
		return dxt_rgba(t.fmt, w, h, t.data)
	pot = not (w & (w - 1) or h & (h - 1) or rows)
	if t.fmt == "P8":
		i = np.frombuffer(t.data, np.uint8)[:w * h]
		a = np.frombuffer(t.pal, np.uint8).reshape(256, 4)[i]
	else:
		a = np.frombuffer(t.data, np.uint8)[:w * h * 4].reshape(-1, 4)
	a = a[swizzle_map(w, h).ravel()] if pot else a  # sizes that are not a power of two are plain rows
	return np.ascontiguousarray(a.reshape(h, w, 4)[:, :, [2, 1, 0, 3]])


def thumb(rgba):
	return np.asarray(Image.fromarray(rgba[:, :, :3]).resize((16, 16), Image.BOX), np.int16)


def detail(rgba):
	"""How much there is to enlarge: the mean difference from the picture at half size, colour and alpha"""
	im = Image.fromarray(rgba)
	low = im.resize((max(1, im.width // 2), max(1, im.height // 2)), Image.BOX).resize(im.size, Image.BILINEAR)
	d = np.abs(np.asarray(im, np.int16) - np.asarray(low, np.int16)).astype(np.float32)
	d[:, :, :3] *= (rgba[:, :, 3:4] > 0)  # (colour under see-through texels does not count)
	return float(d.mean(axis=(0, 1)).max())


def floor(p):
	"""A stadium's pitch: half of what is on the screen (the skies are 512x256)"""
	return p.kind == "estadios" and p.w == 1024 and p.h == 512


def pictures(log=None):
	"""Every picture, from the disc and harvested, with the reason of the ones left out"""
	key = key_function()
	pics, seen, faces = [], {}, []
	never = set(NEVER_KEYS)
	if os.path.exists(os.path.join(HD, "never.txt")):
		never = {int(line.split()[0], 16) for line in open(os.path.join(HD, "never.txt")) if line.strip() and line[0] != "#"}
	for t in texturas.textures():
		p = Pic()
		p.kind, p.path, p.w, p.h, p.fmt, p.nv, p.levels = texturas.kind(t.path), t.path, t.w, t.h, t.fmt, t.nv, t.levels
		p.key = key(t.data, t.size0 // 4, 2166136261)
		if t.pal:
			p.key = key(t.pal, 256, p.key)
		p.tex = t
		if p.kind in ("caras", "pelo"):
			faces.append(thumb(disc_rgba(t)))
		if p.name() in seen:
			seen[p.name()].paths.append(t.path)
			continue
		p.paths = [t.path]
		seen[p.name()] = p
		pics.append(p)
	faces = np.array(faces)
	for f in sorted(glob.glob(os.path.join(HARVEST, "*.rgba"))):
		k, size, fmt = os.path.basename(f)[:-5].split("_")
		p = Pic()
		p.key, p.nv = int(k, 16), int(fmt[1:], 16)
		p.w, p.h = map(int, size.split("x"))
		p.fmt, p.levels, p.path, p.paths, p.tex = NV.get(p.nv, "RGBA"), 1, "harvest/" + os.path.basename(f), [], None
		if p.name() in seen:
			continue
		p.file = f
		# (the scoreboard's sheet is 512 wide and carries both teams' flags; kits are 256 and 128)
		p.kind = "texto" if p.nv == 0x0B else "otros" if p.nv != 0x06 else "marcador" if p.w == 512 else "ropa"
		# A harvested picture that is a disc face or its hair, as the game put it in memory
		if p.kind == "ropa" and len(faces):
			near = np.abs(faces - thumb(load(p))).mean(axis=(1, 2, 3)).min()
			if near < 24:
				p.kind, p.why = "caras", "a real player's face or hair"
		seen[p.name()] = p
		pics.append(p)
	for p in pics:
		if p.why:
			continue
		if p.key in never:
			p.why = "a real player's face or hair"
		elif p.kind in NEVER or "/port.xsh/" in p.path:     # (port: the players' small portraits)
			p.why = "a real player's face or hair" if p.kind not in ("camisetas", "pantalones", "otros modelos") else "a layer the game mixes in memory"
		elif p.kind not in KINDS:
			p.why = "no rule for its kind"
		# (mm01, mm02: loose copies of the smaller levels of the stadium picture before them)
		elif p.w < 16 or p.h < 16 or p.w * p.h < (512 if p.kind == "estadios" and p.path.split("/")[-1][:2] != "mm" else 1024):
			p.why = "tiny"
		elif p.w * p.h > 1024 * 512 or (p.kind == "texto" and max(p.w, p.h) > 512):
			p.why = "large already"
		else:
			a = load(p)
			p.opaque = bool((a[:, :, 3] == 255).all())
			p.detail = detail(a)
			if p.detail < DETAIL:
				p.why = "nothing to enlarge"
			# Pictures the disc holds as plain rows (the scoreboard's flags): the GPU wants them in
			# Morton order, so the game copies them into a sheet of its own and never binds them
			elif p.tex and p.fmt in ("P8", "ARGB") and detail(disc_rgba(p.tex, True)) < 0.7 * p.detail:
				p.why = "a layer the game mixes in memory"
	budget(pics, log)
	return pics


def budget(pics, log):
	"""Every stadium picture at x2, and at x4 those that gain most for their memory, while each stadium stays within BUDGET"""
	stadiums, used = collections.defaultdict(list), collections.Counter()
	for p in pics:
		p.stadiums = {q.split("/")[1] for q in p.paths if q.startswith("stadium/")} if p.kind == "estadios" else set()
		for s in p.stadiums:
			stadiums[s].append(p)
			used[s] += p.gpu_now() if p.why else p.gpu_hd()
	for p in sorted((p for p in pics if p.stadiums and not p.why and not floor(p)), key=lambda p: -p.detail / (p.gpu_hd(4) - p.gpu_hd(2))):
		more = p.gpu_hd(4) - p.gpu_hd(2)
		if max(p.out_size(4)) <= SIDE and all(used[s] + more <= BUDGET for s in p.stadiums):
			p.times = 4
			for s in p.stadiums:
				used[s] += more
	for p in pics:
		if p.kind == "balones":
			p.times = 4
	for s, ps in sorted(stadiums.items()):
		if log:
			log(f"{s:13} {len(ps):4} textures {sum(p.gpu_now() for p in ps) / 1048576:5.2f} MB as the game's: {sum(not p.why and p.times == 4 for p in ps):3} at x4, "
				f"{sum(not p.why and p.times == 2 for p in ps):3} at x2, {sum(bool(p.why) for p in ps):2} as they are, {used[s] / 1048576:5.2f} MB")


def load(p):
	if p.tex:
		return disc_rgba(p.tex)
	return np.frombuffer(open(p.file, "rb").read(), np.uint8).reshape(p.h, p.w, 4).copy()


def bleed(a, keep=False):
	"""Colour of the texels next to see-through ones spread under them, so the model sees no dark rim"""
	rgb, known = a[:, :, :3].astype(np.float32), a[:, :, 3] > 0
	if known.all() or not known.any():
		return a[:, :, :3]
	# A picture under the see-through part: the game draws it without its alpha (Mexico's pitch lost its cobbles)
	if keep and detail(np.dstack([np.where(known[..., None], a[~known][:, :3].mean(axis=0).astype(np.uint8), a[:, :, :3]), np.full(known.shape, 255, np.uint8)])) > HIDDEN * (~known).mean():
		return a[:, :, :3]
	for _ in range(2 * PAD):
		total, count = np.zeros_like(rgb), np.zeros(known.shape, np.float32)
		for dy, dx in ((0, 1), (0, -1), (1, 0), (-1, 0)):
			total += np.roll(rgb * known[:, :, None], (dy, dx), (0, 1))
			count += np.roll(known, (dy, dx), (0, 1))
		new = ~known & (count > 0)
		rgb[new] = total[new] / count[new][:, None]
		known = known | new
	rgb[~known] = rgb[known].mean(axis=0)
	return rgb.astype(np.uint8)


def enlarge(batch, model, tmp):
	"""{name: array (h, w, 3)} through Real-ESRGAN x4, one run; what comes back, by name"""
	src, dst = os.path.join(tmp, "in"), os.path.join(tmp, "out")
	for d in (src, dst):
		shutil.rmtree(d, ignore_errors=True)
		os.makedirs(d)
	for name, a in batch.items():
		Image.fromarray(a).save(os.path.join(src, name + ".png"))
	# (tiles of 128: with 256 this GPU gave black pictures, or pieces of another)
	subprocess.run(["nice", "-n", "15", ESRGAN, "-i", src, "-o", dst, "-n", model, "-s", "4", "-t", "128", "-m", MODELS, "-f", "png"],
		stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	out = {}
	for name in batch:
		f = os.path.join(dst, name + ".png")
		if os.path.exists(f):
			out[name] = np.array(Image.open(f).convert("RGB"))
	return out


def fit(big, small, size, what):
	"""The model's x4 (padded) cut and brought to size, kept true to the game's picture.

	Its average over each of the game's texels is put back to the game's value: tone and tiles
	that meet stay as they were. A result that is far from the game's picture (the black or
	mixed-up ones this GPU gives now and then) is thrown away for a plain enlargement.
	"""
	mode = "RGB" if small.ndim == 3 else "L"
	plain = Image.fromarray(small, mode).resize(size, Image.LANCZOS)
	if big is None:
		return np.asarray(plain), False
	h, w = small.shape[:2]
	hd = Image.fromarray(big[PAD * 4:PAD * 4 + h * 4, PAD * 4:PAD * 4 + w * 4]).resize(size, Image.LANCZOS)
	if mode == "L":
		hd = hd.convert("L")
	down = np.asarray(hd.resize((w, h), Image.BOX), np.float32)
	off = small.astype(np.float32) - down
	if np.abs(off).mean() > 14:
		return np.asarray(plain), False
	channels = [Image.fromarray(off[..., c] if mode == "RGB" else off, "F").resize(size, Image.BICUBIC) for c in range(3 if mode == "RGB" else 1)]
	fix = np.stack([np.asarray(c) for c in channels], axis=-1) if mode == "RGB" else np.asarray(channels[0])
	return np.clip(np.asarray(hd, np.float32) + fix, 0, 255).astype(np.uint8), True


def model(p):
	"""The menus' photographs, walls and flags get the stadiums' model: the one for drawings leaves them as they were"""
	return KINDS["estadios"][1] if p.kind == "menús" and p.w * p.h >= 64 * 64 else KINDS[p.kind][1]


def encode(rgba, tmp, levels=False):
	"""A picture as DXT: (0x0C DXT1 or 0x0F DXT5, how many levels, their bytes)"""
	png, dds = os.path.join(tmp, "t.png"), os.path.join(tmp, "t.dds")
	Image.fromarray(rgba).save(png)
	subprocess.run([DDS, png, dds] + (["--mips", "128"] if levels else []), check=True, stdout=subprocess.DEVNULL)
	d = open(dds, "rb").read()
	return 0x0C if d[84:88] == b"DXT1" else 0x0F, max(d[28], 1), d[128:]


def own(p, fmt, data, amin, tmp):
	"""The levels larger than the game's picture, out of a built one, and under them the game's own: (levels, lowest alpha, bytes)

	A DXT1 level goes in as the disc has it, and so do the colours of a DXT3 one (only its alpha is
	coded again, as DXT5). The rest are the game's picture through the same encoder as the enlarged one.
	"""
	w, h = p.out_size()
	top = sum((w >> k) * (h >> k) for k in range(p.above())) // 16 * (8 if fmt == 0x0C else 16)
	if len(data) < top:
		sys.exit(f"{p.name()}: {len(data)} bytes built, {top} wanted for its {p.above()} larger levels")
	out, low = [data[:top]], 255
	more = p.tex.data + p.tex.more if p.tex and p.fmt in ("DXT1", "DXT3") else b""
	for k in range(p.given()):
		lw, lh = p.w >> k, p.h >> k
		size = lw * lh // 16 * (8 if p.fmt == "DXT1" else 16)
		raw, more = more[:size], more[size:]
		a = dxt_rgba(p.fmt, lw, lh, raw) if k else load(p)
		if fmt == 0x0C and p.fmt == "DXT1":
			lv = raw
		else:
			if fmt == 0x0C:
				a[:, :, 3] = 255
			f, _, lv = encode(np.dstack([bleed(a, p.kind == "estadios"), a[:, :, 3]]), tmp)
			if f != fmt:    # (a level with no see-through texel in a picture that has them)
				lv = b"".join(b"\xff\xff" + bytes(6) + lv[i:i + 8] for i in range(0, len(lv), 8))
			if p.fmt == "DXT3" and fmt == 0x0F:
				lv = b"".join(lv[i:i + 8] + raw[i + 8:i + 16] for i in range(0, len(lv), 16))
		low = min(low, int(a[:, :, 3].min()))
		out.append(lv)
	# (DXT1 with a see-through texel in a smaller level: 0, not known, as the port counts the game's own)
	amin = (255 if low == 255 else 0) if fmt == 0x0C else min(amin, max(0, low - 24))
	return p.above() + p.given(), amin, b"".join(out)


def store(p, fmt, n, amin, data):
	"""A built picture into the cache"""
	w, h = p.out_size()
	z = zlib.compress(data, 9)
	flags = 1 if len(z) < len(data) - 64 else 0
	with open(os.path.join(CACHE, p.name() + ".tmp"), "wb") as f:
		f.write(struct.pack("<2I2H4B", len(data), 0, w, h, fmt, n, amin, flags) + (z if flags else data))
	os.rename(os.path.join(CACHE, p.name() + ".tmp"), os.path.join(CACHE, p.name() + ".hd"))


def built(p):
	"""Whether the cache has it at the size it goes in"""
	f = os.path.join(CACHE, p.name() + ".hd")
	return os.path.exists(f) and struct.unpack("<2H", open(f, "rb").read(12)[8:]) == p.out_size()


def build(kinds):
	os.makedirs(CACHE, exist_ok=True)
	pics = [p for p in pictures(print) if not p.why and (not kinds or p.kind in kinds) and not built(p)]
	pics.sort(key=lambda p: (KINDS[p.kind][0], p.path))
	print(f"{len(pics)} to do")
	tmp = tempfile.mkdtemp(prefix="hd-")
	done = plain = 0
	try:
		while pics:
			kind = pics[0].kind
			batch = [p for p in pics if p.kind == kind and model(p) == model(pics[0])][:BATCH]
			pics = [p for p in pics if p not in batch]
			_, _, levels, wrap = KINDS[kind]
			src = {p.name(): load(p) for p in batch}
			pad = {n: np.pad(bleed(a, kind == "estadios"), ((PAD, PAD), (PAD, PAD), (0, 0)), "wrap" if wrap else "edge") for n, a in src.items()}
			colour = enlarge(pad, model(batch[0]), tmp)
			pad = {p.name(): np.pad(np.repeat(src[p.name()][:, :, 3:], 3, axis=2), ((PAD, PAD), (PAD, PAD), (0, 0)), "wrap" if wrap else "edge")
				for p in batch if not p.opaque and src[p.name()][:, :, 3].min() != src[p.name()][:, :, 3].max()}
			alpha = enlarge(pad, MODEL_ALPHA, tmp) if pad else {}
			for p in batch:
				a, size = src[p.name()], p.out_size()
				rgb, ok = fit(colour.get(p.name()), bleed(a, kind == "estadios"), size, "colour")
				plain += not ok
				if p.key in FACES:
					m = Image.new("L", size)
					for box in FACES[p.key]:
						m.paste(255, tuple(v * size[0] // p.w for v in box))
					m = m.filter(ImageFilter.GaussianBlur(4))
					rgb = np.asarray(Image.composite(Image.fromarray(a[:, :, :3]).resize(size, Image.LANCZOS), Image.fromarray(rgb), m))
				out = np.dstack([rgb, np.full((size[1], size[0]), a[0, 0, 3], np.uint8)])
				if not p.opaque and a[:, :, 3].min() != a[:, :, 3].max():
					out[:, :, 3] = fit(alpha.get(p.name()), a[:, :, 3], size, "alpha")[0]
				if p.opaque:
					out[:, :, 3] = 255
				fmt, n, data = encode(out, tmp, levels)
				amin = 255 if fmt == 0x0C else max(0, int(out[:, :, 3].min()) - 24)
				if p.above():
					n, amin, data = own(p, fmt, data, amin, tmp)
				store(p, fmt, n, amin, data)
				done += 1
			print(f"{kind}: {done} done, {len(pics)} left, {plain} plain", flush=True)
	finally:
		shutil.rmtree(tmp, ignore_errors=True)


def relevel(kinds):
	"""The game's own levels put under what is built already, where they go (KINDS: "game"); the model is not run"""
	pics = [p for p in pictures() if not p.why and (not kinds or p.kind in kinds) and p.above() and built(p)]
	tmp = tempfile.mkdtemp(prefix="hd-")
	try:
		for i, p in enumerate(pics):
			d = open(os.path.join(CACHE, p.name() + ".hd"), "rb").read()
			fmt, _, amin, flags = struct.unpack("<4B", d[12:16])
			store(p, fmt, *own(p, fmt, zlib.decompress(d[16:]) if flags & 1 else d[16:], amin, tmp))
			if i % 200 == 199:
				print(f"{i + 1} of {len(pics)}", flush=True)
	finally:
		shutil.rmtree(tmp, ignore_errors=True)
	print(f"{len(pics)} pictures with the game's own levels")


def cached(p):
	"""(size, w, h, fmt, levels, amin, flags, payload) of a picture already built"""
	own = os.path.join(CACHE, p.name() + (".part" if p.nv == 0x86 else ".pad"))        # drawn by padart.py: the Vita and its buttons
	d = open(own if os.path.exists(own) else os.path.join(CACHE, p.name() + ".hd"), "rb").read()
	size, _, w, h, fmt, levels, amin, flags = struct.unpack("<2I2H4B", d[:16])
	return size, w, h, fmt, levels, amin, flags, d[16:]


def pack():
	pics = [p for p in pictures() if not p.why and built(p) and p.kind != "marcador" or os.path.exists(os.path.join(CACHE, p.name() + ".pad"))]
	for f in glob.glob(os.path.join(CACHE, "*.part")):      # the scoreboard's sheet and flags (padart.py)
		p = Pic()
		k, nv, size = os.path.basename(f)[:-5].split("_")
		p.key, p.nv, (p.w, p.h), p.kind, p.tex, p.path = int(k, 16), int(nv, 16), map(int, size.split("x")), "marcador", None, f
		p.fmt, p.levels = "ARGB", 1
		pics.append(p)
	pics.sort(key=lambda p: (p.key, p.nv << 24 | p.w << 12 | p.h))
	off, index, data = 16 + 28 * len(pics), [], []
	kinds = collections.defaultdict(lambda: [0, 0, 0, 0])
	for p in pics:
		size, w, h, fmt, levels, amin, flags, payload = cached(p)
		# The cache keeps them inside zlib; the port unpacks LZ4, which costs the Vita next to nothing
		raw = zlib.decompress(payload) if flags & 1 else payload
		payload = lz4.block.compress(raw, mode="high_compression", compression=12, store_size=False)
		flags = 1
		if len(payload) > len(raw) - 64:
			payload, flags = raw, 0
		if p.nv == 0x86 or os.path.exists(os.path.join(CACHE, p.name() + ".pad")):
			flags |= 2     # (shown from the first frame, or the Xbox pad would be seen before it)
		index.append(struct.pack("<5I2H4B", p.key, p.nv << 24 | p.w << 12 | p.h, off, len(payload), size, w, h, fmt, levels, amin, flags))
		data.append(payload)
		off += len(payload)
		k = kinds[p.kind]
		k[0] += 1
		k[1] += len(payload)
		k[2] += size
		k[3] += p.gpu_now()
	with open(PACK + ".tmp", "wb") as f:
		f.write(b"FSHD" + struct.pack("<3I", 1, len(pics), 0) + b"".join(index) + b"".join(data))
	os.rename(PACK + ".tmp", PACK)
	for kind, (n, disk, gpu, now) in sorted(kinds.items(), key=lambda k: KINDS[k[0]][0]):
		print(f"{kind:9} {n:5} pictures  {disk / 1048576:7.2f} MB in the pack  {gpu / 1048576:7.2f} MB on the GPU ({now / 1048576:7.2f} MB as the game's)")
	print(f"{PACK}: {len(pics)} pictures, {off / 1048576:.1f} MB")


def lists():
	"""work/hd/hd.lst: which pictures of the pack each stadium has, the largest first; the port reads them while a match loads"""
	rows = []
	for p in pictures():
		if p.why or p.kind != "estadios" or not built(p):
			continue
		size = cached(p)[0]
		for v in sorted(q.split(".")[0].lower() for q in p.stadiums):
			rows.append((v, -size, p.key, p.nv << 24 | p.w << 12 | p.h))
	with open(PACK[:-4] + ".lst", "w") as f:
		f.writelines(f"{v} {key:08x} {dims:08x}\n" for v, _, key, dims in sorted(rows))
	for v, n in sorted(collections.Counter(r[0] for r in rows).items()):
		print(f"{v} {n} pictures, {-sum(r[1] for r in rows if r[0] == v) / 1048576:.1f} MB")


def plan():
	pics = pictures(print)
	rows = collections.defaultdict(lambda: [0, 0.0, 0.0])
	for p in pics:
		r = rows[p.kind, p.why or "x2"]
		r[0] += 1
		r[1] += p.gpu_now()
		r[2] += 0 if p.why else p.gpu_hd()
	for (kind, why), (n, now, hd) in sorted(rows.items()):
		print(f"{kind:14} {why:34} {n:5}  {now / 1048576:7.2f} MB as the game's" + (f"  {hd / 1048576:7.2f} MB at x2" if hd else ""))
	todo = [p for p in pics if not p.why]
	print(f"{len(todo)} pictures in the pack, {sum(os.path.exists(os.path.join(CACHE, p.name() + '.hd')) for p in todo)} built")


def decode(p):
	size, w, h, fmt, levels, amin, flags, payload = cached(p)
	d = zlib.decompress(payload) if flags & 1 else payload
	head = bytearray(128)
	head[:4] = b"DDS "
	struct.pack_into("<7I", head, 4, 124, 0x81007, h, w, 0, 0, 1)
	struct.pack_into("<2I4s", head, 76, 32, 4, b"DXT1" if fmt == 0x0C else b"DXT5")
	struct.pack_into("<I", head, 108, 0x1000)
	return Image.open(io.BytesIO(bytes(head) + d[:w * h // (2 if fmt == 0x0C else 1)])).convert("RGBA")


def sheet(kind, out, n=24):
	pics = [p for p in pictures() if not p.why and p.kind == kind and os.path.exists(os.path.join(CACHE, p.name() + ".hd"))]
	pics = pics[::max(1, len(pics) // n)][:n]
	cell, cols = 256, 4
	im = Image.new("RGB", (cols * 2 * cell, -(-len(pics) // cols) * cell), (70, 70, 100))
	for i, p in enumerate(pics):
		for j, a in enumerate((Image.fromarray(load(p)), decode(p))):
			a = a.resize((cell, cell * a.height // a.width) if a.width >= a.height else (cell * a.width // a.height, cell), Image.BILINEAR)
			im.paste(a, ((i % cols * 2 + j) * cell, i // cols * cell), a)
	im.save(out)


def main():
	a = sys.argv[1:]
	if a[:1] == ["plan"]:
		plan()
	elif a[:1] == ["build"]:
		build(a[1:])
	elif a[:1] == ["levels"]:
		relevel(a[1:])
	elif a[:1] == ["pack"]:
		pack()
	elif a[:1] == ["lists"]:
		lists()
	elif a[:1] == ["sheet"] and len(a) in (3, 4):
		sheet(a[1], a[2], *map(int, a[3:]))
	elif a[:1] == ["harvest"] and len(a) == 2:
		os.makedirs(HARVEST, exist_ok=True)
		have = {p.name() for p in pictures() if p.tex}
		new = 0
		for f in sorted(glob.glob(os.path.join(a[1], "*.rgba"))):
			k, size, fmt = os.path.basename(f)[:-5].split("_")
			# (video frames, f24, get there when a video stops on one)
			if fmt not in ("f0B", "f06") or f"{int(k, 16):08x}_{int(fmt[1:], 16):02x}_{size}" in have or os.path.exists(os.path.join(HARVEST, os.path.basename(f))):
				os.remove(f)
			else:
				shutil.move(f, HARVEST)
				new += 1
		print(f"{new} new pictures in {HARVEST}")
	else:
		sys.exit(__doc__)


if __name__ == "__main__":
	main()
