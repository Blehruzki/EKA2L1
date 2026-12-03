#!/usr/bin/env python3
# dsfit.py <dir>: round 89, r91r -- every race render of the eight FRC4 rings (phN.txt), its mode by its signature
# (binds/draws: mode 0 ~0.8, mode 1 ~0.45 -- the draws doubled, mode 2 ~1.4 -- two bind calls a split), checked
# against the file's mode after BACK; least squares of our GL phases and of the whole render on the scene's corners,
# objects taken and the mode: the mode terms are what the splits and the binds cost at the same scene
import sys, os
import numpy as np
d = sys.argv[1]
fmode = {6: 0, 7: 1, 0: 2, 1: 0, 2: 1, 3: 2, 4: 0, 5: 1}
keys = ['dt', 't3d', 'hook', 'game3d', 'comp', 'read', 'd2', 'pres', 'rest', 'table', 'oflush', 'cflush', 'sdraw', 'bdraw', 'ldraw', 'draws', 'binds', 'corners', 'taken']
R = []; agree = [0, 0]
for i in (6, 7, 0, 1, 2, 3, 4, 5):
    rows = []
    for l in open(os.path.join(d, 'ph%d.txt' % i)):
        p = l.split()
        if len(p) < 2 or p[1] != 'seg' or 'dt' not in p: continue
        r = {k: int(p[p.index(k) + 1]) for k in keys if k in p}; r['back'] = 'BACK' in p; r['f'] = i; rows.append(r)
    b = [j for j, r in enumerate(rows) if r['back']]
    for j, r in enumerate(rows):
        if r['back'] or r['draws'] < 60 or r['dt'] >= 150: continue     # a write, a menu, a stall
        q = r['binds'] / r['draws']
        r['m'] = 1 if q < 0.6 else 0 if q < 1.1 else 2
        if b and j > b[0] + 1: agree[r['m'] == fmode[i]] += 1
        R.append(r)
print('race renders %d; after BACK, signature = the file\'s mode: %d of %d' % (len(R), agree[1], sum(agree)))
for m in range(3):
    S = [r for r in R if r['m'] == m]
    if S: print('mode %d: %4d renders, draws %.0f binds %.0f corners %.0f taken %.1f | dt %.2f gl %.2f read %.2f' % (m, len(S),
        *[np.mean([r[k] for r in S]) for k in ('draws', 'binds', 'corners', 'taken', 'dt')], np.mean([r['hook'] + r['bdraw'] + r['cflush'] + r['oflush'] + r['sdraw'] + r['ldraw'] for r in S]), np.mean([r['read'] for r in S])))
X = np.array([[1.0, r['corners'] / 1000.0, r['taken'], 1.0 if r['m'] == 1 else 0.0, 1.0 if r['m'] == 2 else 0.0] for r in R])
for name, y in (('gl (hook+bdraw+cflush+oflush+sdraw+ldraw)', [r['hook'] + r['bdraw'] + r['cflush'] + r['oflush'] + r['sdraw'] + r['ldraw'] for r in R]),
                ('t3d', [r['t3d'] for r in R]), ('read', [r['read'] for r in R]), ('dt', [r['dt'] for r in R])):
    y = np.array(y, float); c, res, *_ = np.linalg.lstsq(X, y, rcond=None)
    e = y - X @ c; s2 = e @ e / (len(y) - X.shape[1]); se = np.sqrt(np.diag(s2 * np.linalg.inv(X.T @ X)))
    print('%-42s ms = %.2f + %.3f/1k corners + %.3f/object | mode 1 %+.2f (se %.2f)  mode 2 %+.2f (se %.2f)' % (name, c[0], c[1], c[2], c[3], se[3], c[4], se[4]))
