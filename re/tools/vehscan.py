"""Read a VehScan .bin and list memory that follows each experiment step. usage: python -I vehscan.py <file.bin>"""
import sys, struct, math
STEPS = ["base","lr-1","lr+1","lr0","lr-0.5","lr0b","hand1","hand0","ind1","indoff","ind0","indoff2","engoff","engon"]
data = open(sys.argv[1], 'rb').read(); i = 0; snaps = []
while i < len(data):
    magic, step, model, nveh, nptr, nsub = struct.unpack_from('<6I', data, i); i += 24
    assert magic == 0x4e435356
    vp, = struct.unpack_from('<Q', data, i); i += 8
    regions = {('veh', 0): data[i:i+nveh]}; i += nveh
    for _ in range(nptr):
        o, p = struct.unpack_from('<IQ', data, i); i += 12
        regions[('sub', o)] = (p, data[i:i+nsub]); i += nsub
    snaps.append((step, model, vp, regions))
print('snapshots', len(snaps), 'model %08x' % snaps[0][1], 'veh %x' % snaps[0][2])
S = {STEPS[s[0]]: s[3] for s in snaps}
def blob(step, key):
    r = S[step].get(key)
    if r is None: return None
    return r if key[0] == 'veh' else r[1]
keys = [k for k in S['base'] if all(k in S[s] for s in STEPS)]
# sub-regions only where the pointer stayed the same through the run
keys = [k for k in keys if k[0] == 'veh' or len({S[s][k][0] for s in STEPS}) == 1]
def floats(k):
    bs = [blob(s, k) for s in STEPS]; n = len(bs[0]) // 4
    for j in range(n):
        v = [struct.unpack_from('<f', b, j*4)[0] for b in bs]
        if all(math.isfinite(x) and abs(x) < 1e4 for x in v): yield j*4, v
def name(k, off): return ('veh+0x%x' % off) if k[0]=='veh' else ('[veh+0x%x]+0x%x' % (k[1], off))
ix = {s: n for n, s in enumerate(STEPS)}
print('\n== steering: opposite at lr-1 / lr+1, ~0 at lr0 and lr0b')
for k in keys:
    for off, v in floats(k):
        a, b, c, d, h = v[ix['lr-1']], v[ix['lr+1']], v[ix['lr0']], v[ix['lr-0.5']], v[ix['lr0b']]
        if abs(a-b) > 0.05 and a*b < 0 and abs(a+b) < 0.25*abs(a-b) and abs(c-v[0]) < 0.1*abs(a-b) and abs(h-c) < 0.1*abs(a-b):
            print(f"{name(k,off):28s} " + ' '.join(f"{x:+.3f}" for x in v[:6]))
print('\n== handbrake: changes at hand1 only')
for k in keys:
    for off, v in floats(k):
        on, off0, ref = v[ix['hand1']], v[ix['hand0']], v[ix['lr0b']]
        if abs(on-off0) > 0.2 and abs(off0-ref) < 0.02 and abs(v[ix['indoff']]-off0) < 0.02:
            print(f"{name(k,off):28s} lr0b {ref:+.3f} hand1 {on:+.3f} hand0 {off0:+.3f}")
print('\n== indicators: bytes differing ind1 / ind0 / off')
for k in keys:
    bs = {s: blob(s, k) for s in ('indoff','ind1','indoff2','ind0','hand0')}
    for j in range(len(bs['ind1'])):
        o1, a1, o2, a0, h0 = (bs[s][j] for s in ('indoff','ind1','indoff2','ind0','hand0'))
        if o1 == o2 == h0 and (a1 != o1 or a0 != o1) and a1 != a0:
            print(f"{name(k,j):28s} off {o1:08b} idx1 {a1:08b} idx0 {a0:08b}")
print('\n== engine: engoff differs from base and engon (bytes)')
for k in keys:
    bs = {s: blob(s, k) for s in ('base','engoff','engon','indoff2')}
    hits = []
    for j in range(len(bs['base'])):
        b0, e0, e1, r = (bs[s][j] for s in ('base','engoff','engon','indoff2'))
        if b0 == e1 == r and e0 != b0: hits.append(f"+0x{j:x}:{b0:02x}->{e0:02x}")
    if hits and len(hits) < 12: print(f"{name(k,0)[:-4]:24s}", ' '.join(hits))
if len(sys.argv) > 2 and sys.argv[2] == 'loose':
    print('\n== loose steering: lr-1 vs lr+1 differ, lr0 ~ lr0b, lr-0.5 between')
    for k in keys:
        for off, v in floats(k):
            a, b, c, d, h = v[ix['lr-1']], v[ix['lr+1']], v[ix['lr0']], v[ix['lr-0.5']], v[ix['lr0b']]
            span = abs(a - b)
            if span > 0.02 and abs(c - h) < 0.15 * span and min(a, b) - 0.1*span <= d <= max(a, b) + 0.1*span and abs(v[ix['hand0']]-h) < 0.15*span:
                print(f"{name(k,off):28s} " + ' '.join(f"{x:+.4f}" for x in v[:8]))
