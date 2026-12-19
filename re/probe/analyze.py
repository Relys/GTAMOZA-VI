r"""Find GTA VI car fields from a MozaProbe drive log, by correlation.

usage: python -I analyze.py [<probe-YYYYmmdd-HHMMSS.bin> [<same>.csv]] [--marker N[,N...]]

With no file it reads the newest log in %LOCALAPPDATA%\MozaProbe (and the .csv beside it). The probe flushes its logs
every second and opens them shared, so this works while the game is still running; a record or line the game is
still writing is skipped. --marker keeps only the records between those markers.

For each reference signal the probe logged (steer input, forward speed, yaw rate, throttle/brake input, engine
speed, wheel contact, ...) it lists the f32 fields of each wheel object, of the engine object and of the
gearbox whose time series follows that signal best (Pearson r over the 20 Hz records). It also prints the surface
material hashes the downward probe saw, with the GTA V material name whose joaat matches, where one does.

A drive that makes these separable: ~2 minutes; full left and right lock while slow; a straight run up through the
gears; a hard stop; a handbrake slide or a burnout (tyre temperature); some kerbs, grass, dirt and sand; one jump.
Press Page Up before each part so the markers split the log.
"""
import glob
import math
import os
import operator
import struct
import sys

HEAD = struct.Struct('<Iii27fI4f6Q2Q')
WHEEL_BYTES = 0x1300
MAX_WHEELS = 6
INPUT_BYTES = 0x80
GEAR_BYTES = 0x100


def load(path):
    data = open(path, 'rb').read()
    magic, ver, wb, mw = struct.unpack_from('<4I', data, 0)
    assert magic == 0x31505A4D and wb == WHEEL_BYTES and mw == MAX_WHEELS, 'not a MozaProbe v1 log'
    rec = HEAD.size + MAX_WHEELS * WHEEL_BYTES + INPUT_BYTES + GEAR_BYTES
    out = []
    for off in range(16, len(data) - rec + 1, rec):
        h = HEAD.unpack_from(data, off)
        if h[0] != 0x31434552:
            break
        names = ['magic', 't', 'marker', 'speed', 'lvx', 'lvy', 'lvz', 'yaw', 'pitch', 'roll', 'accel', 'brake',
                 'movelr', 'handbrake']
        r = dict(zip(names, h[:14]))
        r['basis'] = h[14:30]
        r['nwheels'] = h[30]
        r['engine'], r['idle'], r['top'], r['throttle_arg'] = h[31:35]
        p = off + HEAD.size
        r['wheels'] = [data[p + i * WHEEL_BYTES:p + (i + 1) * WHEEL_BYTES] for i in range(MAX_WHEELS)]
        p += MAX_WHEELS * WHEEL_BYTES
        r['inputs'] = data[p:p + INPUT_BYTES]
        r['gear'] = data[p + INPUT_BYTES:p + INPUT_BYTES + GEAR_BYTES]
        out.append(r)
    return out


def pearson(a, b):
    n = len(a)
    if n < 10:
        return 0.0
    ma, mb = sum(a) / n, sum(b) / n
    va = sum((x - ma) ** 2 for x in a)
    vb = sum((y - mb) ** 2 for y in b)
    if va <= 1e-12 or vb <= 1e-12:
        return 0.0
    return sum((x - ma) * (y - mb) for x, y in zip(a, b)) / math.sqrt(va * vb)


def zscore(s):
    """The series centred and scaled to unit norm (None if it does not vary), so r = dot product."""
    n = len(s)
    m = sum(s) / n
    c = [x - m for x in s]
    norm = math.sqrt(math.fsum(x * x for x in c))
    return None if norm <= 1e-9 else [x / norm for x in c]


class Col:
    __slots__ = ('raw', 'z', 'lo', 'hi')

    def __init__(self, raw):
        self.raw, self.z, self.lo, self.hi = raw, zscore(raw), min(raw), max(raw)


