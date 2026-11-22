#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare two `rt-boot --state-hash` files (O1 determinism kit).

Each file holds "VBLANK CYCLES HASH SCENE" lines (state_hash.h). The comparison reports the
VBLANKs both files have, the first VBLANK where the guest clock or the state hash differs (with
the scene word there) and how many differ. Exit status 0 when every common VBLANK agrees, 1 when
one differs, 2 on a usage or read error.

    python3 -I tools/state_hash_cmp.py A.hash B.hash
"""
import sys


def load(path):
    rows = {}
    with open(path, encoding="ascii", errors="replace") as f:
        for line in f:
            if not line or line[0] == "#":
                continue
            parts = line.split()
            if len(parts) < 3:
                continue
            try:
                vb = int(parts[0])
                cycles = int(parts[1])
            except ValueError:
                continue
            scene = parts[3] if len(parts) > 3 else "-"
            rows[vb] = (cycles, parts[2], scene)
    return rows


def compare(a, b):
    """Returns (common, first_diff or None, n_clock_diff, n_hash_diff)."""
    common = sorted(set(a) & set(b))
    first = None
    n_clock = n_hash = 0
    for vb in common:
        ca, ha, sa = a[vb]
        cb, hb, _ = b[vb]
        if ca != cb:
            n_clock += 1
        if ha != hb:
            n_hash += 1
        if (ca != cb or ha != hb) and first is None:
            first = (vb, ca, cb, ha, hb, sa)
    return common, first, n_clock, n_hash


def main(argv):
    if len(argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    try:
        a, b = load(argv[1]), load(argv[2])
    except OSError as e:
        print(f"state_hash_cmp: {e}", file=sys.stderr)
        return 2
    common, first, n_clock, n_hash = compare(a, b)
    if not common:
        print("no common VBLANKs")
        return 2
    print(f"common {len(common)} vblanks {common[0]}..{common[-1]}; "
          f"clock differs at {n_clock}, hash differs at {n_hash}")
    if first is None:
        print("equal at every common VBLANK")
        return 0
    vb, ca, cb, ha, hb, scene = first
    print(f"first difference at vblank {vb} (scene word {scene}): cycles {ca} / {cb}, hash {ha} / {hb}")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
