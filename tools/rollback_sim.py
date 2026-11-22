#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Rollback prediction offline: how often a repeat-last-input prediction of the remote pad misses,
and how deep the rollbacks of a GGPO-style session would be, from rt-boot --record files.

  rollback_sim.py [--col 1|2|both] [--from VB] [--to VB] [--rtt MS,...] [--delay D,...]
                  [--jitter MS] [--seed N] FILE...

A record ("rt-boot-input 1|2", then "VBLANK P1 [P2]" at every change) is expanded to one input per
VBLANK. The chosen column is the remote player's. The model: both peers run at 59.94 frames/s in
phase (the session's time sync); the remote samples its pad at its frame f - delay and sends it at
once (every packet carries the unacknowledged history, so frame f's input is known with the first
later packet that arrives); a packet arrives one-way = rtt / 2 + |N(0, jitter)| ms later. At each
local frame t the inputs that have arrived are confirmed; if a confirmed input differs from the one
frame g was simulated with, the session rolls back to g and re-simulates g..t-1 (depth t - g),
predicting every unconfirmed frame with the last confirmed input.
"""

import argparse
import math
import random
import sys

FRAME_MS = 1001.0 / 60.0


def load(path, col):
    """The record as a list of (vblank, value) changes for column col (1 or 2)."""
    ev = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or line.startswith("rt-boot-input"):
                continue
            p = line.split()
            if len(p) < 2:
                continue
            vb = int(p[0])
            if col == 2 and len(p) < 3:
                return []
            ev.append((vb, int(p[col], 16)))
    return ev


def expand(ev, lo, hi):
    """One input per VBLANK lo..hi-1."""
    out = []
    cur = 0
    i = 0
    for vb in range(lo, hi):
        while i < len(ev) and ev[i][0] <= vb:
            cur = ev[i][1]
            i += 1
        out.append(cur)
    return out


def change_rate(x):
    if len(x) < 2:
        return 0.0, 0
    n = sum(1 for a, b in zip(x, x[1:]) if a != b)
    return n / (len(x) - 1), n


def simulate(x, rtt_ms, delay, jitter_ms, rng):
    """Rollback depths (one per rollback) and the frames that could not be predicted within the
    inputs known (none: prediction is unbounded here)."""
    n = len(x)
    # When each frame's own packet arrives (local ms), then with redundancy the earliest later packet.
    arr = [0.0] * n
    for f in range(n):
        arr[f] = (f - delay) * FRAME_MS + rtt_ms / 2.0 + abs(rng.gauss(0.0, jitter_ms))
    for f in range(n - 2, -1, -1):
        arr[f] = min(arr[f], arr[f + 1])
    used = [None] * n  # the input frame f was last simulated with
    depths = []
    conf = -1  # the last confirmed frame
    for t in range(n):
        now = t * FRAME_MS
        new_conf = conf
        while new_conf + 1 < n and arr[new_conf + 1] <= now:
            new_conf += 1
        if new_conf > conf:
            first_bad = None
            for g in range(conf + 1, min(new_conf, t - 1) + 1):
                if used[g] is not None and used[g] != x[g]:
                    first_bad = g
                    break
            conf = new_conf
            if first_bad is not None:
                depths.append(t - first_bad)
                for g in range(first_bad, t):
                    used[g] = x[g] if g <= conf else x[conf]
        # This frame's input: confirmed, or predicted from the last confirmed one.
        used[t] = x[t] if t <= conf else (x[conf] if conf >= 0 else 0)
    return depths


def pct(v, q):
    if not v:
        return 0
    s = sorted(v)
    return s[min(len(s) - 1, int(q * len(s)))]


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--col", default="1", help="1, 2 or both (each column as the remote player in turn)")
    ap.add_argument("--from", dest="lo", type=int, default=0)
    ap.add_argument("--to", dest="hi", type=int, default=0, help="0: the last change + 60")
    ap.add_argument("--rtt", default="30,60,100")
    ap.add_argument("--delay", default="0,1,2")
    ap.add_argument("--jitter", type=float, default=2.0)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args(argv)
    cols = [1, 2] if a.col == "both" else [int(a.col)]
    rtts = [float(v) for v in a.rtt.split(",")]
    delays = [int(v) for v in a.delay.split(",")]
    print("file col frames changes miss_rate | rtt delay rollbacks/s mean_depth p50 p90 max resim_frames_per_frame")
    for path in a.files:
        for col in cols:
            ev = load(path, col)
            if not ev:
                continue
            hi = a.hi or ev[-1][0] + 60
            x = expand(ev, a.lo, hi)
            rate, nchg = change_rate(x)
            head = "%s P%d %d %d %.4f" % (path.split("/")[-1], col, len(x), nchg, rate)
            print(head)
            for rtt in rtts:
                for d in delays:
                    rng = random.Random(a.seed)
                    dep = simulate(x, rtt, d, a.jitter, rng)
                    secs = len(x) * FRAME_MS / 1000.0
                    mean = sum(dep) / len(dep) if dep else 0.0
                    print("    rtt %3.0f delay %d  %6.2f /s  mean %.2f p50 %d p90 %d max %d  resim %.3f" % (
                        rtt, d, len(dep) / secs, mean, pct(dep, 0.5), pct(dep, 0.9), max(dep) if dep else 0,
                        sum(dep) / len(x)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