def floats(blobs):
    """offset -> Col for every offset that holds a sane, varying f32 across the records."""
    n = len(blobs[0])
    unpack = struct.Struct('<%df' % (n // 4)).unpack
    rows = [unpack(b[:n // 4 * 4]) for b in blobs]
    cols = {}
    for i, s in enumerate(zip(*rows)):
        if max(s) - min(s) < 1e-6 or any(not math.isfinite(x) or abs(x) > 1e6 for x in s):
            continue
        c = Col(list(s))
        if c.z is not None:
            cols[i * 4] = c
    return cols


def top(cols, ref, k=6):
    zr = zscore(ref)
    if zr is None:
        return []
    scored = []
    for o, c in cols.items():
        r = sum(map(operator.mul, c.z, zr))
        scored.append((abs(r), o, r, c.lo, c.hi))
    scored.sort(reverse=True)
    return [(f'+{o:#06x}', round(r, 3), round(lo, 3), round(hi, 3)) for _, o, r, lo, hi in scored[:k]]


def joaat(s):
    h = 0
    for c in s.lower().encode():
        h = (h + c) & 0xFFFFFFFF
        h = (h + (h << 10)) & 0xFFFFFFFF
        h ^= h >> 6
    h = (h + (h << 3)) & 0xFFFFFFFF
    h ^= h >> 11
    return (h + (h << 15)) & 0xFFFFFFFF


# GTA V material names (a guess at GTA VI's: if road hashes match joaat("TARMAC") etc., the scheme carried over).
GTAV_MATERIALS = """DEFAULT CONCRETE CONCRETE_POTHOLE CONCRETE_DUSTY TARMAC TARMAC_PAINTED TARMAC_POTHOLE RUMBLE_STRIPS
BREEZE_BLOCK ROCK ROCK_MOSSY STONE COBBLESTONE BRICK MARBLE PAVING_SLAB SANDSTONE_SOLID SANDSTONE_BRITTLE SAND_LOOSE
SAND_COMPACT SAND_WET SAND_TRACK SAND_UNDERWATER SAND_DRY_DEEP SAND_WET_DEEP ICE ICE_TARMAC SNOW_LOOSE SNOW_COMPACT
SNOW_DEEP SNOW_TARMAC GRAVEL_SMALL GRAVEL_LARGE GRAVEL_DEEP GRAVEL_TRAIN_TRACK DIRT_TRACK MUD_HARD MUD_POTHOLE MUD_SOFT
MUD_UNDERWATER MUD_DEEP MARSH MARSH_DEEP SOIL CLAY_HARD CLAY_SOFT GRASS_LONG GRASS GRASS_SHORT HAY BUSHES TWIGS LEAVES
WOODCHIPS TREE_BARK METAL_SOLID_SMALL METAL_SOLID_MEDIUM METAL_SOLID_LARGE METAL_HOLLOW_SMALL METAL_HOLLOW_MEDIUM
METAL_HOLLOW_LARGE METAL_CHAINLINK_SMALL METAL_CHAINLINK_LARGE METAL_CORRUGATED_IRON METAL_GRILLE METAL_RAILING
METAL_DUCT METAL_GARAGE_DOOR METAL_MANHOLE WOOD_SOLID_SMALL WOOD_SOLID_MEDIUM WOOD_SOLID_LARGE WOOD_SOLID_POLISHED
WOOD_FLOOR_DUSTY WOOD_HOLLOW_SMALL WOOD_HOLLOW_MEDIUM WOOD_HOLLOW_LARGE WOOD_CHIPBOARD WOOD_OLD_CREAKY
WOOD_HIGH_DENSITY WOOD_LATTICE CERAMIC ROOF_TILE ROOF_FELT FIBREGLASS TARPAULIN PLASTIC PLASTIC_HOLLOW
PLASTIC_HIGH_DENSITY PLASTIC_CLEAR PLASTIC_HOLLOW_CLEAR PLASTIC_HIGH_DENSITY_CLEAR FIBREGLASS_HOLLOW RUBBER
RUBBER_HOLLOW LINOLEUM LAMINATE CARPET_SOLID CARPET_SOLID_DUSTY CARPET_FLOORBOARD CLOTH PLASTER_SOLID PLASTER_BRITTLE
CARDBOARD_SHEET CARDBOARD_BOX PAPER FOAM FEATHER_PILLOW POLYSTYRENE LEATHER TVSCREEN SLATTED_BLINDS
GLASS_SHOOT_THROUGH GLASS_BULLETPROOF GLASS_OPAQUE PERSPEX CAR_METAL CAR_PLASTIC CAR_SOFTTOP CAR_SOFTTOP_CLEAR
CAR_GLASS_WEAK CAR_GLASS_MEDIUM CAR_GLASS_STRONG CAR_GLASS_BULLETPROOF CAR_GLASS_OPAQUE WATER BLOOD OIL PETROL
FRESH_MEAT DRIED_MEAT EMISSIVE_GLASS EMISSIVE_PLASTIC VFX_METAL_ELECTRIFIED VFX_METAL_WATER_TOWER VFX_METAL_STEAM
VFX_METAL_FLAME PHYS_NO_FRICTION PHYS_GOLF_BALL PHYS_TENNIS_BALL PHYS_CASTER PHYS_CASTER_RUSTY PHYS_CAR_VOID
PHYS_PED_CAPSULE PHYS_ELECTRIC_FENCE PHYS_ELECTRIC_METAL PHYS_BARBED_WIRE PHYS_POOLTABLE_SURFACE
PHYS_POOLTABLE_CUSHION PHYS_POOLTABLE_BALL TEMP_01 TEMP_02 TEMP_03 TEMP_04 TEMP_05 TEMP_06 TEMP_07 TEMP_08 TEMP_09
TEMP_10 TEMP_11 TEMP_12 TEMP_13 TEMP_14 TEMP_15 TEMP_16 TEMP_17 TEMP_18 TEMP_19 TEMP_20 TEMP_21 TEMP_22 TEMP_23
TEMP_24 TEMP_25 TEMP_26 TEMP_27 TEMP_28 TEMP_29 TEMP_30 SAND_ROAD DIRT_ROAD GRAVEL_ROAD ASPHALT ROAD PAVEMENT KERB
CURB SIDEWALK MUD SAND DIRT GRAVEL""".split()


def materials(csv_path, keep=None):
    names = {joaat(n): n for n in GTAV_MATERIALS}
    seen = {}
    lines = open(csv_path).read().splitlines()
    cols = lines[0].split(',')
    im, ih, ik = cols.index('material'), cols.index('probe_hit'), cols.index('marker')
    for ln in lines[1:]:
        f = ln.split(',')
        if len(f) != len(cols) or f[ih] != '1':  # the last line may still be being written
            continue
        if keep is not None and int(f[ik]) not in keep:
            continue
        m = int(f[im], 16)
        e = seen.setdefault(m, [0, set()])
        e[0] += 1
        e[1].add(f[ik])
    print('\n== surface materials under the car (downward probe)')
    for m, (count, marks) in sorted(seen.items(), key=lambda kv: -kv[1][0]):
        print(f'  {m:#010x}  frames {count:6d}  markers {",".join(sorted(marks, key=int))}  '
              f'{names.get(m, "(no GTA V name matches)")}')


def args():
    files, keep, a = [], None, sys.argv[1:]
    while a:
        x = a.pop(0)
        if x == '--marker':
            keep = {int(v) for v in a.pop(0).split(',')}
        else:
            files.append(x)
    if not files:
        logs = sorted(glob.glob(os.path.join(os.environ['LOCALAPPDATA'], 'MozaProbe', 'probe-*.bin')),
                      key=os.path.getmtime)
        if not logs:
            sys.exit('no MozaProbe logs in %LOCALAPPDATA%\\MozaProbe')
        files = [logs[-1]]
    if len(files) == 1 and os.path.exists(files[0][:-4] + '.csv'):
        files.append(files[0][:-4] + '.csv')
    return files, keep


def main():
    files, keep = args()
    print('log:', files[0], '' if keep is None else f'(markers {sorted(keep)})')
    recs = [r for r in load(files[0]) if r['nwheels'] > 0 and (keep is None or r['marker'] in keep)]
    print(f'{len(recs)} records in a vehicle')
    if len(recs) < 20:
        return
    ref = {
        'steer input (movelr)': [r['movelr'] for r in recs],
        'forward speed (lvy)': [r['lvy'] for r in recs],
        '|forward speed|': [abs(r['lvy']) for r in recs],
        'yaw rate': [r['yaw'] for r in recs],
        'pitch rate': [r['pitch'] for r in recs],
        'roll rate': [r['roll'] for r in recs],
        'throttle input': [r['accel'] for r in recs],
        'brake input': [r['brake'] for r in recs],
        'handbrake input': [r['handbrake'] for r in recs],
        'engine rad/s (gearbox arg)': [r['engine'] for r in recs],
        'time (slow trends: temperature, wear)': [float(r['t']) for r in recs],
    }
    nw = min(r['nwheels'] for r in recs)
    for w in range(nw):
        cols = floats([r['wheels'][w] for r in recs])
        contact = [1.0 if struct.unpack_from('<I', r['wheels'][w], 0xA0)[0] else 0.0 for r in recs]
        radius = [struct.unpack_from('<f', r['wheels'][w], 0x1290)[0] for r in recs]
        print(f'\n== wheel {w} (bone {struct.unpack_from("<h", recs[0]["wheels"][w], 0x11A0)[0]:#x}, '
              f'tyre radius {radius[0]:.3f}), {len(cols)} varying floats')
        for name, s in ref.items():
            print(f'  {name:40s} {top(cols, s)}')
        print(f'  {"contact (+0xa0 != 0)":40s} {top(cols, contact)}')
        spin = [r['lvy'] / rr if rr > 0.05 else 0.0 for r, rr in zip(recs, radius)]
        print(f'  {"forward speed / tyre radius (rad/s)":40s} {top(cols, spin)}')
    for blob, label in (('inputs', 'engine object (sim state +0x2a0; the control inputs block in v1 logs)'),
                        ('gear', 'gearbox')):
        cols = floats([r[blob] for r in recs])
        print(f'\n== {label}, {len(cols)} varying floats')
        for name, s in ref.items():
            print(f'  {name:40s} {top(cols, s)}')
    if len(files) > 1:
        materials(files[1], keep)


if __name__ == '__main__':
    main()
