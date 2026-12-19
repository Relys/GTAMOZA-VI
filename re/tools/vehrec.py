"""Analyse a VehScan VSR1 recording. usage: python -I vehrec.py <file.bin> [heat|speed|dump OFF]"""
import sys, struct, math
data = open(sys.argv[1], 'rb').read(); i = 0; recs = []
while i + 20 <= len(data):
    magic, t, nw, nv, nwb = struct.unpack_from('<5I', data, i); i += 20
    assert magic == 0x31525356
    veh = data[i:i+nv]; i += nv
    wh = [data[i+k*nwb:i+(k+1)*nwb] for k in range(nw)]; i += nw*nwb
    recs.append((t, veh, wh))
T = [r[0]/1000 for r in recs]
nw = len(recs[0][2])
f = lambda b, o: struct.unpack_from('<f', b, o)[0]
def phase(lo, hi): return [k for k, t in enumerate(T) if lo <= t < hi]
idle, burn, cool, drive = phase(1, 5), phase(8, 20), phase(20, 35), phase(35, 60)
mode = sys.argv[2] if len(sys.argv) > 2 else 'heat'
print('records', len(recs), 'wheels', nw)
for w in range(nw):
    sp = [f(r[2][w], 0x14) * f(r[2][w], 0x1290) for r in recs]
    print('wheel', w, 'surface speed idle %.1f burn max %.1f drive max %.1f' % (max(map(abs, (sp[k] for k in idle))), max(map(abs, (sp[k] for k in burn))), max(map(abs, (sp[k] for k in drive)))))
if mode == 'heat':
    for w in range(nw):
        for o in range(0, len(recs[0][2][w]) - 3, 4):
            v = [f(r[2][w], o) for r in recs]
            if not all(math.isfinite(x) and abs(x) < 1e4 for x in v): continue
            a = sum(v[k] for k in idle)/len(idle); pk = max(v[k] for k in burn); endc = v[cool[-1]]
            if pk - a > 2 and abs(max(v[k] for k in idle) - min(v[k] for k in idle)) < 0.5 and endc < pk - 0.3*(pk-a) and endc > a - 0.5:
                print(f"wheel{w}+0x{o:x}: idle {a:.2f} burnPeak {pk:.2f} endCool {endc:.2f} driveMax {max(v[k] for k in drive):.2f}")
elif mode == 'speed':
    ref = [max(abs(f(r[2][w], 0x14) * f(r[2][w], 0x1290)) for w in range(nw)) for r in recs]
    rear = [(abs(f(r[2][2], 0x14) * f(r[2][2], 0x1290)) + abs(f(r[2][3], 0x14) * f(r[2][3], 0x1290)))/2 for r in recs]
    def corr(a, b):
        ma, mb = sum(a)/len(a), sum(b)/len(b)
        sa = math.sqrt(sum((x-ma)**2 for x in a)); sb = math.sqrt(sum((y-mb)**2 for y in b))
        return 0 if sa < 1e-6 or sb < 1e-6 else sum((x-ma)*(y-mb) for x, y in zip(a, b))/(sa*sb)
    for o in range(0, len(recs[0][1]) - 3, 4):
        v = [f(r[1], o) for r in recs]
        if not all(math.isfinite(x) and abs(x) < 1e4 for x in v): continue
        c = corr(rear, [abs(x) for x in v])
        if c > 0.85: print(f"veh+0x{o:x} r={c:.3f} ratio {sum(abs(x) for x in v)/max(1e-6,sum(rear)):.3f}")
elif mode == 'dump':
    w, o = int(sys.argv[3]), int(sys.argv[4], 16)
    for k, r in enumerate(recs):
        if k % 4 == 0: print(f"{T[k]:5.1f}s {f(r[2][w], o):9.3f}  rearSpd {f(r[2][2],0x14)*f(r[2][2],0x1290):7.2f}")
