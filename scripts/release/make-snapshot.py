#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The public source snapshot of one exact commit, exported into a folder.

  make-snapshot.py --commit SHA|TAG --out DIR [--media DIR] [--main-ref origin/main]

Refuses unless the commit is an ancestor of origin/main (as make-release.py does) and unless DIR
is new or empty. Reads the commit with `git archive` (never the working tree), takes only the
paths its own scripts/release/public-snapshot.txt allows, puts the public README and NOTICE
(scripts/release/PUBLIC-README.md, PUBLIC-NOTICE.md) and the build guide (PUBLIC-BUILDING.md,
as BUILDING.md) at the snapshot's root in place of the repository's own (which are never
copied), and checks the exported tree: this checkout's
scripts/ci/gpl-free.py snapshot --tree (every file on the allow-list, no third-party copyright
line, no personal string) and package.py's personal-string scan (ASCII and UTF-16).
The README's pictures are not in git (screenshots of the game never are): --media names a folder
outside git whose files go to docs/media/ in the snapshot. It must hold exactly the files the
public README names as docs/media/NAME (.svg, .png, .jpg, .gif; at most 2 MB each; no EXIF/XMP or
PNG text metadata), and a README that names any needs --media. Then writes DIR/SNAPSHOT-MANIFEST (the commit, the file count, the SHA-256 of every file).
On a refusal DIR is left as it was. It creates no commit and touches no remote: the public
repository is made from DIR by hand.
"""
import argparse
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
MANIFEST = "SNAPSHOT-MANIFEST"
# Snapshot path -> the file of the commit that takes its place. When the allow-list selects the
# path, the replacement must exist; the repository's own file at that path is never copied.
REPLACED = {
    "README.md": "scripts/release/PUBLIC-README.md",
    "NOTICE.md": "scripts/release/PUBLIC-NOTICE.md",
    "BUILDING.md": "scripts/release/PUBLIC-BUILDING.md",
}


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


rel = load("ttt_make_release", os.path.join(HERE, "make-release.py"))
pkg = rel.pkg
Refused = rel.Refused


def archive_commit(repo, sha, dest):
    """Unpack `git archive sha` into dest (regular files and folders only)."""
    tar_path = dest + ".tar"
    with open(tar_path, "wb") as f:
        subprocess.run(["git", "-C", repo, "archive", "--format=tar", sha], stdout=f, check=True)
    try:
        with tarfile.open(tar_path) as t:
            for m in t.getmembers():
                parts = m.name.split("/")
                if m.name.startswith("/") or ".." in parts:
                    raise Refused("unsafe path in the archive: %s" % m.name)
                if m.issym() or m.islnk():
                    continue  # a link is not exported (none are allowed in the snapshot)
                if not (m.isfile() or m.isdir()):
                    continue
                t.extract(m, dest, set_attrs=False)
                if m.isfile():
                    os.chmod(os.path.join(dest, m.name), 0o755 if m.mode & 0o111 else 0o644)
    finally:
        os.unlink(tar_path)


def select(gpl, full, out):
    """Copy the files of full that full's own allow-list selects into out; return their paths."""
    rules = gpl.manifest(full)
    picked = [p for p in gpl.tree_paths(full) if gpl.selected(rules, p) and p not in REPLACED]
    for dest, src in sorted(REPLACED.items()):
        if not gpl.selected(rules, dest):
            continue
        if not os.path.isfile(os.path.join(full, src)):
            raise Refused("the allow-list takes %s but the commit has no %s" % (dest, src))
        picked.append(dest)
    if not picked:
        raise Refused("the allow-list selects nothing")
    for p in picked:
        dst = os.path.join(out, p)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(os.path.join(full, REPLACED.get(p, p)), dst)
    return picked


MEDIA_DIR = "docs/media"
MEDIA_EXT = (".svg", ".png", ".jpg", ".jpeg", ".gif")
MEDIA_MAX = 2 * 1024 * 1024
MEDIA_REF = re.compile(r"docs/media/([A-Za-z0-9][A-Za-z0-9._-]*)")


def media_metadata(name, data):
    """The metadata an image must not carry (camera, editor, paths): a list of problems."""
    low = name.lower()
    if low.endswith((".jpg", ".jpeg")):
        i = 2
        while i + 4 <= len(data) and data[i] == 0xFF:
            marker, size = data[i + 1], int.from_bytes(data[i + 2:i + 4], "big")
            if marker == 0xDA:  # start of scan: no more headers
                break
            if marker == 0xE1:
                return ["%s: JPEG APP1 (EXIF/XMP) metadata" % name]
            if marker in (0xED, 0xFE):
                return ["%s: JPEG comment or IPTC metadata" % name]
            i += 2 + size
    elif low.endswith(".png"):
        i = 8
        while i + 8 <= len(data):
            n, kind = int.from_bytes(data[i:i + 4], "big"), data[i + 4:i + 8]
            if kind in (b"tEXt", b"iTXt", b"zTXt", b"eXIf"):
                return ["%s: PNG %s metadata" % (name, kind.decode())]
            i += 12 + n
    return []


