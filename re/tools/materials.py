import sys,csv,glob,os,statistics as st
from collections import defaultdict,Counter
MAP={0x03a8480d:'asphalt',0x58f8da94:'sand',0x259403b4:'sand',0x9afc2efd:'grass',0x2117afd1:'grass',0x97fb73b0:'grass',
0xcd9de7f2:'dirt',0x4fd1bbad:'dirt',0x780614a5:'dirt',0x10009370:'dirt',0x218e54fc:'kerb',0x70a83374:'kerb?'}
fr=Counter(); files=defaultdict(set); runs=defaultdict(list); nb=defaultdict(Counter); rough=defaultdict(list); spd=defaultdict(list)
for fn in sorted(glob.glob(sys.argv[1]+'/probe-*.csv')):
    rows=list(csv.DictReader(open(fn))); prev=None; run=0; tag=os.path.basename(fn)[15:21]
    last=None
    for r in rows:
        if r['probe_hit']!='1' or r['seated']!='1': continue
        m=int(r['material'],0)&0xffffffff
        fr[m]+=1; files[m].add(tag+'/m'+r['marker'])
        s=float(r['speed']); spd[m].append(s)
        if s>3: rough[m].append(abs(float(r['lvz'])))
        if m!=prev:
            if prev is not None: runs[prev].append(run); nb[prev][m]+=1; nb[m][prev]+=1
            prev=m; run=0
        run+=1
    if prev is not None: runs[prev].append(run)
base=st.mean(rough[0x03a8480d])
print('roughness = mean |vertical speed| above 3 m/s, relative to asphalt 0x03a8480d (%.3f m/s)'%base)
print(f"{'id':10s} {'mapped':7s} {'frames':>6s} {'runs':>4s} {'maxrun':>6s} {'speed':>5s} {'rough':>5s}  where / neighbours")
for m,c in sorted(fr.items(),key=lambda x:-x[1]):
    if c<5 and m not in MAP: continue
    rg=('%.1f'%(st.mean(rough[m])/base)) if len(rough[m])>=5 else '-'
    print(f"0x{m:08x} {MAP.get(m,''):7s} {c:6d} {len(runs[m]):4d} {max(runs[m]):6d} {st.median(spd[m]):5.1f} {rg:>5s}  {','.join(sorted(files[m]))[:60]} | "+' '.join(f"{MAP.get(a,'%08x'%a)}:{n}" for a,n in nb[m].most_common(4)))
