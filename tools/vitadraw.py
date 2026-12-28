"""vitadraw.py -- Our own drawings of the PS Vita and its buttons, for the pictures that go inside the game's package

Nothing here comes from Sony or from a game: shapes written by hand, and letters in Liberation Sans (OFL). rsvg-convert makes them.
glyph(what) and console() give RGBA pictures; padart.py puts them where the Xbox pad was
"""
import io
import subprocess

from PIL import Image

FACE, RIM = "#141414", "#ffffff"
SYMBOL = {
	"cross": '<path d="M29 29L71 71M71 29L29 71"/>',
	"circle": '<circle cx="50" cy="50" r="23"/>',
	"square": '<path d="M30 30H70V70H30Z"/>',
	"triangle": '<path d="M50 23L75 66H25Z"/>',
}
# The console: 449 x 204, its controls where padlines.py ends the lines of the diagrams
SIZE = (449, 204)
PADS = {"triangle": (407, 48), "circle": (427, 68), "cross": (407, 88), "square": (387, 68)}


def draw(w, h, body, scale):
	svg = f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w * scale}" height="{h * scale}">{body}</svg>'
	return Image.open(io.BytesIO(subprocess.run(["rsvg-convert", "-f", "png"], input=svg.encode(), stdout=subprocess.PIPE, check=True).stdout)).convert("RGBA")


def text(x, y, size, s, extra=""):
	return f'<text x="{x}" y="{y}" font-family="Liberation Sans" font-weight="bold" font-size="{size}" text-anchor="middle" fill="{RIM}" {extra}>{s}</text>'


def glyph(what):
	"""A button, white rim and symbol on black, some 400 pixels high"""
	if what in SYMBOL:
		return draw(100, 100, f'<circle cx="50" cy="50" r="50" fill="{RIM}"/><circle cx="50" cy="50" r="43.5" fill="{FACE}"/>'
			f'<g fill="none" stroke="{RIM}" stroke-width="9.5" stroke-linecap="round" stroke-linejoin="round">{SYMBOL[what]}</g>', 4)
	if what in ("l", "r"):      # the outer corner is round, as on the console
		flip = ' transform="translate(116 0) scale(-1 1)"' if what == "r" else ""
		return draw(116, 100, f'<g{flip}><path d="M48 0H98Q116 0 116 18V82Q116 100 98 100H18Q0 100 0 82V48Q0 0 48 0Z" fill="{RIM}"/>'
			f'<path d="M48 7H97Q109 7 109 19V81Q109 93 97 93H19Q7 93 7 81V48Q7 7 48 7Z" fill="{FACE}"/></g>' + text(59, 77, 76, what.upper()), 4)
	if what in ("lstick", "rstick"):
		return draw(100, 100, f'<circle cx="50" cy="50" r="50" fill="{RIM}"/><circle cx="50" cy="50" r="43.5" fill="{FACE}"/>'
			f'<circle cx="50" cy="50" r="32" fill="none" stroke="{RIM}" stroke-width="4"/>' + text(50, 66, 46, what[0].upper()), 4)
	if what in ("start", "select"):
		w = 230 if what == "start" else 260
		return draw(w, 100, f'<rect width="{w}" height="100" rx="50" fill="{RIM}"/><rect x="7" y="7" width="{w - 14}" height="86" rx="43" fill="{FACE}"/>'
			+ text(w / 2, 69, 54, what.upper(), 'textLength="%d" lengthAdjust="spacingAndGlyphs"' % (w - 56)), 4)
	assert what == "dpad", what
	arm = '<path d="M35 4H65Q70 4 70 9V28L50 47L30 28V9Q30 4 35 4Z"'
	out = "".join(f'<g transform="rotate({a} 50 50)">{arm} fill="{RIM}" stroke="{RIM}" stroke-width="8" stroke-linejoin="round"/></g>' for a in (0, 90, 180, 270))
	return draw(100, 100, '<g transform="translate(50 50) scale(.92) translate(-50 -50)">' + out + "".join(
		f'<g transform="rotate({a} 50 50)">{arm} fill="{FACE}"/><path d="M50 12L59 25H41Z" fill="{RIM}"/></g>' for a in (0, 90, 180, 270)) + "</g>", 4)


