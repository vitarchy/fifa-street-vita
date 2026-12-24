#!/usr/bin/env python3
# calls.py -- Saves and reloads only the registers each direct call needs
#
# For the whole program: which registers a function may read before writing them, which ones
# it leaves changed, and how far it moves esp. The profile build checks every call
# (RECOMP_CALL_CHECK, "[CALL]" in the log).
import re

BITS = {'eax': 1, 'ecx': 2, 'edx': 4, 'esp': 8, 'ebx': 0x10, 'esi': 0x20, 'edi': 0x40}
TOP, CONTROL = 0x80, 0x100
ALL = 0x1FF
SPECIAL = re.compile(r'recomp_(?:setjmp_slot|guest_longjmp|fnsave|frstor|fninit|fnstenv|fldenv|fxsave|fxrstor)')
REGISTER = re.compile(r'\b(?:g_)?(eax|ecx|edx|esp|ebx|esi|edi)\b(\s*(?:=(?!=)|\+\+|--|[-+*/|&^]=|<<=|>>=))?')
PARTIAL = re.compile(r'\b(?:SET_\w+)\((eax|ecx|edx|esp|ebx|esi|edi)\b')
POP = re.compile(r'\bPOP32\(esp, (eax|ecx|edx|ebx|esi|edi)\)')
EVENT = re.compile(r'(?P<label>^loc_[0-9A-F]{8}: ;)|\bgoto (?P<goto>loc_[0-9A-F]{8});'
	r'|\bRECOMP_ABI_CALL\(0x[0-9A-F]+u, (?P<call>\w+)\);|(?P<icall>\bRECOMP_I(?:CALL|TAIL)\w*\()'
	r'|\b(?P<tail>sub_[0-9A-F]{8}|xbe_entry_point)\(\);|(?P<ret>\breturn;)')

def writes(s):
	m = 0
	for r in REGISTER.finditer(s):
		if r.group(2):
			m |= BITS[r.group(1)]
	for r in PARTIAL.finditer(s):
		m |= BITS[r.group(1)]
	for r in POP.finditer(s):
		m |= BITS[r.group(1)] | 8
	if 'PUSH32(' in s or 'POP32(' in s:
		m |= 8
	if 'fp_push(' in s or 'fp_pop(' in s or 'g_fp_top = ' in s:
		m |= TOP
	if 'g_fp_control_word = ' in s:
		m |= CONTROL
	return m

# Registers named other than as the plain target of an assignment
def reads(s):
	m = 0
	popped = {r.start(1) for r in POP.finditer(s)}
	for r in REGISTER.finditer(s):
		if r.start(1) not in popped and not (r.group(2) and r.group(2).strip() == '='):
			m |= BITS[r.group(1)]
	return m

class Function:
	def __init__(self, text):
		self.special = bool(SPECIAL.search(text))
		self.vector = bool(re.search(r'\bx?mm[0-7]\b', text))
		self.lines = []
		for l in text.split('\n'):
			code = '' if l.lstrip().startswith('#') or '_fp_value' in l or 'g_fp_top = (g_fp_top' in l and l.rstrip().endswith('\\') else l.split('/*')[0]
			pieces, i = [], 0
			for m in EVENT.finditer(code):
				if m.start() > i:
					pieces.append(('', code[i:m.start()]))
				kind = m.lastgroup
				pieces.append((kind, m.group('goto') or m.group('call') or m.group('tail') or m.group(0)[:12]))
				i = m.end()
			if code[i:].strip():
				pieces.append(('', code[i:]))
			self.lines.append([(k, v, writes(v) if not k else 0, reads(v) if not k else 0) for k, v in pieces])
		self.wrote = self.read = 0
		self.calls = set()
		self.icall = False
		first, defined = True, 0
		self.uses = []		# (callee, registers written for sure before the call)
		for p in self.lines:
			for kind, v, w, r in p:
				# Past the first branch, a write may not have happened
				if kind in ('goto', 'ret') or kind == 'label' and self.wrote | self.read:
					first = False
				elif kind in ('call', 'tail'):
					self.calls.add(v)
					self.uses.append((v, defined))
				elif kind == 'icall':
					self.icall = True
				elif not kind:
					self.read |= r & ~defined
					self.wrote |= w
					if first and not re.search(r'\bif\b', v):
						defined |= w & ~r
		saved = {BITS[x] for x in ('ebx', 'esi', 'edi') if f'PUSH32(esp, {x})' in text and f'POP32(esp, {x})' in text}
		self.keeps = sum(saved)
		# How far esp ends from where it was at the call's own push
		self.pops = {int(x) for x in re.findall(r'\besp \+= (\d+); return;', text)}
		self.plain = len(re.findall(r'\breturn;', text)) == len(re.findall(r'\besp \+= \d+; return;', text)) + len(re.findall(r'\b(?:sub_[0-9A-F]{8}|xbe_entry_point)\(\); return;', text))
		# A helper that moves the stack under its caller (SEH prologue and epilogue, stack probe)
		moves = re.findall(r'\besp = ([^;]+);', text)
		if any(not re.match(r'ebp$|esp & 0xFFFFFFF[08]u$', m) or 'ebp = esp;' not in text for m in moves) or 'MEM32(XBOX_FS_BASE) = ' in text and 'ebp = esp;' not in text and not self.calls:
			self.plain = False
		self.tails = set(re.findall(r'\b(sub_[0-9A-F]{8}|xbe_entry_point)\(\); return;', text))

