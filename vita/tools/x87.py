#!/usr/bin/env python3
# x87.py -- Turns the x87 stack of the translated functions into C locals
#
# Depths are relative to the stack top on entry: a push makes slot -1. The depth on
# every line, and what every callee leaves on the stack, is worked out first. The top
# itself is still kept up to date, so a function that hands over a value it does not
# know about (a virtual call's result) needs nothing special.
import re

BAIL = re.compile(r'recomp_(?:setjmp_slot|guest_longjmp|fnsave|frstor|fninit|fnstenv|fldenv|fxsave|fxrstor)|fp_push\((?:isfinite|_c)\b')
TOKEN = re.compile(
	r'(?P<label>^loc_[0-9A-F]{8}: ;)|(?P<goto>\bgoto (?P<to>loc_[0-9A-F]{8});)'
	r'|(?P<push>\bfp_push\()|(?P<pop>\bfp_pop\(\))|(?P<top>\bfp_top\(\))|(?P<st1>\bfp_st1\(\))'
	r'|\bfp_st\((?P<st>\d)\)|\bg_fp_stack\[\(g_fp_top \+ (?P<raw>\d)\) & 7\]'
	r'|(?P<call>\bRECOMP_ABI_CALL\(0x[0-9A-F]+u, (?P<callee>\w+)\);)|(?P<icall>\bRECOMP_(?:ICALL\w*|ITAIL)\()'
	r'|(?P<tail>\b(?P<tailee>sub_[0-9A-F]{8}|xbe_entry_point)\(\);)|(?P<ret>\breturn;)')
WRITE = re.compile(r'\s*=[^=]')

FAST = re.compile(r'fp_|loc_|sub_|return|RECOMP_[AI]|xbe_').search

# __ctrandisp2 (pow, atan2...): takes two values and leaves one, through a table
KNOWN = {'sub_00240CD8': 1}

class Conflict(Exception):
	pass

def merge(a, b):
	if a is None or a == b:
		return b
	if b is None:
		return a
	# ('?', d, call): after a call that may have left a value above depth d
	if isinstance(a, tuple) and isinstance(b, tuple):
		if a[1] == b[1]:
			return min(a, b)
		raise Conflict
	if isinstance(a, tuple):
		a, b = b, a
	if isinstance(b, tuple):
		if a == b[1] - 1:
			return a
		if a == b[1]:
			return b
	raise Conflict

def close(line, start):
	n = 1
	while n:
		n += {'(': 1, ')': -1}.get(line[start], 0)
		start += 1
	return start

