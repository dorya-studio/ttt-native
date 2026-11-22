#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Read an rt-boot input record (--record) as Tekken notation, frame by frame.

The record ("rt-boot-input 2": "VBLANK P1 P2" hex rt::pad::Button masks at every change) is what
the game read at each VBLANK. This prints a pad's direction (numpad and notation, as the fighter
facing right would see it; --flip for the fighter on the right) and its buttons (TTT's default
layout: Square 1 = LP, Triangle 2 = RP, Cross 3 = LK, Circle 4 = RK) per VBLANK, so a motion such
as Kazuya's f,n,d,df+2 can be read off. With --log (an rt-boot --input-log file of the same run)
each read also lists the devices' changes since the previous read (SDL's ms before the read): a
direction that came and went between two reads is shown there, not in the frame.

  input_record.py frames REC --from VB --to VB [--pad 2] [--flip] [--log LOG]
  input_record.py presses REC [--button 2] [--before 8] [--flip] [--from VB --to VB]
      one line per new press of the button: the frames before it and the press, e.g.
      "4012: f n d df+2" (the game's history takes one entry per VBLANK, like these)
  input_record.py ewgf REC [--flip] [--window 14]
      one line per press of 2 after f..d: 'ok' (2 at the first df frame, what TTT wants),
      'early N' (2 on d, N frames before df), 'late N', 'no d', 'no df', and the counts

The game's own SOCD rule (its input code at 0x358920): up+down cancel to no vertical, left+right to no
horizontal, per axis, before its history; shown as such (a '!' marks a frame where it applied).
"""
import argparse
import sys

UP, RIGHT, DOWN, LEFT = 0x0010, 0x0020, 0x0040, 0x0080
BUTTONS = [(0x8000, "1"), (0x1000, "2"), (0x4000, "3"), (0x2000, "4")]
OTHERS = [(0x0400, "L1"), (0x0800, "R1"), (0x0100, "L2"), (0x0200, "R2"), (0x0008, "St"), (0x0001, "Sel")]
NUMPAD = {(0, 0): 5, (1, 0): 6, (-1, 0): 4, (0, 1): 8, (0, -1): 2, (1, 1): 9, (-1, 1): 7, (1, -1): 3, (-1, -1): 1}
NOTATION = {5: "n", 6: "f", 4: "b", 8: "u", 2: "d", 9: "uf", 7: "ub", 3: "df", 1: "db"}


def load(path):
    """[(vblank, p1, p2)] in file order (a later line of the same VBLANK wins)."""
    ev = []
    two = False
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("rt-boot-input 2"):
                two = True
            if not line[:1].isdigit():
                continue
            parts = line.split()
            p2 = int(parts[2], 16) if two and len(parts) > 2 else 0
            ev.append((int(parts[0]), int(parts[1], 16), p2))
    ev.sort(key=lambda e: e[0])
    return ev


def states(ev, first, last, pad):
    """{vblank: buttons} for first..last (the state holds from its VBLANK on)."""
    out = {}
    cur = 0
    i = 0
    for vb in range(first, last + 1):
        while i < len(ev) and ev[i][0] <= vb:
            cur = ev[i][pad]
            i += 1
        out[vb] = cur
    return out


def direction(b, flip=False):
    """(numpad, socd_applied) as the game's history sees it (its SOCD rule, facing right)."""
    h = (1 if b & RIGHT else 0) - (1 if b & LEFT else 0)
    v = (1 if b & UP else 0) - (1 if b & DOWN else 0)
    socd = (b & (LEFT | RIGHT)) == (LEFT | RIGHT) or (b & (UP | DOWN)) == (UP | DOWN)
    if flip:
        h = -h
    return NUMPAD[(h, v)], socd


def notation(b, flip=False):
    n, socd = direction(b, flip)
    s = NOTATION[n]
    btn = "+".join(name for m, name in BUTTONS if b & m)
    if btn:
        s += "+" + btn
    other = " ".join(name for m, name in OTHERS if b & m)
    if other:
        s += " " + other
    return s + ("!" if socd else "")


def load_log(path):
    """{vblank: [(ms_before_read, state)]} from an --input-log file (read lines 'r' and 'v')."""
    out = {}
    pending = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            p = line.split()
            if not p:
                continue
            if p[0] == "e" and len(p) >= 3:
                pending.append((int(p[1]), int(p[2], 16)))
            elif p[0] in ("r", "v") and len(p) >= 5:
                ms = int(p[2])
                out.setdefault(int(p[1]), []).extend((ms - t, s) for t, s in pending)
                pending = []
    return out


def last_vblank(ev):
    return ev[-1][0] if ev else 0


def cmd_frames(a):
    ev = load(a.record)
    pad = 2 if a.pad == 2 else 1
    last = a.to if a.to is not None else last_vblank(ev)
    st = states(ev, a.first, last, pad)
    log = load_log(a.log) if a.log else {}
    prev = None
    for vb in range(a.first, last + 1):
        b = st[vb]
        if a.changes and b == prev and vb not in log:
            continue
        n, _ = direction(b, a.flip)
        line = f"{vb:7d}  {n}  {notation(b, a.flip):<14s} {b:04x}"
        if vb in log:
            line += "   events: " + ", ".join(f"-{d}ms {notation(s, a.flip)}" for d, s in log[vb])
        print(line)
        prev = b


def cmd_presses(a):
    ev = load(a.record)
    pad = 2 if a.pad == 2 else 1
    mask = dict((name, m) for m, name in BUTTONS)[a.button]
    first = max(0, a.first - a.before)
    last = a.to if a.to is not None else last_vblank(ev) + 1
    st = states(ev, first, last, pad)
    for vb in range(max(a.first, first + 1), last + 1):
        if st[vb] & mask and not st[vb - 1] & mask:
            seq = [notation(st[v], a.flip).split(" ")[0] for v in range(max(first, vb - a.before), vb + 1)]
            print(f"{vb:7d}: " + " ".join(seq))


def ewgf_class(seq):
    """The timing of an f,n,d,df+2 attempt: `seq` is the numpad directions from the frame of the last
    f before the press up to 3 frames after it, the press at index `k` given as seq[1]. TTT wants 2
    at the first df frame after d: 'ok'; 'early' (2 on d, N frames
    before df), 'late N' (N frames after the first df), 'no d' (f straight to df), 'no df'."""
    dirs, k = seq
    d = next((j for j in range(1, len(dirs)) if dirs[j] == 2), None)
    if d is None:
        return "no d" if 3 in dirs[1:] else None
    df = next((j for j in range(d + 1, len(dirs)) if dirs[j] == 3), None)
    if k < d:
        return None
    if df is None:
        return "no df"
    if df == k:
        return "ok"
    return f"early {df - k}" if k < df else f"late {k - df}"


def cmd_ewgf(a):
    """One line per new press of 2 after f..d (either facing unless --flip): its class and frames."""
    ev = load(a.record)
    pad = 2 if a.pad == 2 else 1
    last = last_vblank(ev) + 4
    st = states(ev, 0, last, pad)
    counts = {}
    for vb in range(1, last - 3):
        if not (st[vb] & 0x1000 and not st[vb - 1] & 0x1000):
            continue
        for flip in ((a.flip,) if a.flip else (False, True)):
            dirs = {v: direction(st[v], flip)[0] for v in range(max(0, vb - a.window), vb + 4)}
            f = next((v for v in range(vb, max(0, vb - a.window) - 1, -1) if dirs[v] == 6), None)
            if f is None:
                continue
            seq = [dirs[v] for v in range(f, vb + 4)]
            if not set(seq[: vb - f + 1]) <= {6, 5, 2, 3}:
                continue
            c = ewgf_class((seq, vb - f))
            if c is None:
                continue
            counts[c] = counts.get(c, 0) + 1
            notes = " ".join(NOTATION[n] for n in seq[: vb - f + 1]) + "+2"
            print(f"{vb:7d}: {c:<8s} {notes}{' (flip)' if flip else ''}")
            break
    total = sum(counts.values())
    print("attempts %d: %s" % (total, ", ".join(f"{k} {v}" for k, v in sorted(counts.items()))))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("ewgf")
    p.add_argument("record")
    p.add_argument("--pad", type=int, default=1, choices=(1, 2))
    p.add_argument("--flip", action="store_true", help="only the fighter facing left")
    p.add_argument("--window", type=int, default=14, help="frames back from the press to look for f")
    for name in ("frames", "presses"):
        p = sub.add_parser(name)
        p.add_argument("record")
        p.add_argument("--from", dest="first", type=int, default=0)
        p.add_argument("--to", type=int, default=None)
        p.add_argument("--pad", type=int, default=1, choices=(1, 2))
        p.add_argument("--flip", action="store_true", help="the fighter faces left (stands on the right)")
        if name == "frames":
            p.add_argument("--log", help="the run's --input-log file")
            p.add_argument("--changes", action="store_true", help="only the frames that changed")
        else:
            p.add_argument("--button", default="2", choices=("1", "2", "3", "4"))
            p.add_argument("--before", type=int, default=8)
    a = ap.parse_args(argv)
    if a.cmd == "frames":
        cmd_frames(a)
    elif a.cmd == "ewgf":
        cmd_ewgf(a)
    else:
        cmd_presses(a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
