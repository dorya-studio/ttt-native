#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The online lobby's text atlas (O3 phase B): signed distance fields of a TrueType font.

  ui_font_atlas.py FONT.ttf OUT_DIR [--weight Medium] [--size 2048] [--cell 56] [--em 46]
                   [--spread 5] [--extra "chars"] [--jobs N]

Writes OUT_DIR/uifont.png (RGB, three planes of SDF glyphs: each glyph lives in one channel of
one cell) and OUT_DIR/uifont.txt (the metrics rt-boot's lobby reads, runtime/host/tools/
lobby_font.h). The glyph set: printable ASCII, the 2,350 Hangul syllables of KS X 1001 (the
EUC-KR set), the 94 compatibility jamo (the IME shows them while a syllable is being composed),
Latin-1 punctuation and the symbols the screens use (arrows, the pad's face buttons, the check
mark). Glyphs the font lacks are left out (the lobby draws a box for them).

Each field is rendered at four times the cell's resolution with Pillow (the font's variable
weight set by name) and turned into distances by brute force against the outline's pixels:
a texel holds 0.5 + d / (2 * spread), d its distance to the outline in texels (positive inside).
Needs Pillow and numpy (a development dependency: python3 -m venv build/venv &&
build/venv/bin/pip install pillow numpy). The font and the atlas stay outside git (the font's
licence, OFL 1.1, goes beside it; the name "Noto" is a reserved font name, so a shipped atlas
is called "uifont", not Noto).
"""
import argparse
import concurrent.futures
import os
import sys

try:
    import numpy as np
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("ui_font_atlas.py: needs Pillow and numpy (build/venv/bin/pip install pillow numpy)")

SUPER = 4  # the rendering's resolution per atlas texel
SYMBOLS = "·←→↑↓◀▶◁▷○●△▲□■✕×✓…—–‘’“”•※★☆♪~"


def glyph_set(extra):
    cps = set(range(0x20, 0x7F))
    for hi in range(0xB0, 0xC9):  # KS X 1001 Hangul rows 16-40
        for lo in range(0xA1, 0xFF):
            try:
                cps.add(ord(bytes([hi, lo]).decode("euc-kr")))
            except UnicodeDecodeError:
                pass
    cps.update(range(0x3131, 0x318F))  # compatibility jamo
    cps.update(range(0xA1, 0x100))  # Latin-1 symbols and letters
    cps.update(ord(c) for c in SYMBOLS + extra)
    return sorted(cps)


_font = None
_args = None


def _init(font_path, weight, em):
    global _font
    _font = ImageFont.truetype(font_path, em * SUPER)
    try:
        _font.set_variation_by_name(weight)
    except Exception:
        pass


def sdf_of(cp, cell, spread):
    """(cp, None) when the font has no glyph, else (cp, (field u8 [h][w], x_off, y_off, advance))."""
    ch = chr(cp)
    f = _font
    adv = f.getlength(ch) / SUPER
    x0, y0, x1, y1 = f.getbbox(ch, anchor="ls")
    if cp != 0x20 and (x1 <= x0 or y1 <= y0):
        return cp, (np.zeros((1, 1), np.uint8), 0, 0, adv)
    if cp == 0x20:
        return cp, (np.zeros((1, 1), np.uint8), 0, 0, adv)
    pad = spread * SUPER
    # The atlas rectangle in texels (origin snapped to whole texels of the bbox).
    tx0 = (x0 - pad) // SUPER
    ty0 = (y0 - pad) // SUPER
    tx1 = -(-(x1 + pad) // SUPER)
    ty1 = -(-(y1 + pad) // SUPER)
    tw, th = min(cell, tx1 - tx0), min(cell, ty1 - ty0)
    W, H = tw * SUPER, th * SUPER
    img = Image.new("L", (W, H), 0)
    ImageDraw.Draw(img).text((-tx0 * SUPER, -ty0 * SUPER), ch, font=f, fill=255, anchor="ls")
    m = np.asarray(img) >= 128
    if not m.any():
        return cp, None
    # The outline's pixels: inside pixels with an outside 4-neighbour (and the reverse).
    pm = np.pad(m, 1, constant_values=False)
    inner = m & ~(pm[:-2, 1:-1] & pm[2:, 1:-1] & pm[1:-1, :-2] & pm[1:-1, 2:])
    outer = ~m & (pm[:-2, 1:-1] | pm[2:, 1:-1] | pm[1:-1, :-2] | pm[1:-1, 2:])
    by, bx = np.nonzero(inner | outer)
    edge = np.stack([bx + 0.5, by + 0.5], 1).astype(np.float32)
    # Sample points: the texel centres in the high-resolution picture.
    sy, sx = np.mgrid[0:th, 0:tw]
    pts = np.stack([(sx.ravel() + 0.5) * SUPER, (sy.ravel() + 0.5) * SUPER], 1).astype(np.float32)
    best = np.full(len(pts), np.inf, np.float32)
    for k in range(0, len(edge), 1024):
        e = edge[k:k + 1024]
        d = ((pts[:, None, :] - e[None, :, :]) ** 2).sum(2).min(1)
        np.minimum(best, d, out=best)
    dist = np.sqrt(best) / SUPER  # texels
    inside = m[np.minimum((sy.ravel() * SUPER + SUPER // 2), H - 1), np.minimum(sx.ravel() * SUPER + SUPER // 2, W - 1)]
    dist = np.where(inside, dist, -dist)
    v = np.clip(0.5 + dist / (2.0 * spread), 0.0, 1.0)
    field = np.round(v * 255).astype(np.uint8).reshape(th, tw)
    return cp, (field, int(tx0), int(ty0), adv)


def _work(item):
    cp, cell, spread = item
    return sdf_of(cp, cell, spread)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("font")
    ap.add_argument("out")
    ap.add_argument("--weight", default="Medium")
    ap.add_argument("--size", type=int, default=2048)
    ap.add_argument("--cell", type=int, default=56)
    ap.add_argument("--em", type=int, default=46)
    ap.add_argument("--spread", type=int, default=5)
    ap.add_argument("--extra", default="")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    cps = glyph_set(a.extra)
    per_row = a.size // a.cell
    capacity = per_row * per_row * 3
    if len(cps) > capacity:
        sys.exit(f"ui_font_atlas.py: {len(cps)} glyphs do not fit {capacity} cells")
    _init(a.font, a.weight, a.em)
    asc, desc = _font.getmetrics()
    planes = np.zeros((3, a.size, a.size), np.uint8)
    rows = []
    slot = 0
    missing = 0
    items = [(cp, a.cell, a.spread) for cp in cps]
    with concurrent.futures.ProcessPoolExecutor(a.jobs, initializer=_init, initargs=(a.font, a.weight, a.em)) as ex:
        for cp, g in ex.map(_work, items, chunksize=16):
            if g is None:
                missing += 1
                continue
            field, xo, yo, adv = g
            h, w = field.shape
            if cp == 0x20 or field.size == 1:
                rows.append(f"g {cp} 0 0 0 0 0 0 0 {adv:.3f}")
                continue
            plane, cell_i = divmod(slot, per_row * per_row)
            cy, cx = divmod(cell_i, per_row)
            x, y = cx * a.cell, cy * a.cell
            planes[plane, y:y + h, x:x + w] = field
            rows.append(f"g {cp} {plane} {x} {y} {w} {h} {xo} {yo} {adv:.3f}")
            slot += 1
    os.makedirs(a.out, exist_ok=True)
    Image.fromarray(np.stack(planes, 2), "RGB").save(os.path.join(a.out, "uifont.png"), optimize=True)
    with open(os.path.join(a.out, "uifont.txt"), "w", encoding="utf-8") as f:
        f.write("# uifont 1: the online lobby's SDF atlas (tools/ui_font_atlas.py); g codepoint plane x y w h "
                "x_off y_off advance (texels at the em size; offsets from the pen on the baseline)\n")
        f.write(f"atlas {a.size} {a.size} em {a.em} spread {a.spread} ascent {asc / SUPER:.3f} "
                f"descent {desc / SUPER:.3f} weight {a.weight}\n")
        f.write("\n".join(rows) + "\n")
    print(f"ui_font_atlas: {len(rows)} glyphs ({slot} in cells, {missing} missing in the font) -> {a.out}")


if __name__ == "__main__":
    main()
