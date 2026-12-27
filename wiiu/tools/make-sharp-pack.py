"""Redraws the game's font sheets and flat menu/map icons at a higher resolution -> sharp.bin (next to the wuhb).

Input is the player's own copy of the game (mn/mnu4.HIP) and the two 256x256 font sheets the game builds in memory
(raw RGBA, written to texdump/ by a run with sharp_dump.flag). The result is game art: keep it local, never publish it.
The method (Lanczos enlarged outline, flat colour regions) follows FrightWorks' sharp_font.cpp (GPL-3.0).

usage: make-sharp-pack.py <game files folder> <texdump folder> <sharp.bin> [preview.png]
"""
import glob, os, struct, sys, zlib
import numpy as np

FONT_SCALE = 3
ICONS = {'arrow_6': 3, 'token_icon': 3, 'paws_map': 3, 'paws_corner': 3, 'SD_tag_map': 3, 'mnu4_skull_key_off': 3,
         'SD_tag_2': 4, 'warp_icon': 3, 'scooby_head_BG': 3}
ICON_PREFIXES = {'roomD_': 3, 'roomL_': 3}


def assets(path):
    d = open(path, 'rb').read(); out = []
    def walk(o, e):
        while o + 8 <= e:
            t = d[o:o+4]; n = struct.unpack('>I', d[o+4:o+8])[0]
            if t in (b'PACK', b'DICT', b'ATOC', b'LTOC', b'STRM'): walk(o + 8, o + 8 + n)
            elif t == b'AHDR':
                _, ty, of, sz = struct.unpack('>I4sII', d[o+8:o+24]); a = o + 44
                out.append((ty, d[a:d.index(b'\0', a)].decode('latin-1'), d[of:of+sz]))
            o += 8 + n
    walk(0, len(d)); return out


