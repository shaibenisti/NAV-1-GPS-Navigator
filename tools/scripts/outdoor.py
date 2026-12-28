"""outdoor.py - build the outdoor map: /maps/outdoor.pmtiles

    python tools/scripts/outdoor.py                               # all of Israel, as israel.pmtiles
    python tools/scripts/outdoor.py "34.70,30.50,35.05,30.75"     # one area: west,south,east,north

The tiles of the street map (build/maps/israel.pmtiles, made by maps.ps1) with four things added:
  contours  lines every 10 m (zoom 15), 20 m (14), 50 m (13), 100 m (12); kind = line / index, name = height
  trails    marked hiking trails, kind = colour of the marking
  spots     springs, view points, caves, ruins, peaks ...; kind + name
  relief    hill shading: tile field 15 = n, then n x n bytes (128 = flat, more = towards the light), edge to edge
Built in squares (one zoom 10 tile each), several at a time. A tile with nothing to add (the sea) is left out: there, and
outside the area, the device reads the street map file. Work files: build/outdoor (downloads are kept).

Data: OpenStreetMap contributors (ODbL). Heights: Copernicus DEM GLO-30, (c) DLR e.V. 2010-2014 and (c) Airbus Defence
and Space GmbH 2014-2018, provided under COPERNICUS by the European Union and ESA; all rights reserved.
Needs numpy, scipy, shapely, contourpy.
"""
import collections, gzip, json, math, os, struct, sys, time, urllib.error, urllib.parse, urllib.request, zlib
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor, as_completed
import numpy as np
from contourpy import contour_generator, LineType
from scipy.ndimage import gaussian_filter, map_coordinates, zoom as resample
from shapely.geometry import LineString, MultiLineString, box
from shapely.ops import linemerge, transform
from shapely.strtree import STRtree
sys.path.insert(0, os.path.dirname(__file__))
import mvtlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
WORK = os.path.join(ROOT, 'build', 'outdoor')
BASE = os.path.join(ROOT, 'build', 'maps', 'israel.pmtiles')
OUT = os.path.join(ROOT, 'build', 'maps', 'outdoor.pmtiles')
COUNTRY = '34.2,29.45,35.95,33.35'
JOBS = max(1, min(12, (os.cpu_count() or 4) // 2))
MARGIN = 0.04                                                    # degrees of heights around a square: more than the filters reach
UA = {'User-Agent': 'offline-map-builder/1.0'}
ZOOMS = range(10, 16)
STEP = {15: (10, 50), 14: (20, 100), 13: (50, 200), 12: (100, 500)}       # contour lines, index lines (m)
GRID = {15: 33, 14: 65, 13: 129, 12: 129, 11: 129, 10: 129}               # relief samples per tile side
COLORS = ('red', 'blue', 'green', 'black', 'orange', 'purple', 'yellow')

QUERY = '''[out:json][timeout:170][bbox:{s},{w},{n},{e}];
(relation[route~"^(hiking|foot|walking)$"];)->.r; way(r.r)->.rw;
way[highway]["osmc:symbol"]->.a; way[highway][colour]->.b;
.r out body; (.rw;.a;.b;)->.w; .w out tags geom;
(nwr[natural~"^(spring|cave_entrance|peak|hot_spring)$"];nwr[tourism~"^(viewpoint|camp_site|picnic_site)$"];
nwr[historic~"^(ruins|archaeological_site|castle)$"];nwr[amenity=drinking_water];nwr[waterway=waterfall];);
out tags center;'''


def fetch(url, path, data=None, tries=5):
    """Downloads once; None = the server has no such file."""
    for k in range(tries):
        if os.path.exists(path): return path
        try:
            print('download', os.path.basename(path), flush=True)
            with urllib.request.urlopen(urllib.request.Request(url, data, UA), timeout=200) as r: b = r.read()
            if data and b'"remark"' in b[-600:]: raise OSError('incomplete answer: %s' % b[-300:].decode('utf-8', 'replace'))
            open(path + '.part', 'wb').write(b)
            os.replace(path + '.part', path)
        except OSError as e:
            if isinstance(e, urllib.error.HTTPError) and e.code == 404: return None
            if k == tries - 1: raise
            print('  %s: %s, again in %d s' % (os.path.basename(path), e, 20 * (k + 1)), flush=True)
            time.sleep(20 * (k + 1))
    return path


# ---- heights -------------------------------------------------------------------------------------------
def read_dem(path):
    """Copernicus GLO-30 GeoTIFF: one band float32, tiled, deflate, floating point predictor."""
    b = open(path, 'rb').read()
    o, = struct.unpack_from('<I', b, 4)
    tag = {}
    for i in range(struct.unpack_from('<H', b, o)[0]):
        t, ty, n, v = struct.unpack_from('<HHII', b, o + 2 + 12 * i)
        if ty in (3, 4):
            size = 2 * n if ty == 3 else 4 * n
            tag[t] = struct.unpack_from('<%d%s' % (n, 'H' if ty == 3 else 'I'), b, o + 10 + 12 * i if size <= 4 else v)
    w, h, tw = tag[256][0], tag[257][0], tag[322][0]
    assert tag[259][0] in (8, 32946) and tag[317][0] == 3 and tag[258][0] == 32
    a = np.zeros((h, w), np.float32)
    for k, (off, ln) in enumerate(zip(tag[324], tag[325])):
        t = np.frombuffer(zlib.decompress(b[off:off + ln]), np.uint8).reshape(tw, tw * 4)
        t = np.cumsum(t, axis=1, dtype=np.uint8).reshape(tw, 4, tw)
        v = t.transpose(0, 2, 1).copy().view('>f4')[:, :, 0]
        y, x = (k // math.ceil(w / tw)) * tw, (k % math.ceil(w / tw)) * tw
        a[y:y + tw, x:x + tw] = v[:h - y, :w - x]
    return a


def dem_file(la, lo):                                            # None = all sea
    name = 'Copernicus_DSM_COG_10_N%02d_00_E%03d_00_DEM' % (la, lo)
    return fetch(f'https://copernicus-dem-30m.s3.amazonaws.com/{name}/{name}.tif', os.path.join(WORK, name + '.tif'))


def degrees(area):                                               # the 1 x 1 degree files an area needs
    w, s, e, n = area[0] - MARGIN, area[1] - MARGIN, area[2] + MARGIN, area[3] + MARGIN
    return [(la, lo) for la in range(math.floor(s), math.ceil(n)) for lo in range(math.floor(w), math.ceil(e))]


def height_grid(la, lo):                                         # unpacked once, then read in parts by every process
    p = os.path.join(WORK, 'h_%02d_%03d.npy' % (la, lo))
    if not os.path.exists(p):
        f = dem_file(la, lo)
        np.save(p[:-4] + '.tmp.npy', read_dem(f) if f else np.zeros((3600, 3600), np.float32))
        os.replace(p[:-4] + '.tmp.npy', p)
    return p


def load_heights(area):
    """Heights of the area and MARGIN around it: array, west, north, samples per degree."""
    d = degrees(area)
    y1, x0 = max(d)[0] + 1, d[0][1]
    r0, r1 = round((y1 - area[3] - MARGIN) * 3600), round((y1 - area[1] + MARGIN) * 3600)
    c0, c1 = round((area[0] - MARGIN - x0) * 3600), round((area[2] + MARGIN - x0) * 3600)
    out = np.zeros((r1 - r0, c1 - c0), np.float32)
    for la, lo in d:
        r, c = (y1 - 1 - la) * 3600, (lo - x0) * 3600
        a, b, e, f = max(r0, r), min(r1, r + 3600), max(c0, c), min(c1, c + 3600)
        if a < b and e < f: out[a - r0:b - r0, e - c0:f - c0] = np.load(height_grid(la, lo), mmap_mode='r')[a - r:b - r, e - c:f - c]
    return out, x0 + c0 / 3600, y1 - r0 / 3600, 3600


# ---- tiles ---------------------------------------------------------------------------------------------
def world(lon, lat):                                             # 0..1, web mercator
    s = np.sin(np.radians(lat))
    return (np.asarray(lon) + 180) / 360, 0.5 - np.log((1 + s) / (1 - s)) / (4 * math.pi)


def unworld(x, y):
    return x * 360 - 180, np.degrees(np.arctan(np.sinh(math.pi * (1 - 2 * y))))


def vi(n):
    o = bytearray()
    while n > 127: o.append(n & 127 | 128); n >>= 7
    o.append(n)
    return bytes(o)


def msg(field, b): return vi(field << 3 | 2) + vi(len(b)) + b


class Layer:
    def __init__(self, name): self.name, self.vals, self.feats = name, {}, []

    def add(self, typ, parts, kind, name=None):
        tags = [0, self.vals.setdefault(kind, len(self.vals))]
        if name: tags += [1, self.vals.setdefault(name, len(self.vals))]
        g, cx, cy = bytearray(), 0, 0
        zz = lambda v: vi(v << 1 if v >= 0 else (-v << 1) - 1)
        for p in parts:
            q = [(int(round(x)), int(round(y))) for x, y in p]
            q = [q[0]] + [b for a, b in zip(q, q[1:]) if a != b]
            if typ == 2 and len(q) < 2: continue
            for i, (x, y) in enumerate(q):
                if i == 0: g += vi(1 | 1 << 3)
                elif i == 1: g += vi(2 | (len(q) - 1) << 3)
                g += zz(x - cx) + zz(y - cy)
                cx, cy = x, y
        if g: self.feats.append(msg(2, msg(2, b''.join(map(vi, tags))) + vi(3 << 3) + vi(typ) + msg(4, bytes(g))))

    def bytes(self):
        if not self.feats: return b''
        b = vi(15 << 3) + vi(2) + msg(1, self.name.encode()) + b''.join(self.feats) + msg(3, b'kind') + msg(3, b'name')
        return msg(3, b + b''.join(msg(4, msg(1, v.encode())) for v in self.vals) + vi(5 << 3) + vi(4096))


USED = (b'earth', b'landuse', b'landcover', b'water', b'buildings', b'roads', b'places')


def used_layers(b):
    """The street map tile without the layers NAV-1 does not draw."""
    o, i = b'', 0
    while i < len(b):
        k, j = mvtlib.varint(b, i)
        n, j = mvtlib.varint(b, j)
        if any(msg(1, u) in b[j:j + 24] for u in USED): o += b[i:j + n]
        i = j + n
    return o


def write_pmtiles(path, tiles, area):
    ids = sorted(tiles)
    data, entries, seen = bytearray(), [], {}
    for i in ids:
        b = tiles[i]
        if b not in seen: seen[b] = len(data); data += b
        entries.append((i, 1, len(b), seen[b]))

    def directory(e):                                            # entries: id, run length (0 = leaf directory), length, offset
        d = vi(len(e)) + b''.join(vi(b[0] - a) for a, b in zip([0] + [x[0] for x in e], e)) + b''.join(vi(x[1]) for x in e)
        return gzip.compress(d + b''.join(vi(x[2]) for x in e) + b''.join(vi(x[3] + 1) for x in e), 9, mtime=0)
    root, leaves = directory(entries), bytearray()
    if len(root) > 16000:
        top = []
        for k in range(0, len(entries), 4096):
            d = directory(entries[k:k + 4096])
            top.append((entries[k][0], 0, len(d), len(leaves)))
            leaves += d
        root = directory(top)
    meta = gzip.compress(json.dumps({'name': 'NAV-1 outdoor', 'attribution': '(c) OpenStreetMap contributors; Copernicus DEM GLO-30'}).encode())
    e7 = [int(v * 1e7) for v in area]
    m = 127 + len(root)
    h = b'PMTiles\x03' + struct.pack('<11Q', 127, len(root), m, len(meta), m + len(meta), len(leaves), m + len(meta) + len(leaves), len(data), len(ids), len(ids), len(seen))
    h += struct.pack('<6B4iB2i', 1, 2, 2, 1, ZOOMS[0], ZOOMS[-1], *e7, 13, (e7[0] + e7[2]) // 2, (e7[1] + e7[3]) // 2)
    with open(path + '.part', 'wb') as f:
        for b in (h, root, meta, leaves, data): f.write(b)
    os.replace(path + '.part', path)


# ---- OpenStreetMap -------------------------------------------------------------------------------------
def load_osm(area):
    els, have, south = [], set(), area[1]
    while south < area[3]:                                       # in strips of one degree: a country is too much for one question
        north = min(area[3], south + 1)
        p = os.path.join(WORK, 'osm_%g_%g_%g_%g.json' % (area[0], south, area[2], north))
        q = QUERY.format(w=area[0], s=south, e=area[2], n=north)
        with open(fetch('https://overpass-api.de/api/interpreter', p, urllib.parse.urlencode({'data': q}).encode()), encoding='utf-8') as f:
            for e in json.load(f)['elements']:
                if (e['type'], e['id']) not in have: have.add((e['type'], e['id'])); els.append(e)
        south = north
    first = lambda s: next((c for c in (s or '').replace(':', ';').split(';') if c in COLORS), None)
    of = {}                                                      # way -> colour of its route; local routes win over long ones
    rank = {'lwn': 0, 'rwn': 1, 'nwn': 2}
    rel = [e for e in els if e['type'] == 'relation' and 'members' in e]
    for r in sorted(rel, key=lambda r: -rank.get(r['tags'].get('network'), 0)):
        c = first(r['tags'].get('osmc:symbol')) or first(r['tags'].get('colour'))
        for m in r['members']:
            if c and m['type'] == 'way': of[m['ref']] = c
    lines, pois = collections.defaultdict(list), []
    for e in els:
        t = e.get('tags', {})
        if e['type'] == 'way' and 'geometry' in e:
            c = first(t.get('colour')) or first(t.get('osmc:symbol')) or of.get(e['id'])
            pts = [(g['lon'], g['lat']) for g in e['geometry'] if g]
            if c and len(pts) > 1: lines[c].append(LineString(pts))
        elif 'members' not in e:
            pos = e if e['type'] == 'node' else e.get('center')
            kind = {'spring': 'spring', 'hot_spring': 'spring', 'cave_entrance': 'cave', 'peak': 'peak'}.get(t.get('natural')) or \
                {'viewpoint': 'view', 'camp_site': 'camp', 'picnic_site': 'camp'}.get(t.get('tourism')) or \
                ('ruins' if 'historic' in t else 'fall' if t.get('waterway') == 'waterfall' else 'tap' if t.get('amenity') == 'drinking_water' else None)
            if pos and kind: pois.append((kind, t.get('name:he') or t.get('name'), pos['lon'], pos['lat']))
    return {c: linemerge(MultiLineString(v)) if len(v) > 1 else v[0] for c, v in lines.items()}, pois


def parts_of(g):
    if g.is_empty: return []
    if g.geom_type == 'LineString': return [g]
    return [p for p in getattr(g, 'geoms', []) if p.geom_type == 'LineString']


_osm = None


def start_worker(trails, pois):
    global _osm
    _osm = trails, pois


def build_square(args):
    """All tiles inside one zoom 10 tile that the area touches: {tile id: gzip bytes}"""
    bx, by, area = args
    trails, pois = _osm
    (lo0, la0), (lo1, la1) = unworld(bx / 1024, by / 1024), unworld((bx + 1) / 1024, (by + 1) / 1024)
    hgt, west, north, per = load_heights((lo0, la1, lo1, la0))
    near = box(lo0 - .01, la1 - .01, lo1 + .01, la0 + .01)
    trails = {c: [q for g in parts_of(t) if g.intersects(near) for q in parts_of(g.intersection(near))] for c, t in trails.items()}
    pois = [p for p in pois if lo0 <= p[2] <= lo1 and la1 <= p[3] <= la0]
    base = mvtlib.PMTiles(BASE)
    base_dir = {}
    plain_dir = base._dir
    base._dir = lambda o, l: base_dir[(o, l)] if (o, l) in base_dir else base_dir.setdefault((o, l), plain_dir(o, l))

    # relief: light from the north-west, slopes exaggerated a little
    def shade(sigma):
        z = gaussian_filter(hgt, sigma)
        m = 111320 / per
        gy = np.gradient(z, axis=0) / m
        gx = np.gradient(z, axis=1) / (m * np.cos(np.radians(north - np.arange(z.shape[0]) / per)))[:, None]
        k = 2.0
        nz = 1 / np.sqrt(1 + (k * gx) ** 2 + (k * gy) ** 2)
        lit = (-k * gx * -0.5 + -k * gy * -0.5 + 0.7071) * nz         # sun: azimuth 315, 45 degrees high (rows go south)
        return np.clip(128 + (lit - 0.7071) * 200, 0, 255)

    tiles = {}
    for z in ZOOMS:
        n, f = 1 << z, 1 << (z - 10)
        (x0, y0), (x1, y1) = world(area[0], area[3]), world(area[2], area[1])
        X = range(max(int(x0 * n), bx * f), min(int(x1 * n), bx * f + f - 1) + 1)
        Y = range(max(int(y0 * n), by * f), min(int(y1 * n), by * f + f - 1) + 1)
        to_tile = lambda lon, lat: tuple(v * n * 4096 for v in world(lon, lat))
        spacing = 360 / n / (GRID[z] - 1) * per                    # relief samples: how many height samples apart
        sh = shade(max(0.8, spacing * 0.5))
        lines, info = [], []
        if z in STEP and hgt.max() > hgt.min():
            up = 3 if z == 15 else 1
            sm = gaussian_filter(hgt, 1.3 if z == 15 else 1.8 if z == 14 else 4 if z == 13 else 8)
            sm = resample(sm, up, order=3, grid_mode=False) if up > 1 else sm
            ny, nx = sm.shape
            lon = west + np.linspace(0, hgt.shape[1] - 1, nx) / per
            lat = north - np.linspace(0, hgt.shape[0] - 1, ny) / per
            gx, gy = to_tile(lon, lat)
            gen = contour_generator(gx, gy, sm, line_type=LineType.Separate)
            st, idx = STEP[z]
            shore = to_tile(35.1, 32)[0]                             # west of it, height 0 is the beach
            for v in range(math.floor(sm.min() / st) * st, math.ceil(sm.max() / st) * st + 1, st):
                for l in gen.lines(v + 0.01):
                    if len(l) < 3 or (v == 0 and l[:, 0].min() < shore): continue
                    g = LineString(l)
                    if g.length < 500: continue                      # specks: a tree, a building
                    lines.append(g.simplify(5)); info.append(v)
        tree = STRtree(lines) if lines else None
        tr = {c: [LineString(np.column_stack(to_tile(*np.array(p.coords).T))).simplify(4) for p in g] for c, g in trails.items()} if z >= 11 else {}
        for ty in Y:
            for tx in X:
                ox, oy = tx * 4096, ty * 4096
                cut = box(ox - 48, oy - 48, ox + 4144, oy + 4144)
                rel = lambda g: [[(x - ox, y - oy) for x, y in p.coords] for p in parts_of(g)]
                cl, tl, pl = Layer('contours'), Layer('trails'), Layer('spots')
                if tree is not None:
                    lv = collections.defaultdict(list)
                    for i in tree.query(cut): lv[info[i]] += rel(lines[i].intersection(cut))
                    for v, p in lv.items():
                        if p: cl.add(2, p, 'index' if v % idx == 0 else 'line', str(v) if v % idx == 0 else None)
                for c, ls in tr.items():
                    p = [q for g in ls if g.intersects(cut) for q in rel(g.intersection(cut))]
                    if p: tl.add(2, p, c)
                for kind, name, lo, la in pois:
                    if z < 13 or (z < 15 and not name): continue
                    x, y = to_tile(lo, la)
                    if ox <= x < ox + 4096 and oy <= y < oy + 4096: pl.add(1, [[(x - ox, y - oy)]], kind, name)
                m = GRID[z]
                u = np.linspace(0, 1, m)
                lo, la = unworld((tx + u) / n, (ty + u) / n)
                rr, cc = np.meshgrid((north - la) * per, (lo - west) * per, indexing='ij')
                g = map_coordinates(sh, [rr, cc], order=1, mode='nearest')
                g = (np.round(g / 4) * 4).clip(0, 252).astype(np.uint8)
                more = cl.bytes() + tl.bytes() + pl.bytes()
                if (g != 128).any(): more += msg(15, bytes([m]) + g.tobytes())
                if more: tiles[mvtlib.tile_id(z, tx, ty)] = gzip.compress(used_layers(base.get(z, tx, ty) or b'') + more, 9, mtime=0)
    return tiles


def main():
    t0 = time.time()
    area = [float(v) for v in (sys.argv[1] if len(sys.argv) > 1 else COUNTRY).split(',')]
    os.makedirs(WORK, exist_ok=True)
    (x0, y0), (x1, y1) = world(area[0], area[3]), world(area[2], area[1])
    squares = [(x, y, area) for y in range(int(y0 * 1024), int(y1 * 1024) + 1) for x in range(int(x0 * 1024), int(x1 * 1024) + 1)]
    (lo0, la0), (lo1, la1) = unworld(int(x0 * 1024) / 1024, int(y0 * 1024) / 1024), unworld((int(x1 * 1024) + 1) / 1024, (int(y1 * 1024) + 1) / 1024)
    with ThreadPoolExecutor(5) as th:
        osm = th.submit(load_osm, area)
        list(th.map(lambda d: height_grid(*d), degrees((lo0, la1, lo1, la0))))
        trails, pois = osm.result()
    print('trails km:', {c: round(g.length * 100) for c, g in trails.items()}, '| points:', dict(collections.Counter(p[0] for p in pois)),
          '| %.0f s' % (time.time() - t0), flush=True)
    tiles = {}
    with ProcessPoolExecutor(min(JOBS, len(squares)), initializer=start_worker, initargs=(trails, pois)) as pool:
        for k, f in enumerate(as_completed([pool.submit(build_square, q) for q in squares]), 1):
            tiles.update(f.result())
            print('square %d of %d: %d tiles, %.0f MB, %.0f s' % (k, len(squares), len(tiles), sum(map(len, tiles.values())) / 1e6, time.time() - t0), flush=True)
    write_pmtiles(OUT, tiles, area)
    print(OUT, '%.1f MB' % (os.path.getsize(OUT) / 1e6))


if __name__ == '__main__': main()
