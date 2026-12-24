#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "pillow"]
# ///
"""livearea.py -- The bubble and the LiveArea, from the title screen of the user's own disc

Usage: tools/texturas.py png f_bg_press_w <dir>
       tools/livearea.py <dir>/<the picture>.png profile/vita

Writes icon0.png (128x128), bg.png (840x500) and startup.png (280x158), 256 colours as the console asks.
"""
import sys

import numpy as np
from PIL import Image, ImageChops, ImageEnhance, ImageFilter

src = Image.open(sys.argv[1]).convert("RGB")
out = sys.argv[2]
# The texture holds the picture in 850x449; the rest repeats its edges
pic = src.crop((0, 15, 850, 464))


def save(im, name):
	im.convert("RGB").quantize(256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG).save(f"{out}/{name}", optimize=True)


def logo():
	"""The logo on its own: the cream letters, their blue edge and the paint behind FIFA"""
	box = (166, 44, 438, 154)
	im = src.crop(box)
	a = np.asarray(im).astype(int)
	r, g, b = a[..., 0], a[..., 1], a[..., 2]
	cream = (r > 150) & (g > 145)
	blue = (b > 105) & (b - r > 35)
	near = Image.fromarray((cream * 255).astype("uint8")).filter(ImageFilter.MaxFilter(9))
	keep = cream | (blue & (np.asarray(near) > 0))
	# The paint: the box around FIFA
	paint = np.zeros_like(keep)
	paint[4:46, 60:236] = blue[4:46, 60:236]
	m = Image.fromarray(((keep | paint) * 255).astype("uint8"))
	m = m.filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.MinFilter(3)).filter(ImageFilter.GaussianBlur(0.6))
	im = im.convert("RGBA")
	im.putalpha(m)
	return im


def paste(bg, im, width, cx, cy, shadow):
	"""im at that width, centred, over a soft black copy of itself"""
	im = im.resize((width, round(im.height * width / im.width)), Image.LANCZOS)
	x, y = round(cx - im.width / 2), round(cy - im.height / 2)
	layer = Image.new("L", bg.size)
	layer.paste(im.getchannel("A"), (x, y))
	soft = layer.filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.GaussianBlur(shadow))
	soft = soft.point(lambda v: min(255, int(v * 1.6)))
	bg.paste((4, 10, 18), (0, 0), soft)
	bg.paste(im, (x, y), im)


def shade(im, top, bottom):
	"""Darker from top to bottom"""
	g = np.linspace(top, bottom, im.height)[:, None, None]
	return Image.fromarray((np.asarray(im) * g).clip(0, 255).astype("uint8"))


lg = logo()

# Background: the title screen, its players clear of the start button on the left
bg = pic.resize((round(850 * 500 / 449), 500), Image.LANCZOS)
bg = bg.crop((40, 0, 880, 500)).filter(ImageFilter.UnsharpMask(1.2, 70, 2))
save(bg, "bg.png")

# Start button: the street behind the players, with the logo on it
st = src.crop((120, 160, 370, 301)).resize((280, 158), Image.LANCZOS)
st = ImageEnhance.Color(shade(st, 0.55, 0.8)).enhance(1.2)
paste(st, lg, 250, 140, 80, 5)
save(st, "startup.png")

# Bubble: the player in the middle, with the logo across
ic = src.crop((442, 74, 652, 284)).resize((256, 256), Image.LANCZOS)
ic = ImageEnhance.Contrast(shade(ic, 1.25, 0.55)).enhance(1.1)
paste(ic, lg, 214, 128, 172, 6)
save(ic.resize((128, 128), Image.LANCZOS).filter(ImageFilter.UnsharpMask(0.6, 60, 1)), "icon0.png")