def analyse(f, effects):
	read, change, vector, pops = {}, {}, {}, {}
	for n, x in f.items():
		read[n] = ALL if x.special or x.icall else x.read | 8
		change[n] = ALL if x.special else (x.wrote & ~x.keeps & ~TOP) | 8 | (7 if x.icall else 0) | (TOP if effects.get(n) != 0 else 0)
		vector[n] = x.vector or x.icall or x.special
		pops[n] = None if x.special or not x.plain or len(x.pops) > 1 else (next(iter(x.pops)) if x.pops else -1)
	callers = {}
	for n, x in f.items():
		for c in x.calls:
			callers.setdefault(c, set()).add(n)
	todo = set(f)
	while todo:
		n = todo.pop()
		x = f[n]
		if x.special:
			continue
		r, w, v, p = read[n], change[n], vector[n], pops[n]
		for c, defined in x.uses:
			r |= read.get(c, ALL) & ~defined
		for c in x.calls:
			w |= change.get(c, 0x10F) & ~x.keeps & ~TOP
			v = v or vector.get(c, True)
		for c in x.tails:
			q = pops.get(c)
			if p is None or q is None:
				p = None
			elif q >= 0:
				p = q if p in (-1, q) else None
		if (r, w, v, p) != (read[n], change[n], vector[n], pops[n]):
			read[n], change[n], vector[n], pops[n] = r, w, v, p
			todo |= callers.get(n, set())
	return f, read, change, vector, pops

# What has changed since the register file last had it, then the calls and returns rewritten
def rewrite(text, x, known):
	f, read, change, vector, pops = known
	labels, d = {}, 0
	def walk(emit):
		nonlocal d
		d, moved, out = 0, False, []
		def reach(l, d):
			nonlocal moved
			if d is not None and labels.get(l, 0) | d != labels.get(l):
				labels[l] = labels.get(l, 0) | d
				moved = True
		lines = text.split('\n') if emit else x.lines
		for i, pieces in enumerate(x.lines):
			repl = []
			# A call or jump behind an "if" may not happen: what was pending before it still is
			branch, before = any(not q[0] and re.search(r'\bif\b', q[1]) for q in pieces), d
			for kind, v, w, r in pieces:
				if kind == 'label':
					reach(v, d)
					d = labels.get(v)
				elif kind == 'goto':
					reach(v, d)
					if not any(re.search(r'\b(?:if|case|default|switch)\b', q[1]) for q in pieces if not q[0]):
						d = None
				elif kind == 'call':
					now = ALL if d is None else d
					m = change.get(v, 0x18F)
					# Also what it may change: when it does not, the old value is what gets reloaded
					s = now & (read.get(v, ALL) | m | 0x188)
					if v in f and pops[v] is not None and pops[v] > 0:
						k = pops[v]
						# Registers the call must leave as they are here
						c = 0x77 & ~m & ~(now & ~s)
						repl.append(f'RECOMP_CALL{"_V" if vector[v] else ""}(sub_VA, {v}, 0x{m & ~8:03X}, 0x{s:03X}, {k}, 0x{c:02X}, 0x{now & ~s & 0x77:02X});')
						# Not reached yet: a later pass gets here through the label
						if d is not None:
							d = now & ~s & ~m
					else:
						repl.append(None)
						if d is not None:
							d = 0
				elif kind in ('icall', 'tail'):
					if d is not None:
						d = 0
				elif kind == 'ret':
					repl.append(ALL if d is None else d)
					if not any(re.search(r'\bif\b', q[1]) for q in pieces if not q[0]):
						d = None
				elif d is not None:
					d |= w
					before = (before or 0) | w
			if branch and any(q[0] in ('call', 'icall', 'tail') for q in pieces):
				d = (d or 0) | (before or 0)
			if emit and repl:
				repl = iter(repl)
				def sub(m):
					if m.group('call'):
						n = next(repl)
						return m.group(0) if n is None else n.replace('sub_VA', re.search(r'0x[0-9A-F]+u', m.group(0)).group(0))
					if m.group('ret'):
						n = next(repl)
						tail = re.search(r'(?:sub_[0-9A-F]{8}|xbe_entry_point)\(\); $', lines[i][:m.start()])
						return m.group(0) if tail else f'{{ RECOMP_SPILL_S(0x{n:03X}); RECOMP_VSPILL(); RETURN_DONE; }}'
					return m.group(0)
				c = lines[i].find('/*')
				c = len(lines[i]) if c < 0 else c
				lines[i] = EVENT.sub(sub, lines[i][:c]) + lines[i][c:]
		if emit:
			return '\n'.join(lines)
		return moved
	for _ in range(100):
		if not walk(False):
			break
	else:
		return text
	return walk(True)
