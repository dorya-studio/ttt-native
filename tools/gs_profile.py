#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# gs_profile.py PROF [A-B ...]: totals of an rt-boot --gs-profile file per VBLANK window, by cause.
# --top N: the N heaviest VBLANKs (GS busy) in the first window. --rows A-B: the rows.
"""Sums of rt-boot --gs-profile files (runtime/limbs/gs-pin/README.md section 2.9)."""
import sys

COLS = ("vsync wall_ms busy_ms gsvsync_ms asset_lookup_ms inject_ms injected inject_mb queued composed_now pack_loads "
        "pack_load_ms uploads upload_ms upload_mb pipelines pipeline_ms chars_ms hud_ms stage_wait_ms stage_xfer_ms "
        "guest_ms guest_wait_ms").split()


def load(p):
    rows = []
    for line in open(p):
        if line.startswith("#"):
            continue
        v = line.split()
        if len(v) != len(COLS):
            continue
        r = dict(zip(COLS, map(float, v)))
        # Uploads made by the swaps are inside inject_ms; the others (composed at the lookup, the
        # hash pack's) come after ARMSX2's callback returned.
        r["upload_other_ms"] = max(0.0, r["upload_ms"] - r["inject_ms"]) if r["injected"] else r["upload_ms"]
        known = (r["gsvsync_ms"] + r["asset_lookup_ms"] + r["inject_ms"] + r["upload_other_ms"] + r["pack_load_ms"] +
                 r["pipeline_ms"] + r["chars_ms"] + r["hud_ms"] + r["stage_wait_ms"] + r["stage_xfer_ms"])
        r["other_ms"] = r["busy_ms"] - known
        rows.append(r)
    return rows


SUMS = ["busy_ms", "gsvsync_ms", "asset_lookup_ms", "inject_ms", "inject_mb", "upload_other_ms", "pack_loads",
        "pack_load_ms", "pipelines", "pipeline_ms", "chars_ms", "hud_ms", "stage_wait_ms", "stage_xfer_ms", "other_ms",
        "guest_ms", "guest_wait_ms"]


def window(rows, a, b):
    w = [r for r in rows if a <= r["vsync"] <= b]
    if not w:
        return f"{a}-{b}: none"
    s = {k: sum(r[k] for r in w) for k in SUMS}
    mx = max(w, key=lambda r: r["busy_ms"])
    over = sum(1 for r in w if r["busy_ms"] > 16.7)
    gmx = max(w, key=lambda r: r["guest_ms"])
    return (f"{a}-{b} n {len(w)} busy {s['busy_ms']:.0f} max {mx['busy_ms']:.1f}@{int(mx['vsync'])} over16.7 {over} "
            f"guest_max {gmx['guest_ms']:.1f}@{int(gmx['vsync'])} | " +
            " ".join(f"{k.replace('_ms', '')} {s[k]:.0f}" for k in SUMS[1:]))


def main():
    args = sys.argv[1:]
    top = 0
    rows_w = None
    if "--top" in args:
        i = args.index("--top")
        top = int(args[i + 1])
        del args[i:i + 2]
    if "--rows" in args:
        i = args.index("--rows")
        rows_w = tuple(map(int, args[i + 1].split("-")))
        del args[i:i + 2]
    rows = load(args[0])
    wins = [tuple(map(int, w.split("-"))) for w in args[1:]] or [(1, 10**9)]
    for a, b in wins:
        print(window(rows, a, b))
    if top:
        a, b = wins[0]
        w = sorted((r for r in rows if a <= r["vsync"] <= b), key=lambda r: -r["busy_ms"])[:top]
        for r in w:
            print(" ".join(f"{k.replace('_ms', '')}={r[k]:.1f}" for k in ["vsync", "busy_ms"] + SUMS[1:] if r[k]))
    if rows_w:
        for r in rows:
            if rows_w[0] <= r["vsync"] <= rows_w[1]:
                print(" ".join(f"{k.replace('_ms', '')}={r[k]:.1f}" for k in ["vsync", "busy_ms"] + SUMS[1:] if r[k]))


if __name__ == "__main__":
    main()
