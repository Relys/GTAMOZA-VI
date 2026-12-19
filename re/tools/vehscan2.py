"""Read a VehScan v2 .bin. usage: python -I vehscan2.py <file.bin> [mode]"""
import sys, struct, math
STEPS = ["base","lr-1","lr+1","lr0","lr-0.5","lr0b","hand1","hand0","ind1","indoff","ind0","indoff2","engoff","engon"]
data = open(sys.argv[1], 'rb').read(); i = 0; snaps = []
while i < len(data):
    magic, step, model, nveh, nptr, nsub = struct.unpack_from('<6I', data, i); i += 24
    assert magic == 0x324e5356, hex(magic)
    vp, = struct.unpack_from('<Q', data, i); i += 8
    R = {('veh', 0): (vp, data[i:i+nveh])}; i += nveh
    for _ in range(nptr):
        o, p = struct.unpack_from('<IQ', data, i); i += 12
        R[('sub', o)] = (p, data[i:i+nsub]); i += nsub
    while True:
        kind, idx, n = struct.unpack_from('<3I', data, i); i += 12
        p, = struct.unpack_from('<Q', data, i); i += 8
        if kind == 0xFFFFFFFF: break
        R[({1:'sim',2:'wheel',3:'simsub'}[kind], idx)] = (p, data[i:i+n]); i += n
    snaps.append((step, R))
S = {STEPS[s]: R for s, R in snaps}
ix = {s: n for n, s in enumerate(STEPS)}
keys = [k for k in S['base'] if all(k in S[s] for s in STEPS) and len({S[s][k][0] for s in STEPS}) == 1]
print('regions', len(keys), 'sim', [k for k in keys if k[0]=='sim'], 'wheels', sorted(k[1] for k in keys if k[0]=='wheel'))
def floats(k):
    bs = [S[s][k][1] for s in STEPS]; n = len(bs[0]) // 4
    for j in range(n):
        v = [struct.unpack_from('<f', b, j*4)[0] for b in bs]
        if all(math.isfinite(x) and abs(x) < 1e5 for x in v): yield j*4, v
def nm(k, off): return {'veh':'veh','sim':'sim','wheel':'wheel%d'%k[1]}.get(k[0], '[%s+0x%x]' % (k[0], k[1])) + '+0x%x' % off
mode = sys.argv[2] if len(sys.argv) > 2 else 'steer'
if mode == 'steer':
    for k in keys:
        for off, v in floats(k):
            a, b, c, d, h = v[ix['lr-1']], v[ix['lr+1']], v[ix['lr0']], v[ix['lr-0.5']], v[ix['lr0b']]
            span = abs(a - b)
            if span > 0.02 and a*b < 0 and abs(c) < 0.15*span and abs(h) < 0.15*span and min(a,b)-0.05*span <= d <= max(a,b)+0.05*span and abs(d) > 0.1*span:
                print(f"{nm(k,off):28s} " + ' '.join(f"{x:+.4f}" for x in v[:8]))
elif mode == 'hand':
    for k in keys:
        for off, v in floats(k):
            on, off0, ref = v[ix['hand1']], v[ix['hand0']], v[ix['lr0b']]
            if abs(on-off0) > 0.05 and abs(off0-ref) < 0.02*max(1,abs(on-off0)) and k[0] in ('sim','wheel','simsub'):
                print(f"{nm(k,off):28s} lr0b {ref:+.3f} hand1 {on:+.3f} hand0 {off0:+.3f} base {v[0]:+.3f}")
elif mode == 'eng':
    for k in keys:
        if k[0] not in ('sim','simsub','veh'): continue
        bs = {s: S[s][k][1] for s in ('base','engoff','engon','indoff2')}
        hits = [f"+0x{j:x}:{bs['base'][j]:02x}->{bs['engoff'][j]:02x}" for j in range(len(bs['base']))
                if bs['base'][j] == bs['engon'][j] == bs['indoff2'][j] != bs['engoff'][j]]
        if hits and len(hits) < 16: print(f"{nm(k,0)[:-4]:20s}", ' '.join(hits))
if mode == 'corr':
    ref = [struct.unpack_from('<f', S[s][('wheel',0)][1], 0x12c0)[0] for s in STEPS]
    def corr(a, b):
        ma, mb = sum(a)/len(a), sum(b)/len(b)
        sa = math.sqrt(sum((x-ma)**2 for x in a)); sb = math.sqrt(sum((y-mb)**2 for y in b))
        return 0 if sa < 1e-6 or sb < 1e-6 else sum((x-ma)*(y-mb) for x, y in zip(a, b)) / (sa*sb)
    for k in keys:
        if k[0] == 'wheel': continue
        for off, v in floats(k):
            c = corr(ref, v)
            if abs(c) > 0.95: print(f"{nm(k,off):28s} r={c:+.3f} " + ' '.join(f"{x:+.4f}" for x in v[:8]))
