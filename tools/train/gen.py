#!/usr/bin/env python3
# gen.py -- The code the Vita runs, plus what its host replaces, for the desktop training build
#
# Every function the Vita compiles must come out with the same control flow, or its counts are lost.
# Usage: gen.py <folder with postgen.py> <generated folder> <output folder>
import os
import re
import sys

tools, source, target = sys.argv[1:4]
sys.path.insert(0, tools)
sys.argv = ['postgen.py', source, target]
import postgen

postgen.NATIVE = set()
vita_write, vita_spins = postgen.write, postgen.spins

class Plain:
	special = True		# Everything saved and reloaded around calls

# The desktop emulates the interrupt registers' "write a one to clear": the same if, plain write
CLEAR = re.compile(r'if \(!\(MEM32\((\w+) \+ 0x400100\) &= ~(\w+)\)\) MEM32\(\w+ \+ 0x100\) &= ~0x1000u;')
CLEAR_VIDEO = re.compile(r'MEM32\((\w+) \+ 0x600100\) &= ~(\w+); MEM32\(\w+ \+ 0x100\) &= ~0x1000000u;')

def spins(text):
	text = CLEAR.sub(r'if (!(MEM32(\1 + 0x400100) = \2, 0)) (void)0;', vita_spins(text))
	return CLEAR_VIDEO.sub(r'MEM32(\1 + 0x600100) = \2;', text)

def write(name):
	p = list(postgen.parts[name])
	done = vita_write(name)
	with open(os.path.join(postgen.target, name), 'a') as f:
		for i, n in postgen.names(p):
			if n in postgen.HOST:
				f.write(p[i - 1] + postgen.body(p[i], '0', None, Plain, postgen.known) + p[i + 1] + '\n')
	return done

postgen.spins, postgen.write = spins, write
postgen.main()
