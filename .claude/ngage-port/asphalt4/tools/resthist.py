#!/usr/bin/env python3
# resthist.py <phase.txt files...>: race renders (draws >= 60, dt < 150, not a write) of frec3.py phase output, means
# of the render and its phases; 'unnamed' = rest - logic - walk - cars - shins - a26 (FRC4's named blocks of the rest)
import sys
keys = ['dt', 't3d', 'hook', 'comp', 'read', 'd2', 'pres', 'rest', 'logic', 'walk', 'cars', 'shins', 'a26', 'bdraw', 'oflush', 'cflush', 'sdraw', 'draws', 'binds', 'corners']
for fn in sys.argv[1:]:
    R = []; seen = set()
    for l in open(fn):
        p = l.split()
        if len(p) < 2 or p[1] != 'seg' or 'dt' not in p or 'BACK' in p: continue
        if p[0] in seen: continue                     # the same render in two files (rings overlap)
        seen.add(p[0])
        try: r = {k: int(p[p.index(k) + 1]) for k in keys if k in p}
        except ValueError: continue
        if r.get('draws', 0) < 60 or r['dt'] >= 150: continue
        R.append(r)
    if not R: print(fn, 'no race renders'); continue
    m = {k: sum(r.get(k, 0) for r in R) / len(R) for k in keys}
    un = m['rest'] - m['logic'] - m['walk'] - m['cars'] - m['shins'] - m['a26']
    print('%-14s n %5d dt %5.1f | 3D %4.1f (hook %4.1f) comp %4.1f (read %3.1f) 2D %3.1f pres %3.1f rest %4.1f = logic %3.1f walk %3.1f cars %3.1f shins %3.1f a26 %3.1f + unnamed %4.1f | draws %3.0f corners %5.0f'
          % (fn.split('/')[-2][2:], len(R), m['dt'], m['t3d'], m['hook'], m['comp'], m['read'], m['d2'], m['pres'], m['rest'], m['logic'], m['walk'], m['cars'], m['shins'], m['a26'], un, m['draws'], m['corners']))