def add_media(stage, media):
    """Copy the README's pictures from media into stage/docs/media; return their paths."""
    readme = os.path.join(stage, "README.md")
    names = set()
    if os.path.isfile(readme):
        with open(readme, encoding="utf-8") as f:
            names = set(MEDIA_REF.findall(f.read()))
    if not media:
        if names:
            raise Refused("README.md shows %d picture(s) from %s/: pass --media" % (len(names), MEDIA_DIR))
        return []
    if not os.path.isdir(media):
        raise Refused("--media %s is not a folder" % media)
    have = set(f for f in os.listdir(media) if not f.startswith("."))
    problems = ["missing from --media: " + n for n in sorted(names - have)]
    problems += ["in --media but not in README.md: " + n for n in sorted(have - names)]
    for n in sorted(have & names):
        src = os.path.join(media, n)
        if os.path.islink(src) or not os.path.isfile(src):
            problems.append("%s: not a regular file" % n)
            continue
        if not n.lower().endswith(MEDIA_EXT):
            problems.append("%s: not an image (%s)" % (n, ", ".join(MEDIA_EXT)))
            continue
        if os.path.getsize(src) > MEDIA_MAX:
            problems.append("%s: larger than %d bytes" % (n, MEDIA_MAX))
            continue
        with open(src, "rb") as f:
            problems += media_metadata(n, f.read())
    if problems:
        for p in problems:
            print("SNAPSHOT FAIL media: " + p)
        raise Refused("the README's pictures failed the check (%d problem(s))" % len(problems))
    os.makedirs(os.path.join(stage, MEDIA_DIR), exist_ok=True)
    picked = []
    for n in sorted(names):
        shutil.copyfile(os.path.join(media, n), os.path.join(stage, MEDIA_DIR, n))
        os.chmod(os.path.join(stage, MEDIA_DIR, n), 0o644)
        picked.append(MEDIA_DIR + "/" + n)
    return picked


def check_tree(out, gpl_script):
    """gpl-free snapshot --tree and package.py's personal-string scan; the problems found."""
    problems = []
    r = subprocess.run([sys.executable, "-I", gpl_script, "snapshot", "--tree", out], capture_output=True, text=True)
    if r.returncode != 0:
        problems += ["gpl-free: " + l for l in (r.stdout + r.stderr).splitlines() if l.strip()]
    pats = pkg.personal_patterns()
    for p in rel_files(out):
        with open(os.path.join(out, p), "rb") as f:
            pkg.scan_bytes(p, f.read(), problems, pats)
        if os.path.islink(os.path.join(out, p)):
            problems.append("%s: a symbolic link" % p)
    return problems


def rel_files(top):
    return pkg.tree_files(top)


def write_manifest(out, sha, files):
    lines = ["TTT-Native public source snapshot", "commit: " + sha, "files: %d" % len(files), ""]
    lines += ["%s  %s" % (pkg.sha256_file(os.path.join(out, p)), p) for p in sorted(files)]
    with open(os.path.join(out, MANIFEST), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def make_snapshot(repo, rev, out, main_ref="origin/main", gpl_script=None, media=None):
    gpl_script = gpl_script or os.path.join(ROOT, "scripts", "ci", "gpl-free.py")
    gpl = load("ttt_gpl_free", gpl_script)
    sha, _ = rel.released_commit(repo, rev, main_ref)
    out = os.path.abspath(out)
    if os.path.exists(out) and (not os.path.isdir(out) or os.listdir(out)):
        raise Refused("%s exists and is not empty" % out)
    parent = os.path.dirname(out)
    os.makedirs(parent, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix=".snapshot-", dir=parent)
    try:
        full, stage = os.path.join(tmp, "full"), os.path.join(tmp, "out")
        os.makedirs(full)
        os.makedirs(stage)
        archive_commit(repo, sha, full)
        picked = select(gpl, full, stage)
        picked += add_media(stage, os.path.abspath(media) if media else None)
        problems = check_tree(stage, gpl_script)
        size = sum(os.path.getsize(os.path.join(stage, p)) for p in picked)
        print("make-snapshot: commit %s: %d files selected, %.1f MB" % (sha, len(picked), size / 1e6))
        if problems:
            for p in problems:
                print("SNAPSHOT FAIL " + p)
            raise Refused("the exported tree failed the check (%d problem(s))" % len(problems))
        write_manifest(stage, sha, picked)
        if os.path.isdir(out):
            os.rmdir(out)  # (empty)
        os.rename(stage, out)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return sha, picked


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--commit", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--media", help="the folder (outside git) holding the pictures README.md shows")
    ap.add_argument("--main-ref", default="origin/main")
    a = ap.parse_args()
    try:
        sha, picked = make_snapshot(ROOT, a.commit, a.out, a.main_ref, media=a.media)
    except Refused as e:
        print("make-snapshot: refused: %s" % e, file=sys.stderr)
        return 1
    print("make-snapshot: %s (+ %s), commit %s" % (a.out, MANIFEST, sha))
    return 0


if __name__ == "__main__":
    sys.exit(main())
