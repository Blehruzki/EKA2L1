#!/usr/bin/env python3
# abfit.py <phase.txt A> <phase.txt B>: race renders of two runs (frec3.py phase), least squares of dt and phases on
# the scene's corners and objects taken and the build (B = 1): B's effect at the same scene; and by 2,000-corner bins
import sys
import numpy as np
ks = ['dt', 't3d', 'hook', 'comp', 'read', 'd2', 'pres', 'rest', 'draws', 'corners', 'taken']
def rows(fn):
    R = []; seen = set()
    for l in open(fn):
        p = l.split()
        if len(p) < 2 or p[1] != 'seg' or 'BACK' in p or p[0] in seen: continue
        seen.add(p[0])
        try: r = {k: int(p[p.index(k) + 1]) for k in ks if k in p}
        except ValueError: continue
        if r['draws'] >= 60 and r['dt'] < 150: R.append(r)
    return R
A, B = rows(sys.argv[1]), rows(sys.argv[2])
R = [(r, 0.0) for r in A] + [(r, 1.0) for r in B]
X = np.array([[1.0, r['corners'] / 1000.0, r['taken'], b] for r, b in R])
print('renders A %d B %d' % (len(A), len(B)))
for k in ('dt', 't3d', 'comp', 'd2', 'pres', 'rest'):
    y = np.array([r[k] for r, b in R], float); c, *_ = np.linalg.lstsq(X, y, rcond=None)
    e = y - X @ c; s2 = e @ e / (len(y) - 4); se = np.sqrt(np.diag(s2 * np.linalg.inv(X.T @ X)))
    print('%-5s A mean %5.1f B mean %5.1f | B at the same scene %+.2f ms (se %.2f)' % (k, np.mean([r[k] for r in A]), np.mean([r[k] for r in B]), c[3], se[3]))
acc = [0.0, 0]
for lo in range(0, 40000, 2000):
    a = [r['dt'] for r in A if lo <= r['corners'] < lo + 2000]; b = [r['dt'] for r in B if lo <= r['corners'] < lo + 2000]
    w = min(len(a), len(b))
    if w >= 20: acc[0] += w * (np.mean(b) - np.mean(a)); acc[1] += w
print('dt by 2,000-corner bins: B - A %+.2f ms (%d weight)' % (acc[0] / acc[1], acc[1]) if acc[1] else 'no common bins')
