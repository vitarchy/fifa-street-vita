#!/usr/bin/env python3
# The functions whose floats the profile build saw on 4 bytes every time: floats.py <boot.log>...
# Adds to vita/pgo/floats.txt ('!' marks one seen off 4 bytes: it stays out for good); then vita.sh gen
import os, re, sys

path = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'work', 'vita', 'pgo', 'floats.txt')
seen, bad = set(), set()
if os.path.exists(path):
	for l in open(path):
		(bad if l[0] == '!' else seen).add(l.strip().lstrip('!'))
for log in sys.argv[1:]:
	for kind, name in re.findall(r'^\[FLOAT\] (seen|unaligned) (sub_[0-9A-F]{8})\b', open(log, errors='replace').read(), re.M):
		(seen if kind == 'seen' else bad).add(name)
with open(path, 'w') as f:
	f.write(''.join(f'{n}\n' for n in sorted(seen - bad)) + ''.join(f'!{n}\n' for n in sorted(bad)))
print(len(seen - bad), 'functions with every float on 4 bytes,', len(bad), 'left as they are')
