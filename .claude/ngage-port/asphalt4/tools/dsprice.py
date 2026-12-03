#!/usr/bin/env python3
# dsprice.py <dir> [n]: round 89, r91r -- at each window change in the FRC4 rings (frec3.py phase output phN.txt), the
# mean of n renders before the BACK render against n after (the one after it skipped): dt and each phase, draws, binds
import sys, os
d = sys.argv[1]; n = int(sys.argv[2]) if len(sys.argv) > 2 else 12
mode = {6: 0, 7: 1, 0: 2, 1: 0, 2: 1, 3: 2, 4: 0, 5: 1}   # by capidx order 6,7,0..5 (the files' ab_mode)
keys = ['dt', 't3d', 'hook', 'game3d', 'comp', 'read', 'd2', 'pres', 'rest', 'logic', 'table', 'oflush', 'cflush', 'sdraw', 'bdraw', 'ldraw', 'draws', 'binds', 'corners']
def rows(fn):
    out = []
    for l in open(fn):
        p = l.split()
        if len(p) < 2 or p[1] != 'seg' or 'dt' not in p: continue
        r = {k: int(p[p.index(k) + 1]) for k in keys if k in p}; r['back'] = 'BACK' in p; out.append(r)
    return out
tot = {}
for i in (6, 7, 0, 1, 2, 3, 4, 5):
    R = rows(os.path.join(d, 'ph%d.txt' % i))
    b = [j for j, r in enumerate(R) if r['back']]
    if not b: print('a4tel%d: no BACK' % i); continue
    b = b[0]; A = R[max(0, b - n):b]; B = R[b + 2:b + 2 + n]
    if len(A) < n // 2 or len(B) < n // 2: print('a4tel%d: too few' % i); continue
    m = lambda S, k: sum(r[k] for r in S) / len(S)
    pm = (mode[i] + 2) % 3
    dd = {k: m(B, k) - m(A, k) for k in keys}
    print('a4tel%d %d->%d (%d/%d renders): dt %.1f -> %.1f (%+.1f) | draws %+.0f binds %+.0f corners %+.0f | t3d %+.1f hook %+.1f bdraw %+.1f cflush %+.1f oflush %+.1f sdraw %+.1f read %+.1f comp %+.1f rest %+.1f'
          % (i, pm, mode[i], len(A), len(B), m(A, 'dt'), m(B, 'dt'), dd['dt'], dd['draws'], dd['binds'], dd['corners'], dd['t3d'], dd['hook'], dd['bdraw'], dd['cflush'], dd['oflush'], dd['sdraw'], dd['read'], dd['comp'], dd['rest']))
