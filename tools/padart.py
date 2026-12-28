#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "pillow", "lz4"]
# ///
"""padart.py -- The Vita in place of the Xbox pad: loading screens and button pictures, for the HD pack

Usage: padart.py build           draws them into work/hd/cache (then hd.py pack)
       padart.py own             the same with our own drawings (vitadraw.py), into profile/vita/buttons.pak: it goes inside the game's package,
                                 for those who play without the HD pack. Nothing of the game is in it: the port rebuilds the wall
                                 behind the pad of the loading screens from the player's own disc (gpu_hd_wall)
       padart.py sheet <out.png> [own] how they come out, at the proportions of the screen

The pad is part of the loading screens' picture: it is taken out, the wall behind is filled in and the Vita of EA's own FIFA for it
put in its place, with the ring on the button that screen talks about (screens 6 and 7 are a diagram of every control: their
lines and labels are the game's, moved to the Vita's controls by padlines.py). The game stretches these screens from
640x480 to 960x544, so the drawing is made narrower to look right. Square, Circle, Triangle, L, R and Select are what
input.c maps X, B, Y, the triggers and Back to
"""
import base64
import io
import os
import re
import struct
import subprocess
import sys
import tempfile
import zlib

import lz4.block
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

P = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(P, "tools"))
import hd  # noqa: E402
import padlines  # noqa: E402
import textures  # noqa: E402
import vitadraw  # noqa: E402

SQUEEZE = (960 / 640) / (544 / 480)  # how much wider than tall the screen shows a texel
ART = os.path.join(P, "work", "vitaart")  # vita.png and psexchar.pvf, from tools/vitaart.py
RING = "#f7b24c"
OWN = "own" in sys.argv[1:]
KEEP = 0x00123456  # (in the scoreboard's patch: the game's own texel stays)
# Loading screen -> what it is about
SCREENS = {1: "square", 2: "select", 3: "l", 4: "circle", 5: "rstick", 6: None, 7: None, 8: "lstick", 9: "triangle"}
# Where the console is in EA's picture, and its controls once that part is SCALE times bigger
BOX, SCALE = (3, 20, 449, 204), 2.5
AT = {"lstick": (136, 309), "rstick": (984, 309), "triangle": (1015, 125), "circle": (1066, 174), "cross": (1015, 221), "square": (963, 174),
	"select": (966, 410), "l": (132, 30), "r": (990, 30)}
WIDE = ("l", "r", "lstick", "rstick", "select", "start", "left", "right")  # (not round)
GLYPH = {"triangle": "$", "circle": "%", "cross": "&", "square": "'", "l": "0", "r": "1", "lstick": "2", "rstick": "3", "select": "4", "start": "5",
	"left": ".", "right": "/"}
# The menus' pictures of the pad: (screen, picture) -> what is in it
MENU = {("f_GAME_i_0100", 19): "photo", ("f_GAME_i_0100", 22): "glow", ("f_GAME_i_0100", 25): "shape", ("f_CT_i_0150", 7): "photo",
	("f_CT_i_0150", 4): "yellow", ("f_CT_i_0150", 1): "shape"}
# The list of controls (options and pause): round with a letter are the sticks, square with one the triggers (the letter of each
# language); the small round ones with an arrow are Back and Start, which input.c gives to Select and Start
MENU.update({("f_OPTIONS_i_0500", k): "lstick" for k in (25, 27, 29, 31, 33)})
MENU.update({("f_OPTIONS_i_0500", k): "rstick" for k in (36, 38, 40)})
MENU.update({("f_OPTIONS_i_0500", k): v for k, v in {45: "square", 46: "triangle", 47: "circle", 48: "cross", 8: "cross", 68: "dpad", 43: "select", 44: "start"}.items()})
MENU.update({("f_OPTIONS_i_0500", k): "l" for k in (50, 52, 54, 56, 58)})
MENU.update({("f_OPTIONS_i_0500", k): "r" for k in (61, 63, 65)})
MENU.update({("f_OPTIONS_i_0500", 20): "big", ("f_OPTIONS_i_0500", 23): "big", ("f_INGAME_i_1500", 19): "big", ("f_INGAME_i_1500", 52): "r", ("f_INGAME_i_1500", 6): "cross"})
MENU.update({("f_INGAME_i_1500", k): "lstick" for k in (72, 74, 76, 78)})
MENU.update({("f_INGAME_i_1500", k): "rstick" for k in (83, 85)})


