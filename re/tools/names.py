"""List ASCII strings and wheel flags in a VehScan v2 .bin. usage: python -I names.py <file.bin>"""
import sys, struct, re
data = open(sys.argv[1], 'rb').read(); i = 0; R = {}
magic, step, model, nveh, nptr, nsub = struct.unpack_from('<6I', data, i); i += 24
vp, = struct.unpack_from('<Q', data, i); i += 8
R[('veh', 0)] = (vp, data[i:i+nveh]); i += nveh
for _ in range(nptr):
    o, p = struct.unpack_from('<IQ', data, i); i += 12
    R[('sub', o)] = (p, data[i:i+nsub]); i += nsub
while True:
    kind, idx, n = struct.unpack_from('<3I', data, i); i += 12
    p, = struct.unpack_from('<Q', data, i); i += 8
    if kind == 0xFFFFFFFF: break
    R[(kind, idx)] = (p, data[i:i+n]); i += n
print('model 0x%08x' % model)
for k, (p, b) in R.items():
    for m in re.finditer(rb'[\x20-\x7e]{4,}', b):
        s = m.group().decode()
        if sum(c.isalpha() for c in s) >= 3: print(k, '+0x%x' % m.start(), repr(s))
for k, (p, b) in R.items():
    if k[0] == 2: print('wheel', k[1], 'flags 0x%x' % struct.unpack_from('<Q', b, 0x1198)[0])
