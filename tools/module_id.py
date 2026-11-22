#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write a compiled module's source identity (R7; runtime/host/tools/sim_profile.h).

rt-boot's simulation profile takes a module (the game's EE module, a VU AOT module) by a hash of
its bytes, or, when MODULE.id exists, by that identity: the hash of the C it was compiled from, so
a Mac .dylib and a Windows .dll of the same sources have one profile (cross-play). The identity
is the first 16 hex digits of SHA-256 over one line "NAME SHA256\\n" per source file, sorted by
NAME (the file's base name); scripts/windows/build-module.ps1 computes the same.

    python3 -I tools/module_id.py OUT.id SOURCE_OR_FOLDER...   (a folder: its *.c files)
"""
import hashlib
import os
import sys


def sources(args):
    files = []
    for a in args:
        if os.path.isdir(a):
            files += [os.path.join(a, n) for n in os.listdir(a) if n.endswith(".c")]
        else:
            files.append(a)
    return sorted(files, key=os.path.basename)


def identity(files):
    lines = ""
    for f in files:
        with open(f, "rb") as h:
            lines += "%s %s\n" % (os.path.basename(f), hashlib.sha256(h.read()).hexdigest())
    return hashlib.sha256(lines.encode("utf-8")).hexdigest()[:16]


def main(argv):
    if len(argv) < 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    files = sources(argv[2:])
    if not files:
        print("module_id: no sources", file=sys.stderr)
        return 2
    ident = identity(files)
    with open(argv[1], "w", encoding="ascii", newline="\n") as f:
        f.write(ident + "\n")
    print("%s %s (%d files)" % (argv[1], ident, len(files)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