# The buttons of the scoreboard's sheet: centre and half the side of what goes away (S, V, I, L, G: the left trigger in each language)
BOARD = [("square", 436, 155, 13), ("circle", 461, 133, 10), ("l", 485, 89, 10), ("l", 485, 110, 10), ("l", 477, 157, 10), ("l", 477, 178, 10), ("l", 431, 177, 9)]


def vita(mark):
	"""EA's picture of the console (its FIFA for the Vita), with the control the screen talks about picked out"""
	if OWN:
		f = io.BytesIO()
		vitadraw.console().save(f, "png")
		png, (x, y), (w, h) = base64.b64encode(f.getvalue()).decode(), (0, 0), vitadraw.SIZE
	else:
		png, (x, y), (w, h) = base64.b64encode(open(os.path.join(ART, "vita.png"), "rb").read()).decode(), BOX[:2], (512, 256)
	o = ['<defs><filter id="g" x="-30%" y="-40%" width="160%" height="180%"><feGaussianBlur stdDeviation="13"/></filter>'
		'<filter id="w" x="-10%" y="-20%" width="120%" height="140%"><feGaussianBlur in="SourceAlpha" stdDeviation="9"/>'
		'<feColorMatrix values="0 0 0 0 1  0 0 0 0 1  0 0 0 0 1  0 0 0 1.8 0"/></filter>'
		f'<image id="v" x="{-x * SCALE}" y="{-y * SCALE}" width="{w * SCALE}" height="{h * SCALE}" preserveAspectRatio="none" href="data:image/png;base64,{png}"/></defs>'
		'<use href="#v" filter="url(#w)"/><use href="#v"/>']
	if mark in ("l", "r"):
		x, y = AT[mark]
		o.append(f'<ellipse cx="{x}" cy="{y}" rx="82" ry="40" fill="none" stroke="{RING}" stroke-width="12"/>')
	elif mark:
		x, y = AT[mark]
		rx, ry = (33, 25) if mark == "select" else (58, 58) if "stick" in mark else (31, 31)
		o.append(f'<ellipse cx="{x}" cy="{y}" rx="{rx}" ry="{ry}" fill="none" stroke="{RING}" stroke-width="10"/>')
		if "stick" in mark:
			for k in range(8):
				o.append(f'<path d="M-15 -70L0 -95L15 -70Z" transform="translate({x} {y}) rotate({45 * k})" fill="{RING}" stroke="#1a1200" stroke-width="3" stroke-linejoin="round"/>')
	return "".join(o)