def decode(b):
    """RenderWare GameCube texture (RGBA8 or RGB5A3, one level) -> RGBA array."""
    w, h, depth, levels, fmt = struct.unpack('>HHBBB', b[144:151]); size = struct.unpack('>I', b[156:160])[0]; p = b[160:160+size]
    if levels != 1 or (fmt, size) not in ((6, w*h*4), (5, w*h*2)): raise ValueError(f'unknown texture layout: format {fmt}, {size} bytes')
    if size == w*h*4:
        t = np.frombuffer(p, np.uint8).reshape(h//4, w//4, 2, 4, 4, 2)
        ar, gb = t[:, :, 0], t[:, :, 1]
        t = np.stack([ar[..., 1], gb[..., 0], gb[..., 1], ar[..., 0]], -1)
    else:
        v = np.frombuffer(p, '>u2').astype(np.int32).reshape(h//4, w//4, 4, 4)
        c5 = lambda x: x*255//31  # as the port's decoder rounds
        a3 = (v >> 12) & 7
        solid = np.stack([c5((v >> 10) & 31), c5((v >> 5) & 31), c5(v & 31), v*0+255], -1)
        clear = np.stack([((v >> 8) & 15)*17, ((v >> 4) & 15)*17, (v & 15)*17, a3*255//7], -1)
        t = np.where((v & 0x8000)[..., None] != 0, solid, clear)
    return t.transpose(0, 2, 1, 3, 4).reshape(h, w, 4).astype(np.uint8)


def fnv(data):
    h = 0xCBF29CE484222325
    for c in data: h = ((h ^ c) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def taps(n, s):
    u = (np.arange(n*s) + .5)/s - .5; f = np.floor(u).astype(int) - 2
    k = f[:, None] + np.arange(6); x = u[:, None] - k
    w = np.where(np.abs(x) < 3, np.sinc(x)*np.sinc(x/3), 0); w /= w.sum(1, keepdims=True)
    m = np.zeros((n*s, n)); np.add.at(m, (np.repeat(np.arange(n*s), 6), np.clip(k, 0, n-1).ravel()), w.ravel())
    return m


def enlarge(f, s): return taps(f.shape[0], s) @ f @ taps(f.shape[1], s).T


def gradient(f):
    p = np.pad(f, 1, 'edge')
    return np.maximum(np.hypot(.5*(p[1:-1, 2:] - p[1:-1, :-2]), .5*(p[2:, 1:-1] - p[:-2, 1:-1])), 1e-4)


def bilinear(f, s):
    h, w = f.shape[:2]
    def m(n):
        u = np.clip((np.arange(n*s) + .5)/s - .5, 0, n-1); a = u.astype(int); b = np.minimum(a+1, n-1); r = np.zeros((n*s, n))
        i = np.arange(n*s); np.add.at(r, (i, a), 1-(u-a)); np.add.at(r, (i, b), u-a); return r
    return np.einsum('yi,xj,ij...->yx...', m(h), m(w), f, optimize=True)


def sharpen_font(img, s):
    v = enlarge(img[..., 3]/255., s)
    return np.rint(np.clip(.5 + (v-.5)/gradient(v), 0, 1)*255).astype(np.uint8)


def kmeans(X, K):
    m = X.mean(0); C = [X[((X-m)**2).sum(1).argmin()]]; near = np.full(len(X), np.inf)
    while len(C) < K:
        near = np.minimum(near, ((X-C[-1])**2).sum(1)); C.append(X[near.argmax()])
    C = np.array(C)
    for _ in range(25):
        l = ((X[:, None]-C)**2).sum(2).argmin(1)
        for k in range(K):
            if (l == k).any(): C[k] = X[l == k].mean(0)
    return C, np.sqrt(((X-C[((X[:, None]-C)**2).sum(2).argmin(1)])**2).sum(1).mean())


def sharpen_flat(img, s):
    h, w = img.shape[:2]; P = img.astype(float); P[..., :3] *= P[..., 3:]/255; pad = np.pad(P, ((1, 1), (1, 1), (0, 0)), 'edge')
    diff = np.max([np.abs(P-q).max(2) for q in (pad[1:-1, 2:], pad[1:-1, :-2], pad[2:, 1:-1], pad[:-2, 1:-1])], 0)
    flat = P[diff < 20]
    if len(flat) <= 8: flat = P.reshape(-1, 4)
    for K in range(1, 9):
        C, rms = kmeans(flat, K)
        if rms < 10: break
    K = len(C); ok = np.ones((K, K), bool)
    for i in range(K):
        for j in range(K):
            d = C[i]-C[j]; L = max((d**2).sum(), 1e-6)
            for k in range(K):
                if k in (i, j): continue
                t = ((C[k]-C[j])*d).sum()/L
                if .1 < t < .9 and ((C[k]-(C[j]+t*d))**2).sum() < .0625*L: ok[i, j] = False
    X = P.reshape(-1, 4); dist = ((X[:, None]-C)**2).sum(2); order = dist.argsort(1, kind='stable'); M = np.zeros((len(X), K))
    n = np.arange(len(X)); M[n, order[:, 0]] = 1; best = dist[n, order[:, 0]] - 1
    for a in range(min(3, K)):
        for b in range(a+1, min(3, K)):
            ki, kj = order[:, a], order[:, b]; d = C[ki]-C[kj]; L = np.maximum((d**2).sum(1), 1e-6)
            t = np.clip(((X-C[kj])*d).sum(1)/L, 0, 1); r = ((X-(C[kj]+t[:, None]*d))**2).sum(1)
            use = (r < best) & ok[ki, kj]; best = np.where(use, r, best); u = n[use]
            M[u] = 0; M[u, ki[use]] = t[use]; M[u, kj[use]] = 1-t[use]
    M = M.reshape(h, w, K); big = np.stack([enlarge(M[..., k], s) for k in range(K)], -1)
    colour = []
    for k in range(K):  # shading inside a region: that region's own nearly pure texels, else its mean colour
        wk = np.clip((M[..., k]-.6)/.4, 0, 1); den = bilinear(wk, s); num = bilinear(P*wk[..., None], s)
        colour.append(np.where((den > .05)[..., None], num/np.maximum(den, 1e-9)[..., None], C[k]))
    colour = np.stack(colour, 2); o = np.argsort(-big, 2, kind='stable'); at = lambda z, k: np.take_along_axis(z, k[..., None], 2)[..., 0]
    pick = lambda k: np.take_along_axis(colour, k[..., None, None], 2)[..., 0, :]
    c1 = c2 = out = pick(o[..., 0])
    if K > 1:
        c2 = pick(o[..., 1]); margin = at(big, o[..., 0]) - at(big, o[..., 1])
        t = np.clip(.5 + margin/(2*gradient(margin)), .5, 1)[..., None]; out = c1*t + c2*(1-t)
    a = np.clip(out[..., 3], 0, 255)
    tint = np.where((a >= .5)[..., None], out, np.where((c1[..., 3] >= .5)[..., None], c1, c2))
    rgb = np.clip(tint[..., :3]*255/np.maximum(tint[..., 3:], 1e-3), 0, 255)
    return np.rint(np.concatenate([rgb, a[..., None]], 2)).astype(np.uint8)


def halve(img):
    f = img.astype(float); q = lambda z: (z[0::2, 0::2] + z[1::2, 0::2] + z[0::2, 1::2] + z[1::2, 1::2])/4
    if img.ndim == 2: return np.rint(q(f)).astype(np.uint8)
    a = q(f[..., 3]); p = np.stack([q(f[..., c]*f[..., 3]) for c in range(3)], -1); plain = np.stack([q(f[..., c]) for c in range(3)], -1)
    return np.rint(np.concatenate([np.where((a > 0)[..., None], p/np.maximum(a, 1e-9)[..., None], plain), a[..., None]], 2)).astype(np.uint8)


def main():
    files, dump, out = sys.argv[1:4]; items = []; seen = {}
    dumped = {os.path.basename(f)[2:18]: f for f in glob.glob(os.path.join(dump, 's_*.rgba'))}
    for key, f in sorted(dumped.items()):
        if not f.endswith('_256x256_f8.rgba'): continue
        img = np.fromfile(f, np.uint8).reshape(256, 256, 4)
        if (img[img[..., 3] > 0][:, :3] != 255).any(): continue
        assert '%016X' % fnv(img.tobytes()) == key
        items.append(('font ' + key[:4], int(key, 16), img, sharpen_font(img, FONT_SCALE)))
    assert len(items) == 2, 'expected the two font sheets in ' + dump
    mnu4 = [f for f in glob.glob(os.path.join(files, '**', '*'), recursive=True) if os.path.basename(f).lower() == 'mnu4.hip'][0]
    for ty, name, b in assets(mnu4):
        s = ICONS.get(name) or next((v for k, v in ICON_PREFIXES.items() if name.startswith(k)), 0)
        if ty != b'RWTX' or not s: continue
        img = decode(b); key = fnv(img.tobytes())
        if key in seen: print(f'  {name}: same picture as {seen[key]}'); continue
        seen[key] = name; items.append((name, key, img, sharpen_flat(img, s)))
        print(f'  {name}: {img.shape[1]}x{img.shape[0]} -> x{s}', '(matches the running game)' if '%016X' % key in dumped else '')
    head = struct.pack('>4sI', b'NSH1', len(items)); at = len(head) + 32*len(items); table = b''; data = b''
    for name, key, src, big in items:
        levels = [big, halve(big)]; levels.append(halve(levels[1])); blob = b''.join(l.tobytes() for l in levels)
        table += struct.pack('>QHHHHBBHIII', key, src.shape[1], src.shape[0], big.shape[1], big.shape[0], 1 if big.ndim == 3 else 0,
                             len(levels), 0, at + len(data), len(blob), zlib.crc32(blob)); data += blob
    open(out, 'wb').write(head + table + data); print(len(items), 'pictures,', round((at + len(data))/1e6, 1), 'MB')
    if len(sys.argv) > 4:
        sys.path.insert(0, os.path.dirname(os.path.abspath(sys.argv[4]))); rows = []
        for name, key, src, big in items[1:]:
            if big.ndim == 2: big = np.dstack([np.full(big.shape + (3,), 255, np.uint8), big])
            s = big.shape[0]//src.shape[0]; rows.append(np.concatenate([bilinear(src.astype(float), s).astype(np.uint8), big], 1)[:384, :1536])
        np.save(sys.argv[4], np.array(rows, dtype=object), allow_pickle=True)


main()
