#!/usr/bin/env python3
# tspchk.py <dir>: A4_TELSPREADCHK -- each ring capture a4telN.dat (written a chunk a present) against its twin
# a4tdN.dat (written at once): byte for byte, with the capture index of each
import sys, os, struct
d = sys.argv[1]
for n in range(8):
    a, b = os.path.join(d, 'a4tel%d.dat' % n), os.path.join(d, 'a4td%d.dat' % n)
    if not (os.path.exists(a) and os.path.exists(b)): continue
    x, y = open(a, 'rb').read(), open(b, 'rb').read()
    ca = struct.unpack_from('<I', x, 8)[0] if len(x) >= 12 else -1
    cb = struct.unpack_from('<I', y, 8)[0] if len(y) >= 12 else -1
    diff = sum(1 for i in range(min(len(x), len(y))) if x[i] != y[i])
    first = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), -1)
    print('slot %d: spread %d bytes (cap %d), at once %d bytes (cap %d): %s' % (n, len(x), ca, len(y), cb,
          'IDENTICAL' if diff == 0 and len(x) == len(y) else '%d bytes differ, first at %d' % (diff, first)))
