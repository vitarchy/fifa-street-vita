#!/usr/bin/env python3
# extract.py -- Takes the translated bodies the test needs out of vita/gen, one C file
#
# Usage: extract.py <output.c>   (functions src/d3d.c replaces come out as old_XXXXXXXX)
import os
import re
import sys

VITA = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'work', 'vita')

# Called by both sides
SHARED = ['00197C70', '00250C50', '002505B0', '00251A60', '00251C50', '00251D70', '00251FA0', '002520E0', '00253B70']

replaced = re.findall(r'^void sub_([0-9A-F]{8})\(void\) \{', open(os.path.join(VITA, 'src', 'd3d.c')).read(), re.M)
found = {}
for name in sorted(os.listdir(os.path.join(VITA, 'gen'))):
	if not name.endswith('.c') or name == 'recomp_dispatch.c':
		continue
	text = open(os.path.join(VITA, 'gen', name)).read()
	for address in replaced + SHARED:
		start = text.find(f'void sub_{address}(void)\n{{\n')
		if start >= 0:
			found[address] = text[text.index('{\n', start) + 2:text.index('\n}\n', start) + 1]
missing = set(replaced + SHARED) - set(found)
if missing:
	sys.exit('not found: ' + ' '.join(missing))

called = set(re.findall(r'\bsub_([0-9A-F]{8})\b', ''.join(found.values())))
out = '#define RECOMP_GENERATED_CODE\n#define RECOMP_NO_REG_CACHE\n#include "recomp_types.h"\n'
out += ''.join(f'void sub_{a}(void);\nvoid old_{a}(void);\n' for a in sorted(called | set(found)))
for address, text in found.items():
	# As postgen.py: nothing here clears the write combine flag the original waits for
	text = text.replace('(uint32_t)(MEM32(eax + 0x100410)) & 0xFFFFFFFFu', '0')
	out += f'\nvoid sub_{address}(void)\n{{\n{text}}}\n'
for address in replaced:
	out = re.sub(rf'\bsub_{address}\b(?!\(void\);)', f'old_{address}', out)
open(sys.argv[1], 'w').write(out)
print(len(replaced), 'functions under test:', ' '.join(replaced))
