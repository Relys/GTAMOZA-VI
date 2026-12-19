"""Search a VehScan VSR2 recording for a drive-wheel ("dashboard") speed.
usage: python -I vehrec2.py <file.bin> [min_r]
Reference: mean |spin x radius| of the driven wheels (the ones that spin up in the burnout phase). A body-speed proxy
(mean surface speed of the other wheels) is printed beside it: a dashboard wheel speed follows the driven wheels in the
burnout while the body stands still, so it should correlate with the reference and much less with the body proxy."""
import sys, struct, math

data = open(sys.argv[1], 'rb').read()
min_r = float(sys.argv[2]) if len(sys.argv) > 2 else 0.9
NAMES = {0: 'veh', 1: 'sim', 2: 'wheel', 3: 'sim->', 4: 'veh->'}
i, recs = 0, []
while i + 12 <= len(data):
    magic, t, _ = struct.unpack_from('<3I', data, i); i += 12
    assert magic == 0x32525356, hex(magic)
    regs = {}
    while True:
        kind, idx, n = struct.unpack_from('<3I', data, i); i += 12
        if kind == 0xFFFFFFFF: break
        i += 8
        regs[(kind, idx)] = data[i:i + n]; i += n
    recs.append((t / 1000, regs))
print('records', len(recs))
f = lambda b, o: struct.unpack_from('<f', b, o)[0]
T = [r[0] for r in recs]
nw = max(idx + 1 for _, r in recs for (k, idx) in r if k == 2)
surf = [[abs(f(r[(2, w)], 0x14) * f(r[(2, w)], 0x1290)) if (2, w) in r else 0 for w in range(nw)] for _, r in recs]
burn = [k for k, t in enumerate(T) if 8 <= t < 20]
driven = [w for w in range(nw) if max(surf[k][w] for k in burn) > 5] or list(range(nw))
other = [w for w in range(nw) if w not in driven] or list(range(nw))
ref = [sum(s[w] for w in driven) / len(driven) for s in surf]
body = [sum(s[w] for w in other) / len(other) for s in surf]
print('driven wheels', driven, 'burn max ref %.1f body %.1f' % (max(ref[k] for k in burn), max(body[k] for k in burn)))

def corr(a, b):
    n = len(a); ma, mb = sum(a) / n, sum(b) / n
    sa = math.sqrt(sum((x - ma) ** 2 for x in a)); sb = math.sqrt(sum((y - mb) ** 2 for y in b))
    return 0 if sa < 1e-6 or sb < 1e-6 else sum((x - ma) * (y - mb) for x, y in zip(a, b)) / (sa * sb)

keys = {}
for _, r in recs:
    for k, b in r.items():
        if k[0] != 2: keys[k] = max(keys.get(k, 0), len(b))
hits = []
for key, size in sorted(keys.items()):
    have = [k for k, (_, r) in enumerate(recs) if key in r and len(r[key]) >= size]
    if len(have) < 0.9 * len(recs): continue
    rr, bb = [ref[k] for k in have], [body[k] for k in have]
    for o in range(0, size - 3, 4):
        v = [f(recs[k][1][key], o) for k in have]
        if not all(math.isfinite(x) and abs(x) < 1e5 for x in v): continue
        av = [abs(x) for x in v]
        c = corr(rr, av)
        if c >= min_r:
            ratio = sum(av) / max(1e-6, sum(rr))
            hits.append((c, corr(bb, av), f"{NAMES[key[0]]}[{key[1]:#x}]+{o:#x}", ratio, max(av[j] for j, k in enumerate(have) if k in burn)))
for c, cb, name, ratio, bmax in sorted(hits, reverse=True)[:60]:
    print(f"{name:24s} r_drive {c:.3f} r_body {cb:.3f} ratio {ratio:7.3f} burnMax {bmax:9.2f}")
