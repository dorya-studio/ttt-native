# SPDX-License-Identifier: GPL-3.0-or-later
"""frames_compare.py REF_DIR TEST_DIR [--ranges A-B,C-D] [--diff OUT_DIR]

The in-game check (runtime/render/README.md): two rt-boot --frames folders of the same replay
(vNNNNNN.png each), the reference (e.g. --render pin in a reference build) and the frames under
test (--render native), compared pixel by pixel: the share of pixels whose channels all differ by at most 8
("within 8") per frame and over the ranges, the exact share, the worst frames.
Pictures of different sizes are compared at the reference's pixel centres (nearest). With --diff,
the frames below 99.9% get a diff picture (red: over 8). Prints numbers only; the frames are
game-derived (keep them in the work folder).
"""
import argparse
import os
import struct
import sys
import zlib


def read_png(path):
    d = open(path, 'rb').read()
    if d[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError(path + ': not a PNG')
    i, idat, w, h, ct = 8, b'', 0, 0, 2
    while i < len(d):
        n, = struct.unpack('>I', d[i:i + 4])
        t, c = d[i + 4:i + 8], d[i + 8:i + 8 + n]
        if t == b'IHDR':
            w, h, depth, ct = struct.unpack('>IIBB', c[:10])
            if depth != 8 or ct not in (2, 6):
                raise ValueError(path + ': only 8-bit RGB/RGBA')
        elif t == b'IDAT':
            idat += c
        i += 12 + n
    bpp = 3 if ct == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * bpp
    out = bytearray(w * h * 3)
    prev = bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        if f == 1:
            for x in range(bpp, stride):
                line[x] = (line[x] + line[x - bpp]) & 255
        elif f == 2:
            for x in range(stride):
                line[x] = (line[x] + prev[x]) & 255
        elif f == 3:
            for x in range(stride):
                a = line[x - bpp] if x >= bpp else 0
                line[x] = (line[x] + ((a + prev[x]) >> 1)) & 255
        elif f == 4:
            for x in range(stride):
                a = line[x - bpp] if x >= bpp else 0
                b = prev[x]
                c = prev[x - bpp] if x >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                line[x] = (line[x] + pr) & 255
        for x in range(w):
            out[(y * w + x) * 3:(y * w + x) * 3 + 3] = line[x * bpp:x * bpp + 3]
        prev = line
    return w, h, out


def write_png(path, w, h, rgb):
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw += rgb[y * w * 3:(y + 1) * w * 3]

    def chunk(t, c):
        return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c) & 0xffffffff)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                           chunk(b'IDAT', zlib.compress(bytes(raw), 6)) + chunk(b'IEND', b''))


def compare(a, b, diff):
    aw, ah, ap = a
    bw, bh, bp = b
    n = ok = ex = 0
    worst = 0
    for y in range(ah):
        by = min(bh - 1, (2 * y + 1) * bh // (2 * ah))
        for x in range(aw):
            bx = min(bw - 1, (2 * x + 1) * bw // (2 * aw))
            i, j = (y * aw + x) * 3, (by * bw + bx) * 3
            m = max(abs(ap[i] - bp[j]), abs(ap[i + 1] - bp[j + 1]), abs(ap[i + 2] - bp[j + 2]))
            n += 1
            ok += m <= 8
            ex += m == 0
            worst = max(worst, m)
            if diff is not None:
                if m > 8:
                    diff[i:i + 3] = b'\xff\x00\x00'
                else:
                    g = (ap[i] + ap[i + 1] + ap[i + 2]) // 12
                    diff[i:i + 3] = bytes((g, g, g))
    return n, ok, ex, worst


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ref')
    ap.add_argument('test')
    ap.add_argument('--ranges', default='')
    ap.add_argument('--diff', default='')
    o = ap.parse_args()
    ranges = []
    for r in filter(None, o.ranges.split(',')):
        a, b = r.split('-')
        ranges.append((int(a), int(b)))
    names = sorted(f for f in os.listdir(o.ref) if f.startswith('v') and f.endswith('.png'))
    tot = {}
    rows = []
    for f in names:
        vb = int(f[1:-4])
        rg = next((r for r in ranges if r[0] <= vb <= r[1]), None) if ranges else (0, 0)
        if rg is None:
            continue
        tp = os.path.join(o.test, f)
        if not os.path.exists(tp):
            print('missing %s' % f)
            continue
        a, b = read_png(os.path.join(o.ref, f)), read_png(tp)
        d = bytearray(len(a[2])) if o.diff else None
        n, ok, ex, worst = compare(a, b, d)
        rows.append((ok / n, vb, n, ok, ex, worst, b[0], b[1]))
        t = tot.setdefault(rg, [0, 0, 0, 0, 0])
        t[0] += n
        t[1] += ok
        t[2] += ex
        t[3] += 1
        t[4] += ok / n >= 0.999
        if o.diff and ok / n < 0.999:
            os.makedirs(o.diff, exist_ok=True)
            write_png(os.path.join(o.diff, 'd%06d.png' % vb), a[0], a[1], d)
    rows.sort()
    for r in rows[:10]:
        print('frame %d within8 %.4f%% exact %.4f%% max %d size %dx%d' % (r[1], 100 * r[3] / r[2], 100 * r[4] / r[2], r[5], r[6], r[7]))
    for rg, t in sorted(tot.items()):
        print('range %d-%d frames %d within8 %.4f%% exact %.4f%% frames_at_99.9 %d/%d' %
              (rg[0], rg[1], t[3], 100 * t[1] / max(1, t[0]), 100 * t[2] / max(1, t[0]), t[4], t[3]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
