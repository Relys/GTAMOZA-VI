"""Read-only: find E8/E9 rel32 call/jmp sites, and RIP-relative references, to target RVAs in the game exe.
usage: python -I xref.py <exe> <rva-hex> [<rva-hex> ...]"""
import sys, struct, mmap
exe = sys.argv[1]; targets = [int(a, 16) for a in sys.argv[2:]]
f = open(exe, 'rb'); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
pe = struct.unpack_from('<I', m, 0x3c)[0]
nsec = struct.unpack_from('<H', m, pe + 6)[0]; opt = struct.unpack_from('<H', m, pe + 20)[0]
sh = pe + 24 + opt
for i in range(nsec):
    name, vsize, va, rawsize, rawptr = struct.unpack_from('<8sIIII', m, sh + i * 40)
    if not name.startswith(b'.text'): continue
    data = m[rawptr:rawptr + min(rawsize, vsize)]
    import re
    for t in targets:
        hits = []
        for mt in re.finditer(rb'[\xe8\xe9]', data):
            o = mt.start()
            if o + 5 > len(data): break
            rel = struct.unpack_from('<i', data, o + 1)[0]
            if va + o + 5 + rel == t: hits.append(('call' if data[o] == 0xe8 else 'jmp', va + o))
        print(hex(t), [(k, hex(a)) for k, a in hits][:60], len(hits))
