#!/usr/bin/env python3
# Takes the translated bodies the test needs. Those native.c replaces are named orig_XXXXXXXX,
# and call each other by that name. Usage: extract.py <generated folder> <native.c>
import glob
import re
import sys

# Also run as they are, by both sides
SHARED = {'001B1350', '001B2BF0', '001B2D40', '00197C70'}
# Only the translated side needs them: native.c does their work itself
INNER = {'00014E90', '00014F80', '00015A90', '0018CCE0', '0025CE10', '0025CE50', '0025CEB0', '0025CF00', '001A0140', '001A0740', '001A0770', '0019F670', '0019F680', '0019F690', '0019F820', '0023D932', '0023DA58', '00166970',
	'0024668C', '0024680A', '00246A58', '00245E61'}

replaced = set(re.findall(r'^void sub_([0-9A-F]{8})\(void\) \{', open(sys.argv[2]).read(), re.M))
wanted = replaced | SHARED | INNER
body = {}
for name in sorted(glob.glob(sys.argv[1] + '/recomp_00*.c')):
	for m in re.finditer(r'^void sub_([0-9A-F]{8})\(void\)\n\{\n.*?^\}\n', open(name).read(), re.M | re.S):
		if m[1] in wanted:
			body[m[1]] = m[0]
missing = wanted - set(body)
if missing:
	sys.exit('not found: ' + ' '.join(sorted(missing)))
print('#define RECOMP_GENERATED_CODE\n#include "recomp_types.h"\n#include <math.h>')
text = '\n'.join(body[n] for n in sorted(body))
text = re.sub(r'\bsub_([0-9A-F]{8})\b', lambda m: ('orig_' if m[1] in replaced | INNER else 'sub_') + m[1], text)
for n in sorted(set(re.findall(r'\b(?:sub|orig)_[0-9A-F]{8}\b', text))):
	print(f'void {n}(void);')
print(text)
