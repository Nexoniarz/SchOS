#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Which function of a module an address is in, given where ldlsd loaded it.
#
#   ldls_where.py MODULE.ko LOAD_BASE ADDR...
#
# ldlsd prints "loaded N bytes at BASE" for each module, and the kernel prints
# the rip of a fault in it as "in no file". This lays the module out the way
# ldls/ko.c's ko_plan() does -- allocatable sections in file order, each at its
# own alignment, one block -- and names the symbol under each address.

import subprocess, sys

ko, base = sys.argv[1], int(sys.argv[2], 16)
addrs = [int(a, 16) for a in sys.argv[3:]]

# Sections: readelf -SW, number, name, flags.
secs = []
out = subprocess.run(['readelf', '-SW', ko], capture_output=True, text=True).stdout
for line in out.splitlines():
    line = line.replace('[ ', '[')
    if not line.strip().startswith('['):
        continue
    f = line.split()
    if f[0] == '[Nr]':
        continue
    idx = int(f[0].strip('[]'))
    name = f[1]
    size = int(f[5], 16)
    flags = f[7] if len(f) > 10 else ''
    al = int(f[-1])
    secs.append((idx, name, size, 'A' in flags, al or 1))

off, place = 0, {}
for idx, name, size, alloc, al in secs:
    if not alloc or size == 0:
        continue
    off = (off + al - 1) // al * al
    place[idx] = (base + off, size, name)
    off += size

syms = []
out = subprocess.run(['readelf', '-sW', ko], capture_output=True, text=True).stdout
for line in out.splitlines():
    f = line.split()
    if len(f) < 8 or not f[0].endswith(':') or f[6] in ('UND', 'ABS', 'Ndx'):
        continue
    try:
        ndx = int(f[6])
    except ValueError:
        continue
    if ndx in place and f[3] in ('FUNC', 'OBJECT', 'NOTYPE'):
        syms.append((place[ndx][0] + int(f[1], 16), int(f[2]), f[7], place[ndx][2]))
syms.sort()

for a in addrs:
    best = None
    for s in syms:
        if s[0] <= a and (best is None or s[0] >= best[0]) and s[2] and not s[2].startswith('.L'):
            best = s
    sec = next((n for (b, sz, n) in place.values() if b <= a < b + sz), '?')
    if best:
        print(f'{a:#x}  {best[2]}+{a - best[0]:#x}  ({sec})')
    else:
        print(f'{a:#x}  ?  ({sec})')