class Function:
	def __init__(self, text):
		self.text = text
		self.lines = text.split('\n')
		# Only these matter when working out depths
		self.short = [l.split('/*')[0] for l in self.lines if FAST(l) and not l.lstrip().startswith('#') and '_fp_value' not in l
			and 'g_fp_top = (g_fp_top' not in l and TOKEN.search(l)]
		self.labels = {}
		self.forced, self.unsure = set(), set()
		self.uses = bool(re.search(r'^(?!\s*#)(?!.*_fp_value)(?!.*g_fp_top = \(g_fp_top).*(?:\bfp_|g_fp_)', text, re.M))
		self.dynamic = bool(BAIL.search(text))
		self.callees = set(re.findall(r'\bsub_[0-9A-F]{8}\b', text))

	def slot(self, k, write):
		if not -8 <= k < 8:
			raise Conflict
		self.used.add(k)
		if write:
			self.written.add(k)
		return f'F_{"m" if k < 0 else ""}{abs(k)}'

	def store(self, d):
		d = d[1] if isinstance(d, tuple) else d
		# Known only after a first walk
		return ''.join(f'g_fp_stack[(_ft + {k}) & 7] = F_{"m" if k < 0 else ""}{abs(k)}; ' for k in sorted(self.all_written) if k >= d)

	def load(self, d):
		known = not isinstance(d, tuple)
		low = d if known else d[1] - 1
		s = f' RECOMP_X87_CHECK({d});' if known else ''
		return s + ''.join(f' F_{"m" if k < 0 else ""}{abs(k)} = g_fp_stack[(_ft + {k}) & 7];' for k in sorted(self.all_used) if k >= low)

	def after(self, d, effect):
		d = d[1] if isinstance(d, tuple) else d
		if effect == 'new':
			return None
		return ('?', d, self.call) if effect == '?' else d + effect

	# One pass over the text from the depths known at the labels
	def walk(self, effects, emit):
		d = 0
		out = []
		self.returns = []
		self.changed = False
		self.call = 0
		def reach(label, d):
			if d is None:
				return
			new = merge(self.labels.get(label), d)
			if new != self.labels.get(label):
				self.labels[label] = new
				self.changed = True
		def piece(line, i, end):
			nonlocal d
			s = ''
			while True:
				m = TOKEN.search(line, i, end)
				if not m:
					return s + line[i:end]
				s += line[i:m.start()]
				i = m.end()
				t = m.group(0)
				if m.group('call') or m.group('icall') or m.group('tail'):
					self.call += 1
				if m.group('label'):
					reach(t[:12], d)
					d = self.labels.get(t[:12])
					s += t
				elif d is None and not m.group('push'):
					s += t
				elif m.group('goto'):
					reach(m.group('to'), d)
					if not re.search(r'\bif \(|\bcase\b|\bdefault\b|\bswitch\b', line[:m.start()]):
						d = None
					s += t
				elif m.group('push'):
					e = close(line, i)
					arg = piece(line, i, e - 1)
					if isinstance(d, tuple):
						# Nothing says yet whether the call left a value under this one
						self.unsure.add(d[2])
						d = d[1] - (d[2] in self.forced)
					i = e
					if d is not None:
						d -= 1
						name = self.slot(d, True)
						s += f'({name} = ({arg}), g_fp_top = (g_fp_top + 7u) & 7u)'
					else:
						s += f'fp_push({arg})'
				elif m.group('ret'):
					tail = re.search(r'\b(?:sub_[0-9A-F]{8}|xbe_entry_point)\(\); $', line[:m.start()])
					self.returns.append(d)
					keep = '' if tail or isinstance(d, tuple) else self.store(d)
					s += '{ ' + keep + 'return; }' if keep else t
					if 'if (' not in line[:m.start()]:
						d = None
				elif m.group('call') or m.group('icall') or m.group('tail'):
					e = i
					if m.group('icall'):
						e = close(line, i)
						e = line.index(';', e) + 1
					callee = m.group('callee') or m.group('tailee')
					effect = effects.get(callee, 0) if callee else '?'
					before = self.store(d)
					d = self.after(d, effect)
					s += before + line[m.start():e]
					i = e
					if d is not None and not (m.group('tail') and line[i:].startswith(' return;')):
						s += self.load(d)
				else:
					if isinstance(d, tuple):
						if m.group('pop') or m.group('top') or m.group('st1') or m.group('st') or m.group('raw'):
							d = d[1] - 1
					if m.group('pop'):
						d += 1
						s += t
					else:
						k = 0 if m.group('top') else 1 if m.group('st1') else int(m.group('st') or m.group('raw'))
						s += self.slot(d + k, bool(WRITE.match(line, m.end())))
			return s
		if not emit:
			for line in self.short:
				piece(line, 0, len(line))
			if d is not None:
				self.returns.append(d)
			return
		for line in self.lines:
			if not FAST(line):
				out.append(line)
				continue
			if line.lstrip().startswith('#') or '_fp_value' in line or 'g_fp_top = (g_fp_top' in line:
				out.append(line)
				continue
			c = line.find('/*')
			out.append(piece(line, 0, c if c >= 0 else len(line)) + (line[c:] if c >= 0 else ''))
		if d is not None and not isinstance(d, tuple):
			out.append(self.store(d))
		if d is not None:
			self.returns.append(d)
		return '\n'.join(out)

	def settle(self, effects):
		self.forced, self.unsure = set(), set()
		result = self.attempt(effects)
		# A slot from before the entry is read: one of those calls did leave a value
		if self.unsure and self.used and max(self.used) >= 0:
			for forced in [{c} for c in sorted(self.unsure)] + [set(self.unsure)]:
				self.forced, self.labels = forced, {}
				try:
					new = self.attempt(effects)
				except Conflict:
					continue
				if not self.used or max(self.used) < 0:
					return new
			self.forced, self.labels = set(), {}
			raise Conflict
		return result

	def attempt(self, effects):
		self.used, self.written, self.all_used, self.all_written = set(), set(), set(), set()
		for _ in range(200):
			self.walk(effects, False)
			if not self.changed:
				break
		found = {r if isinstance(r, tuple) else r for r in self.returns if r is not None}
		if not found:
			return 'new'
		if len(found) == 1 and not isinstance(next(iter(found)), tuple):
			return found.pop()
		known = {r for r in found if not isinstance(r, tuple)}
		if known == {-1} and all(r[1] == 0 for r in found if isinstance(r, tuple)):
			return -1
		return '?'

# functions: {name: text}; returns the changed texts and how many were left as they were
def convert(functions):
	f = {n: Function(t) for n, t in functions.items()}
	effects = {n: KNOWN.get(n, 'new') for n in f}
	callers = {}
	for n, x in f.items():
		for c in x.callees:
			callers.setdefault(c, set()).add(n)
	# Callees first
	order, seen = [], set()
	for root in sorted(f):
		stack = [(root, iter(sorted(f[root].callees)))] if root not in seen else []
		seen.add(root)
		while stack:
			n, rest = stack[-1]
			c = next((c for c in rest if c in f and c not in seen), None)
			if c is None:
				order.append(n)
				stack.pop()
			else:
				seen.add(c)
				stack.append((c, iter(sorted(f[c].callees))))
	place = {n: i for i, n in enumerate(order)}
	turns = dict.fromkeys(f, 0)
	todo = set(f)
	while todo:
		again = set()
		for n in sorted(todo, key=place.get):
			x = f[n]
			if n in KNOWN:
				x.dynamic = True
				continue
			x.labels = {}
			turns[n] += 1
			again.discard(n)
			try:
				e = '?' if x.dynamic or turns[n] > 30 else x.settle(effects)
			except Conflict:
				e, x.dynamic = '?', True
			if e != effects[n]:
				effects[n] = e
				again |= {c for c in callers.get(n, ()) if place[c] <= place[n] or c not in todo}
		todo = again
	out, left = {}, []
	for n, x in f.items():
		if not x.uses:
			continue
		if x.dynamic or turns[n] > 30:
			left.append(n)
			continue
		x.labels = {}
		try:
			x.settle(effects)
			# A callee that never returns leaves the text after it unread
			x.all_used, x.all_written = set(x.used), set(x.written)
			text = x.walk(effects, True)
		except Conflict:
			left.append(n)
			continue
		if not x.used:
			continue
		if max(x.used) - min(x.used) > 7:
			left.append(n)
			continue
		names = lambda s: ', '.join(f'F_{"m" if k < 0 else ""}{abs(k)}' + (f' = g_fp_stack[(_ft + {k}) & 7]' if k >= 0 else ' = 0') for k in sorted(s))
		out[n] = (f'\tconst int _ft = g_fp_top; double {names(x.used)};\n', text)
	return out, left, effects
