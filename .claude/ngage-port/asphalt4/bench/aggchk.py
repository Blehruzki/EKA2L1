# aggchk.py <dir...>: every check's counters from a run's captures (a4tel*.dat / a4mark*.dat), each from the capture
# where its count of calls is largest: the aggregate block's checks (0x421600-0x421700) by their magic words, and the
# painter check's TIM2 [50..53]. One reader for the battery's ck builds (round 89's per-check readers were lost).
import sys, os, glob, struct
CHECKS = [  # magic, words, label, field names (word 1 on)
    ('CRC1', 8, 'crack fill', 'rows, rows with a crack bit, words with one, hashes differing, pixel counts differing, ., one-row pixels'),
    ('GBC1', 5, 'item box', 'calls, 32-bit path, calls differing, fields differing'),
    ('LSC1', 8, 'list iterator', 'calls, results differing, indices differing, nodes, longest list'),
    ('MMC1', 6, 'minimap fade', 'calls, pixels, differing, ..'),
    ('MXC1', 8, 'mixer', 'calls, samples, calls differing, samples differing, channel fields differing, by reference, too long'),
    ('SRC1', 9, 'shadow rows', 'frames, runs rows, runs map, frames differing, first, rows by map, one-run rows, all by map'),
    ('GCK1', 6, 'CARDEFORM hash', 'takes, disagreeing, ..'),
    ('SPD1', 7, 'additive span', 'calls, pixels, pixels differing, calls differing, first differing, too long'),
    ('STK1', 5, 'stack margin', 'lifted calls, margin accesses, last offset, its return address'),
    ('INS1', 5, 'table insert', 'inserts, r0:r1 differing, list or byte differing, last k'),
    ('GCA1', 5, 'mesh refresh', 'refreshes, results differing, bounds/extent/radius differing, moved vertices'),
]
for d0 in sys.argv[1:]:
    files = glob.glob(os.path.join(d0, '**', '*.dat'), recursive=True)
    data = [(f, open(f, 'rb').read()) for f in files]
    print('==', d0, len(files), 'captures')
    for magic, n, label, names in CHECKS:
        best = None
        for f, d in data:
            i = d.find(magic.encode())                   # 'CRC1' is the word 0x31435243: its bytes in order
            if i < 0: continue
            w = struct.unpack_from('<%dI' % n, d, i)
            if best is None or w[1] > best[1][1]: best = (f, w)
        if best: print('  %-5s %-15s %s  (%s: %s)' % (magic, label, ' '.join(str(x) for x in best[1][1:]), os.path.basename(best[0]), names))
    best = None
    for f, d in data:
        i = d.find(b'TIM2')
        while i >= 0:
            if i + 60 * 4 <= len(d):
                w = struct.unpack_from('<60I', d, i)
                if best is None or w[50] > best[1][50]: best = (f, w)
            i = d.find(b'TIM2', i + 4)
    if best and best[1][50]: print('  TIM2  painters        calls %d, differing %d, pixels differing %d, clip words differing %d  (%s)' % (best[1][50], best[1][51], best[1][52], best[1][53], os.path.basename(best[0])))