def glyph(what, w, h):
	"""One of the buttons in the console's own font (psexchar.pvf), black on white as EA's games for it have them, to fit w x h"""
	if OWN:
		im = vitadraw.glyph(what)
		k = min(w / im.width, h / im.height)
		return im.resize((max(1, round(im.width * k)), max(1, round(im.height * k))), Image.LANCZOS)
	if what == "dpad":
		im = Image.open(os.path.join(ART, "dpad_2.png")).convert("RGBA")
		k = min(w / im.width, h / im.height)
		return im.resize((round(im.width * k), round(im.height * k)), Image.LANCZOS)
	f = ImageFont.truetype(os.path.join(ART, "psexchar.pvf"), 256)
	x0, y0, x1, y1 = f.getbbox(GLYPH[what])
	rim = 13
	ink = Image.new("L", (x1 - x0 + 2 * rim + 8, y1 - y0 + 2 * rim + 8))
	ImageDraw.Draw(ink).text((rim + 4 - x0, rim + 4 - y0), GLYPH[what], font=f, fill=255)
	out = ink.point(lambda v: 255 if v > 127 else 0)
	ImageDraw.floodfill(out, (0, 0), 128)
	out = out.point(lambda v: 0 if v == 128 else 255)     # the symbol's holes with it
	back = out.filter(ImageFilter.GaussianBlur(rim)).point(lambda v: min(255, max(0, (v - 20) * 12))) if what in WIDE else Image.new("L", ink.size)
	if what not in WIDE:
		ImageDraw.Draw(back).ellipse((3, 3, ink.width - 4, ink.height - 4), fill=255)
	im = Image.merge("RGBA", [ink.point(lambda v: 255 - v * 235 // 255)] * 3 + [back])
	if what in ("l", "r"):     # (less of the straight sides: the letter is a third bigger in the same room)
		a = np.array(im)
		row = np.array(ink)[im.height // 3:2 * im.height // 3]
		cap = im.height // 2 + 4
		letter = cap + np.nonzero((row[:, cap:-cap] < 128).any(0))[0]
		keep = np.ones(im.width, bool)
		keep[cap:max(cap, letter.min() - 4)] = keep[min(im.width - cap, letter.max() + 5):im.width - cap] = False
		im = Image.fromarray(a[:, keep])
	k = min(w / im.width, h / im.height)
	return im.resize((max(1, round(im.width * k)), max(1, round(im.height * k))), Image.LANCZOS)


def render(inside, w, h):
	svg = f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}">{inside}</svg>'
	png = subprocess.run(["rsvg-convert", "-f", "png"], input=svg.encode(), capture_output=True, check=True).stdout
	return Image.open(io.BytesIO(png)).convert("RGBA")


def fill(a, mask, grain):
	"""What the pad covered: colours carried in from round the hole, coarse to fine, with the wall's grain from <grain>"""
	h, w = mask.shape
	big = np.array(Image.fromarray(a).convert("RGB"), np.float32)
	levels = [(big * ~mask[..., None], (~mask).astype(np.float32))]
	while min(levels[-1][1].shape) > 4:
		c, m = levels[-1]
		c, m = (np.pad(v, ((0, v.shape[0] & 1), (0, v.shape[1] & 1)) + ((0, 0),) * (v.ndim - 2)) for v in (c, m))
		s = m[::2, ::2] + m[1::2, ::2] + m[::2, 1::2] + m[1::2, 1::2]
		k = c[::2, ::2] + c[1::2, ::2] + c[::2, 1::2] + c[1::2, 1::2]
		levels.append((k / np.maximum(s, 1e-6)[..., None] * (s > 0)[..., None], (s > 0).astype(np.float32)))
	out = levels[-1][0]
	for c, m in reversed(levels[:-1]):
		up = np.dstack([np.array(Image.fromarray(out[..., i]).resize((m.shape[1], m.shape[0]), Image.BICUBIC)) for i in range(3)])
		out = np.where(m[..., None] > 0, c, up)
	x, y, gw, gh = grain
	g = big[y:y + gh, x:x + gw]
	soft = np.array(Image.fromarray(g.astype(np.uint8)).resize((max(gw // 14, 2), max(gh // 14, 2)), Image.BOX).resize((gw, gh), Image.BICUBIC), np.float32)
	d = g - soft
	d = np.concatenate([d, d[::-1]], 0)
	d = np.concatenate([d, d[:, ::-1]], 1)
	d = np.tile(d, (h // d.shape[0] + 1, w // d.shape[1] + 1, 1))[:h, :w]
	return np.clip(np.where(mask[..., None], out + d, big), 0, 255).astype(np.uint8)


def loading(a, n):
	"""One loading screen at twice its size: 640x480 of a 1024x512 picture are seen"""
	a = a[..., :3].copy()
	mask = np.zeros(a.shape[:2], bool)
	if n in (6, 7):
		# (one picture for the two screens, and one key in the pack; the game's lines are aimed at this console by padlines.py)
		mask[124:340, 182:452] = True
		a = fill(a, mask, (150, 40, 180, 80))
		cx, cy, width = padlines.CONSOLE
	else:
		# The picture's frame, under the right grip: it goes straight down
		a[90:256, 281:291] = a[258:275, 281:291].mean(axis=0, keepdims=True)
		a[90:256, 291:304] = a[90:256, 304:317][:, ::-1]
		mask[86:262, 88:281] = True
		a = fill(a, mask, (92, 262, 150, 50))
		cx, cy, width = 198, 170, 206
	with tempfile.TemporaryDirectory() as tmp:
		x4 = hd.enlarge({"a": np.pad(a, ((hd.PAD, hd.PAD), (hd.PAD, hd.PAD), (0, 0)), "edge")}, hd.KINDS["stadiums"][1], tmp)
	big = Image.fromarray(hd.fit(x4.get("a"), a, (2048, 1024), "colour")[0]).convert("RGBA")
	s = 2 * width / 1123
	art = f'<g transform="translate({2 * cx} {2 * cy}) scale({s} {s * SQUEEZE}) translate(-561 -255)">{vita(SCREENS[n])}</g>'
	return Image.alpha_composite(big, render(art, 2048, 1024)).convert("RGBA")


def wall(n):
	"""For the small pack, what the port needs to do the same as loading() with the picture in its memory: where the pad was, the piece
	of wall the grain comes from, and the console, at the game's own size"""
	diagram = n in (6, 7)
	cx, cy, width = padlines.CONSOLE if diagram else (198, 170, 206)
	s = 4 * width / 1123
	art = render(f'<g transform="translate({4 * cx} {4 * cy}) scale({s} {s * SQUEEZE}) translate(-561 -255)">{vita(SCREENS[n])}</g>', 4096, 2048)
	a = np.array(art, np.float32)
	a[..., :3] *= a[..., 3:] / 255
	a = a.reshape(512, 4, 1024, 4, 4).mean((1, 3))
	a[..., :3] *= 255 / np.maximum(a[..., 3:], 1e-3)
	a = np.clip(a + .5, 0, 255).astype(np.uint8)
	x0, y0, x1, y1 = (158, 124, 452, 340) if diagram else (88, 86, 281, 262)
	gx, gy, gw, gh = (150, 40, 180, 80) if diagram else (92, 262, 150, 50)
	out = a[..., 3].copy()
	out[y0:y1, x0:x1 if diagram else 304] = 0
	assert out.max() <= 8, n      # (nothing of the console is cut)
	return struct.pack("<14h", x0, y0, x1, y1, gx, gy, gw, gh, not diagram, x0, y0, (x1 if diagram else 304) - x0, y1 - y0, 0) + a[y0:y1, x0:x1 if diagram else 304].tobytes()


def button(a, what):
	"""A button's picture, twice its size and where the game has it"""
	h, w = a.shape[:2]
	ys, xs = np.nonzero(a[..., 3] > 100)
	x0, x1, y0, y1 = 2 * xs.min(), 2 * xs.max() + 2, 2 * ys.min(), 2 * ys.max() + 2
	# (wider than tall, those three; none past the picture's edge)
	g = glyph(what, min((x1 - x0) * (1.25 if what in WIDE else 1), x0 + x1, 4 * w - x0 - x1), y1 - y0)
	out = Image.new("RGBA", (2 * w, 2 * h))
	out.paste(g, (max(0, round((x0 + x1 - g.width) / 2)), max(0, round((y0 + y1 - g.height) / 2))))
	return out


def console(a, kind):
	"""The small pads of the menus, at twice their size: its photo, its dark shape or the glow round it"""
	h, w = a.shape[:2]
	cx, cy, wide = {"photo": (36.5, 28, 72), "shape": (149, 102, 226), "glow": (59.5, 43.5, 74), "yellow": (46, 36, 74), "big": (69, 58, 124)}[kind]
	v = vitadraw.console() if OWN else Image.open(os.path.join(ART, "vita.png")).convert("RGBA").crop((BOX[0], BOX[1], BOX[0] + BOX[2], BOX[1] + BOX[3]))
	v = v.resize((2 * wide, round(2 * wide * BOX[3] / BOX[2])), Image.LANCZOS)
	at = (round(2 * cx - v.width / 2), round(2 * cy - v.height / 2))
	full = Image.new("RGBA", (2 * w, 2 * h))
	full.paste(v, at)
	if kind == "photo":
		return full
	m = full.getchannel("A")
	soft = m.filter(ImageFilter.MaxFilter(13)).filter(ImageFilter.GaussianBlur(4))
	if kind == "big":
		out = Image.merge("RGBA", [Image.new("L", m.size, 255)] * 3 + [soft])
		return Image.alpha_composite(out, full)
	if kind == "shape":
		return Image.merge("RGBA", [Image.new("L", m.size, 1)] * 3 + [m.point(lambda x: x * int(a[102, 149, 3]) // 255)])
	inside = int(a[int(cy), int(cx), 3])
	c = [int(x) for x in (a[..., :3][a[..., 3] > .8 * a[..., 3].max()]).mean(axis=0)]
	s, mm = np.array(soft, np.float32) / 255, np.array(m, np.float32) / 255
	al = np.maximum(s * (1 - mm) * int(a[..., 3].max()), mm * inside)
	return Image.merge("RGBA", [Image.new("L", m.size, x) for x in c] + [Image.fromarray(al.astype(np.uint8))])


def pictures():
	"""(texture, new picture)"""
	for t in textures.textures():
		m = re.search(r"f_LOADING_i_000(\d)\.xsh/(\d+)$", t.path)
		if m:
			n, k = int(m[1]), int(m[2])
			if k == 1 and t.w == 1024:
				yield t, wall(n) if OWN and sys.argv[1] == "own" else loading(hd.disc_rgba(t), n)
			elif t.h == 64 and t.w <= 128 and SCREENS[n] and "stick" not in SCREENS[n]:
				yield t, button(hd.disc_rgba(t), SCREENS[n])      # (256x64 is the game's logo)
			continue
		m = re.search(r"xbox_(A|B|X|Y|L1|R1)\.xsh/\d+$", t.path)
		if m:
			yield t, button(hd.disc_rgba(t), {"A": "cross", "B": "circle", "X": "square", "Y": "triangle", "L1": "l", "R1": "r"}[m[1]])
			continue
		m = re.search(r"(f_\w+)\.xsh/(\d+)$", t.path)
		kind = MENU.get((m[1], int(m[2]))) if m else None
		if kind in GLYPH or kind == "dpad":
			yield t, button(hd.disc_rgba(t), kind)
		elif kind:
			yield t, console(hd.disc_rgba(t), kind)


def save(im, name, tmp, folder=None):
	png, dds = os.path.join(tmp, "t.png"), os.path.join(tmp, "t.dds")
	im.save(png)
	subprocess.run([hd.DDS, png, dds], check=True, stdout=subprocess.DEVNULL)
	d = open(dds, "rb").read()
	fmt = 0x0C if d[84:88] == b"DXT1" else 0x0F
	amin = 255 if fmt == 0x0C else max(0, int(np.array(im)[..., 3].min()) - 24)
	with open(os.path.join(folder or hd.CACHE, name), "wb") as f:
		f.write(struct.pack("<2I2H4B", len(d) - 128, 0, im.width, im.height, fmt, 1, amin, 1) + zlib.compress(d[128:], 9))
	return os.path.join(folder or hd.CACHE, name)


def board(tmp):
	"""The scoreboard: the sheet the game puts together for each match, without its two flags, and every flag (name, picture).
	The port joins them (gpu_hd_board). Format 0x86 in the pack: not one of the chip's"""
	key, sheet, flags = hd.key_function(), None, {}
	for t in textures.textures():
		if t.path.endswith("hudart.xsh/c_ab"):
			sheet = hd.disc_rgba(t, True)
		elif "hudflags.xsh/" in t.path and t.w == 64 and t.h == 64:
			a = hd.disc_rgba(t, True)
			# (the game leaves its colours multiplied by their alpha: only the solid texels tell which flag it is)
			solid = np.ascontiguousarray(np.where(a[:, :, 3:] == 255, a[:, :, [2, 1, 0, 3]], 0).astype(np.uint8))
			flags[f"{key(solid.tobytes(), 4096, 2166136261):08x}_86_64x64"] = a
	mem = np.zeros((512 * 512, 4), np.uint8)
	mem[hd.swizzle_map(512, 512).ravel()] = sheet[:, :, [2, 1, 0, 3]].reshape(-1, 4)
	name = f"{key(mem.tobytes(), 512 * 256, 2166136261):08x}_86_512x512"
	out = {}
	todo = {name: sheet, **flags}
	while todo:
		part = {n: todo.pop(n) for n in list(todo)[:40]}
		pad = {n: np.pad(hd.bleed(a), ((hd.PAD, hd.PAD), (hd.PAD, hd.PAD), (0, 0)), "edge") for n, a in part.items()}
		colour = hd.enlarge(pad, hd.KINDS["stadiums"][1], tmp)
		alpha = hd.enlarge({n: np.pad(np.repeat(a[:, :, 3:], 3, axis=2), ((hd.PAD, hd.PAD), (hd.PAD, hd.PAD), (0, 0)), "edge") for n, a in part.items()}, hd.MODEL_ALPHA, tmp)
		for n, a in part.items():
			size = (2 * a.shape[1], 2 * a.shape[0])
			out[n] = Image.fromarray(np.dstack([hd.fit(colour.get(n), hd.bleed(a), size, "colour")[0], hd.fit(alpha.get(n), a[:, :, 3], size, "alpha")[0]]))
	for n in flags:
		a = np.array(out[n]).astype(np.uint16)
		a[:, :, :3] = a[:, :, :3] * a[:, :, 3:] // 255
		out[n] = Image.fromarray(a.astype(np.uint8))
	for what, cx, cy, half in BOARD:
		out[name].paste((255, 255, 255, 0), (2 * (cx - half), 2 * (cy - half), 2 * (cx + half), 2 * (cy + half)))
		g = glyph(what, 40, 40)
		out[name].paste(g, (2 * cx - g.width // 2, 2 * cy - g.height // 2))
	return out.items()


def patch():
	"""The scoreboard's sheet is EA's, so only our buttons are kept, at the game's own size, and where they go: the port puts them on
	the sheet it has in memory (gpu_hd_sheet). (its key, texels of the top half in the chip's order)"""
	sheet = next(hd.disc_rgba(t, True) for t in textures.textures() if t.path.endswith("hudart.xsh/c_ab"))
	order = hd.swizzle_map(512, 512)
	mem = np.zeros((512 * 512, 4), np.uint8)
	mem[order.ravel()] = sheet[:, :, [2, 1, 0, 3]].reshape(-1, 4)
	im, gone = Image.new("RGBA", (512, 512)), np.zeros((512, 512), bool)
	for what, cx, cy, half in BOARD:
		gone[cy - half:cy + half, cx - half:cx + half] = True
		g = glyph(what, 20, 20)
		im.alpha_composite(g, (cx - g.width // 2, cy - g.height // 2))
	a = np.array(im).astype(np.uint32)
	a[a[..., 3] == 0] = (255, 255, 255, 0)
	texel = np.where(gone | (a[..., 3] > 0), a[..., 3] << 24 | a[..., 0] << 16 | a[..., 1] << 8 | a[..., 2], KEEP)
	out = np.zeros(512 * 512, np.uint32)
	out[order.ravel()] = texel.ravel()
	return hd.key_function()(mem.tobytes(), 512 * 256, 2166136261), out[:512 * 256].astype("<u4").tobytes()


def own(path):
	"""The small pack: the same format as hd.pak (hd.py: pack)"""
	key, rows = hd.key_function(), {}
	with tempfile.TemporaryDirectory() as tmp:
		for t, im in pictures():
			k = key(t.data, t.size0 // 4, 2166136261)
			if t.pal:
				k = key(t.pal, 256, k)
			dims = t.nv << 24 | t.w << 12 | t.h
			if isinstance(im, bytes):
				rows[k, dims] = im, 0, 0, 0x07, 1, 0
				continue
			d = open(save(im, "t.pad", tmp, tmp), "rb").read()
			_, _, w, h, fmt, levels, amin, _ = struct.unpack("<2I2H4B", d[:16])
			rows[k, dims] = zlib.decompress(d[16:]), w, h, fmt, levels, amin
	k, texels = patch()
	rows[k, 0x86 << 24 | 512 << 12 | 512] = texels, 512, 256, 0x06, 1, 0
	off, index, data = 16 + 28 * len(rows), b"", b""
	for (k, dims), (raw, w, h, fmt, levels, amin) in sorted(rows.items()):
		z = lz4.block.compress(raw, mode="high_compression", compression=12, store_size=False)
		index += struct.pack("<5I2H4B", k, dims, off + len(data), len(z), len(raw), w, h, fmt, levels, amin, 3)
		data += z
	with open(path, "wb") as f:
		f.write(b"FSHD" + struct.pack("<3I", 1, len(rows), 0) + index + data)
	print(f"{len(rows)} pictures, {os.path.getsize(path) >> 10} KB: {path}")


def main():
	if sys.argv[1:2] == ["sheet"]:
		shots = [(t, im) for t, im in pictures() if "fe.viv" in t.path and not (t.w == 1024 and im.width < 2048)]
		big = [im.crop((0, 0, 1280, 960)).resize((960, 544), Image.LANCZOS) for t, im in shots if t.w == 1024]
		small = [im for t, im in shots if t.w < 1024]
		out = Image.new("RGBA", (2 * 960, (len(big) + 1) // 2 * 544 + 150 * ((len(small) + 13) // 14)), "#666")
		for k, im in enumerate(big):
			out.paste(im, (k % 2 * 960, k // 2 * 544))
		for k, im in enumerate(small):
			im.thumbnail((134, 134))
			out.alpha_composite(im, (k % 14 * 136, (len(big) + 1) // 2 * 544 + k // 14 * 150))
		out.convert("RGB").save(sys.argv[2])
		return
	if sys.argv[1:2] == ["own"]:
		return own(os.path.join(P, "profile", "vita", "buttons.pak"))
	if sys.argv[1:2] != ["build"]:
		sys.exit(__doc__)
	key, done = hd.key_function(), 0
	with tempfile.TemporaryDirectory() as tmp:
		for t, im in pictures():
			p = hd.Pic()
			p.key, p.nv, p.w, p.h = key(t.data, t.size0 // 4, 2166136261), t.nv, t.w, t.h
			if t.pal:
				p.key = key(t.pal, 256, p.key)
			save(im, p.name() + ".pad", tmp)
			done += 1
		for name, im in board(tmp):
			save(im, name + ".part", tmp)
			done += 1
	print(f"{done} pictures of the Vita in {hd.CACHE}")


if __name__ == "__main__":
	main()
