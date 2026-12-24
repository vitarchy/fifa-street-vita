#!/usr/bin/env python3
# spanish.py -- Turns our Spanish texts (vita/text/spanish-*.txt, one line for each text of the game,
# in the order of FEENG.LOC and MCENG.LOC) into vita/src/spanish.h. Nothing of the game goes in: the
# port puts them in the user's own English files (src/language.c)
import os
here = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'work', 'vita')
with open(os.path.join(here, 'src', 'spanish.h'), 'w', encoding='utf-8') as out:
	out.write('// Written by tools/spanish.py from text/spanish-*.txt\n')
	for name in ('fe', 'mc'):
		lines = open(os.path.join(here, 'text', f'spanish-{name}.txt'), encoding='utf-8').read().split('\n')[:-1]
		out.write(f'#define SPANISH_{name.upper()}_COUNT {len(lines)}\nstatic const char spanish_{name}[] =\n')
		out.writelines('\t"' + line.replace('\\', '\\\\').replace('"', '\\"') + '\\0"\n' for line in lines)
		out.write('\t;\n')