def console(scale=4):
	"""The front of the console, a PCH-1000: drawn on its left half and mirrored where both are the same"""
	half = ('<path d="M80 4C59 4 42 11 30 23C46 24 60 23 68 13C72 8 75 4 80 4Z" fill="url(#t)" stroke="#7c7f86" stroke-width=".8"/>'       # L or R
		'<path d="M31 182C43 193 59 198 79 198" fill="none" stroke="#a7abb3" stroke-width="4"/>'      # the ring for the strap
		'<path d="M36 101L41 112H61L58 94Z" fill="#0b0b0c"/><circle cx="42" cy="68" r="33" fill="#0b0b0c" stroke="#2e2f33" stroke-width="1"/>'
		'<circle cx="54" cy="125" r="20.5" fill="#0b0b0c"/><circle cx="54" cy="125" r="17.5" fill="#141416" stroke="#c3c6cc" stroke-width="1.8"/>'
		'<circle cx="54" cy="125" r="12.5" fill="url(#k)" stroke="#050506" stroke-width="1"/>'
		+ "".join(f'<circle cx="{x + y % 2}" cy="{y}" r="1.7" fill="#050506"/>' for x in (12, 19, 26) for y in (124, 131)))
	body = """<defs>
<linearGradient id="b" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#36373b"/><stop offset=".06" stop-color="#1f2022"/><stop offset=".92" stop-color="#1a1b1d"/><stop offset="1" stop-color="#2c2d31"/></linearGradient>
<linearGradient id="t" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#d9dbdf"/><stop offset="1" stop-color="#8f939b"/></linearGradient>
<linearGradient id="s" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#23262c"/><stop offset="1" stop-color="#060607"/></linearGradient>
<radialGradient id="k" cx=".45" cy=".35" r=".7"><stop offset="0" stop-color="#3f4146"/><stop offset="1" stop-color="#101113"/></radialGradient></defs>
<path d="M80 4H369C425 4 447 55 447 102C447 131 439 162 419 181C403 180 389 181 380 191C376 196 373 200 369 200H80C76 200 73 196 69 191C60 181 46 180 30 181C10 162 2 131 2 102C2 55 24 4 80 4Z" fill="url(#b)" stroke="#55575e" stroke-width="1.6"/>
"""
	body += half + f'<g transform="translate({SIZE[0]} 0) scale(-1 1)">{half}</g>'
	body += """<rect x="90" y="19" width="269" height="153" fill="#000"/><rect x="92" y="21" width="265" height="149" fill="url(#s)"/><path d="M254 21H357V170H210Z" fill="#000" fill-opacity=".55"/>
<circle cx="376" cy="35" r="3.4" fill="#0a0a0b" stroke="#4a4c52" stroke-width="1"/>
<g fill="#121214" stroke="#55575e" stroke-width="1.3">"""
	for a in (0, 90, 180, 270):
		body += f'<g transform="rotate({a} 42 68)"><path d="M35.5 43H48.5Q50.5 43 50.5 45V55L42 63.5L33.5 55V45Q33.5 43 35.5 43Z" fill="#232427"/></g>'
	for what, (x, y) in PADS.items():
		body += f'<circle cx="{x}" cy="{y}" r="9.8" fill="#232427"/>'
	body += '<ellipse cx="50" cy="163" rx="14.5" ry="7"/><ellipse cx="386" cy="163" rx="9.5" ry="5"/><ellipse cx="410" cy="163" rx="9.5" ry="5"/></g>'
	for a in (0, 90, 180, 270):
		body += f'<path transform="rotate({a} 42 68)" d="M42 47L45 52H39Z" fill="#d5d7dc"/>'
	for what, (x, y) in PADS.items():
		body += f'<g transform="translate({x - 8.5} {y - 8.5}) scale(.17)" fill="none" stroke="#eef0f3" stroke-width="9" stroke-linejoin="round">{SYMBOL[what]}</g>'
	return draw(*SIZE, body, scale)
