#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Release archives for local translation: our runtime, translator and a bundled
compiler, and nothing derived from the game.

    package.py mac     --rt-boot FILE --broker FILE --sdl2 SDL2.framework --zstd libzstd.1.dylib \\
                       --zstd-license FILE --llvm DIR --llvm-license FILE --uifont DIR \\
                       --version V --commit SHA [--out dist]
    package.py windows --bin DIR (rt-boot.exe, SDL2.dll, ttt-broker.exe) --llvm DIR \\
                       --llvm-license FILE --uifont DIR --version V --commit SHA [--out dist]
    package.py check   [--commit SHA] ARCHIVE_OR_FOLDER...

Normally called by scripts/release/make-release.py, which builds the binaries from a fresh
checkout of the commit. Provenance: this checkout must be at
--commit with no change (the recipe, headers, READMEs and launchers are taken from it), and every
binary of ours (rt-boot, ttt-broker) must carry that commit and "clean" (recomp/cmake/
provenance.cmake; `--version` is run where the binary runs on this machine, and the embedded
line is read from the bytes everywhere). The output folder and archive must not exist yet.
MANIFEST.txt in the archive names the version, the commit and the SHA-256 of every other file;
check verifies it, and the binaries' embedded commit against it.

--llvm is an official LLVM release folder (bin/clang, bin/lld or bin/clang.exe, bin/lld-link.exe,
lib/clang/N/include); only the compiler driver, the linker and clang's own headers are taken.
--uifont is the lobby's atlas folder (tools/ui_font_atlas.py: uifont.png, uifont.txt, OFL.txt).

Every archive is checked before it is written and again as written (check): every file must be
on the allow-list of this layout; tools/guard.py's artifact policy must find nothing (no disc
image, ELF, IRX, module, generated C, snapshot, memory card, ...); and no file may hold a
personal string (the builder's user name, home paths, the work folders, LAN or tailnet
addresses: found at run time, see PERSONAL_FILE), in ASCII or UTF-16. The output folder (default dist/) is ignored by git; nothing
here is published.
"""
import argparse
import fnmatch
import hashlib
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
NAME = "TTT-Native"

# The layout: (glob of the path inside the archive's top folder). Anything else fails the check.
ALLOW_COMMON = [
    "README-en.txt", "LICENSE.txt", "NOTICE.txt", "MANIFEST.txt",
    "recipe/ttt/recipe.txt", "recipe/ttt/entries.txt", "recipe/ttt/overrides.txt",
    "include/*.h", "include/rc_helpers/*.h",
    "uifont/uifont.png", "uifont/uifont.txt", "uifont/OFL.txt",
    "toolchain/LICENSE.TXT", "toolchain/lib/clang/*/include/*", "toolchain/lib/clang/*/include/*/*",
    "toolchain/lib/clang/*/include/*/*/*",
]
ALLOW = {
    "mac": ALLOW_COMMON + [
        "rt-boot", "ttt-broker", "TTT.command", "TTT-single.command",
        "SDL2.framework/Versions/A/SDL2", "SDL2.framework/License.txt",
        "libzstd.1.dylib", "licenses/zstd-LICENSE.txt",
        "toolchain/bin/clang", "toolchain/bin/ld64.lld",
    ],
    "windows": ALLOW_COMMON + [
        "rt-boot.exe", "ttt-broker.exe", "SDL2.dll", "TTT.bat", "TTT-single.bat", "portable.txt",
        "toolchain/bin/clang.exe", "toolchain/bin/lld-link.exe",
    ],
}

# Personal strings: never in a release. Generic patterns here (private LAN and tailnet address
# ranges, drive-letter work folders); the builder's own values are found at run time (the user
# name, the home folder, this checkout's path, git's user name and e-mail, the GitHub owner of
# origin) and read from PERSONAL_FILE (one string per line, outside git: host names, addresses).
PERSONAL_FILE = os.path.join(os.path.expanduser("~"), ".config", "ttt-native", "personal-strings.txt")
GENERIC = [rb"192\.168\.\d{1,3}\.\d{1,3}", rb"\b10\.\d{1,3}\.\d{1,3}\.\d{1,3}\b",
           rb"\b100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.\d{1,3}\.\d{1,3}\b", rb"\.ts\.net\b",
           rb"[A-Z]:\\ttt\\", rb"[A-Z]:/ttt/"]


def personal_values():
    vals = set()
    try:
        import getpass
        vals.add(getpass.getuser())
    except Exception:
        pass
    vals.add(os.path.expanduser("~"))
    vals.add(ROOT)
    for key in ("user.name", "user.email"):
        r = subprocess.run(["git", "-C", ROOT, "config", key], capture_output=True, text=True)
        vals.update(v for v in r.stdout.strip().replace("@", " ").split() if len(v) >= 4)
    r = subprocess.run(["git", "-C", ROOT, "remote", "get-url", "origin"], capture_output=True, text=True)
    m = re.search(r"[:/]([^/:]+)/[^/]+?(?:\.git)?$", r.stdout.strip())
    if m:
        vals.add(m.group(1))
    if os.path.exists(PERSONAL_FILE):
        with open(PERSONAL_FILE, encoding="utf-8") as f:
            vals.update(l.strip() for l in f if l.strip() and not l.startswith("#"))
    return sorted(v for v in vals if len(v) >= 4 and v not in ("root", "runner", "user", "/root"))


def personal_patterns():
    vals = personal_values()
    ascii_res = [re.compile(p, re.I) for p in GENERIC] + [re.compile(re.escape(v.encode("utf-8")), re.I) for v in vals]
    utf16_res = [re.compile(re.escape(v.encode("utf-16-le")), re.I) for v in vals]
    return ascii_res, utf16_res, len(vals)


# Our own programs in each layout: they carry their build's provenance (recomp/cmake/provenance.cmake).
OWN_BINARIES = {"mac": ["rt-boot", "ttt-broker"], "windows": ["rt-boot.exe", "ttt-broker.exe"]}
PROVENANCE = re.compile(rb"TTT-PROVENANCE ([0-9a-f]{40}|unknown) (clean|dirty)")
MANIFEST = "MANIFEST.txt"
VERSION_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._+-]{0,63}$")


def git(*args, cwd=ROOT):
    r = subprocess.run(["git", "-C", cwd] + list(args), capture_output=True, text=True)
    return r.returncode, r.stdout.strip()


def resolve_commit(rev, cwd=ROOT):
    rc, out = git("rev-parse", "--verify", "--quiet", rev + "^{commit}", cwd=cwd)
    if rc != 0 or not re.fullmatch(r"[0-9a-f]{40}", out):
        return None
    return out


def tree_state(cwd=ROOT):
    """(HEAD commit, the `git status --porcelain` lines) of the checkout at cwd."""
    _, head = git("rev-parse", "--verify", "HEAD", cwd=cwd)
    r = subprocess.run(["git", "--no-optional-locks", "-C", cwd, "status", "--porcelain"], capture_output=True, text=True)
    if r.returncode != 0:
        return head, ["(git status failed: %s)" % r.stderr.strip()]
    return head, [l for l in r.stdout.splitlines() if l.strip()]


def embedded_provenance(path):
    """The distinct (commit, state) lines embedded in a binary."""
    with open(path, "rb") as f:
        data = f.read()
    return sorted({(m.group(1).decode(), m.group(2).decode()) for m in PROVENANCE.finditer(data)})


def runs_here(platform):
    return (platform == "mac" and sys.platform == "darwin") or (platform == "windows" and sys.platform == "win32")


def verify_binaries(top, platform, commit, problems, run_version=None):
    """Every binary of ours must report `commit` and clean: the embedded line always, and its
    --version where it runs on this machine."""
    if run_version is None:
        run_version = runs_here(platform)
    for name in OWN_BINARIES[platform]:
        p = os.path.join(top, name)
        if not os.path.isfile(p):
            problems.append("%s: missing" % name)
            continue
        found = embedded_provenance(p)
        if found != [(commit, "clean")]:
            problems.append("%s: built from %s, not from commit %s clean" % (
                name, ", ".join("%s %s" % f for f in found) or "no recorded commit", commit))
            continue
        if run_version:
            try:
                r = subprocess.run([p, "--version"], cwd=top, capture_output=True, text=True, timeout=60)
                line = r.stdout.strip()
            except (OSError, subprocess.TimeoutExpired) as e:
                r, line = None, "(%s)" % e
            want = "%s %s clean" % (name[:-4] if name.endswith(".exe") else name, commit)
            if r is None or r.returncode != 0 or line != want:
                problems.append("%s --version: %r, expected %r" % (name, line, want))


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def tree_files(top):
    out = []
    for dp, _, fns in os.walk(top):
        for fn in fns:
            out.append(os.path.relpath(os.path.join(dp, fn), top).replace(os.sep, "/"))
    return sorted(out)


def write_manifest(top, version, commit, platform):
    files = [r for r in tree_files(top) if r != MANIFEST]
    lines = ["TTT-Native release manifest", "version: " + version, "commit: " + commit,
             "platform: " + platform, "files: %d" % len(files), ""]
    lines += ["%s  %s" % (sha256_file(os.path.join(top, r)), r) for r in files]
    with open(os.path.join(top, MANIFEST), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def read_manifest(top, problems):
    """(header dict, {path: sha256}) of top's MANIFEST.txt, or (None, None)."""
    p = os.path.join(top, MANIFEST)
    if not os.path.isfile(p):
        problems.append("missing: " + MANIFEST)
        return None, None
    head, files = {}, {}
    with open(p, encoding="utf-8") as f:
        lines = f.read().splitlines()
    if not lines or lines[0] != "TTT-Native release manifest":
        problems.append("%s: not a release manifest" % MANIFEST)
    for line in lines[1:]:
        m = re.fullmatch(r"([0-9a-f]{64})  (.+)", line)
        if m:
            files[m.group(2)] = m.group(1)
        elif ": " in line:
            k, v = line.split(": ", 1)
            head[k] = v
        elif line:
            problems.append("%s: unreadable line %r" % (MANIFEST, line[:80]))
    for k in ("version", "commit", "platform", "files"):
        if k not in head:
            problems.append("%s: no %s line" % (MANIFEST, k))
    if head.get("files") != str(len(files)):
        problems.append("%s: says %s files, lists %d" % (MANIFEST, head.get("files"), len(files)))
    return head, files


def verify_manifest(top, platform, problems, commit=None):
    head, listed = read_manifest(top, problems)
    if head is None:
        return
    have = [r for r in tree_files(top) if r != MANIFEST]
    for r in have:
        if r not in listed:
            problems.append("%s: not in %s" % (r, MANIFEST))
        elif sha256_file(os.path.join(top, r)) != listed[r]:
            problems.append("%s: SHA-256 differs from %s" % (r, MANIFEST))
    for r in sorted(set(listed) - set(have)):
        problems.append("%s: in %s but missing" % (r, MANIFEST))
    if head.get("platform", platform) != platform:
        problems.append("%s: platform %s, the layout is %s" % (MANIFEST, head.get("platform"), platform))
    mc = head.get("commit", "")
    if not re.fullmatch(r"[0-9a-f]{40}", mc):
        problems.append("%s: commit %r is not a full SHA-1" % (MANIFEST, mc))
        return
    if commit and mc != commit:
        problems.append("%s: commit %s, expected %s" % (MANIFEST, mc, commit))
    verify_binaries(top, platform, mc, problems, run_version=False)


def run(cmd, **kw):
    subprocess.run(cmd, check=True, **kw)


def copy(src, dst, mode=None):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copyfile(src, dst)
    if mode is not None:
        os.chmod(dst, mode)


def copytree_files(src, dst):
    for dp, _, fns in os.walk(src):
        for fn in fns:
            s = os.path.join(dp, fn)
            if os.path.islink(s):
                continue
            copy(s, os.path.join(dst, os.path.relpath(s, src)))


def clang_include(llvm):
    base = os.path.join(llvm, "lib", "clang")
    vers = sorted(v for v in os.listdir(base) if os.path.isdir(os.path.join(base, v, "include")))
    if not vers:
        sys.exit("package: no lib/clang/N/include under " + llvm)
    return vers[-1], os.path.join(base, vers[-1], "include")


def stage_common(stage, a):
    copy(os.path.join(ROOT, "LICENSE"), os.path.join(stage, "LICENSE.txt"))
    for f in ("recipe.txt", "entries.txt", "overrides.txt"):
        copy(os.path.join(ROOT, "games", "ttt", "module", f), os.path.join(stage, "recipe", "ttt", f))
    inc = os.path.join(ROOT, "recomp", "include")
    for dp, _, fns in os.walk(inc):
        for fn in fns:
            if fn.endswith(".h"):
                s = os.path.join(dp, fn)
                copy(s, os.path.join(stage, "include", os.path.relpath(s, inc)))
    for f in ("uifont.png", "uifont.txt", "OFL.txt"):
        copy(os.path.join(a.uifont, f), os.path.join(stage, "uifont", f))
    ver, inc = clang_include(a.llvm)
    copytree_files(inc, os.path.join(stage, "toolchain", "lib", "clang", ver, "include"))
    copy(a.llvm_license, os.path.join(stage, "toolchain", "LICENSE.TXT"))
    for lang in ("en",):  # English only
        src = os.path.join(ROOT, "scripts", "release", "README-%s.txt" % lang)
        with open(src, encoding="utf-8") as f:
            t = f.read().replace("@VERSION@", a.version)
        t = "".join(l for l in t.splitlines(True) if "SPDX-License-Identifier" not in l)  # (ours, not the player's)
        with open(os.path.join(stage, "README-%s.txt" % lang), "w", encoding="utf-8", newline="\r\n" if a.platform == "windows" else "\n") as f:
            f.write(t)
    notice = NOTICE.replace("@LLVM@", ver)
    with open(os.path.join(stage, "NOTICE.txt"), "w", encoding="utf-8", newline="\r\n" if a.platform == "windows" else "\n") as f:
        f.write(notice)


NOTICE = """TTT-Native: third-party software in this archive

- LLVM @LLVM@ (toolchain/: clang, lld and clang's headers), official release binaries.
  Apache License v2.0 with LLVM Exceptions: toolchain/LICENSE.TXT. https://llvm.org
- SDL 2.32.10 (SDL2.dll / SDL2.framework). zlib licence: https://libsdl.org/license.php
  (macOS: SDL2.framework/License.txt)
- Zstandard (macOS: libzstd.1.dylib). BSD licence: licenses/zstd-LICENSE.txt
- Source Han Sans / Noto Sans CJK glyphs in uifont/ (an atlas made from the font).
  SIL Open Font License 1.1: uifont/OFL.txt

Everything else is TTT-Native's own code, under the GNU General Public License v3.0 or later
(LICENSE.txt). This archive holds no part of the game: the game module is made on your computer
from your own disc (README).

Tekken Tag Tournament is a trademark of Bandai Namco Entertainment Inc. This project is not
affiliated with or endorsed by Bandai Namco. "PlayStation" and "PS2" are trademarks of Sony
Interactive Entertainment Inc. These names are used only to describe what the software works with.
"""


def stage_mac(stage, a):
    sdl_lib = "SDL2.framework/Versions/A/SDL2"
    copy(os.path.join(a.sdl2, "Versions", "A", "SDL2"), os.path.join(stage, sdl_lib), 0o755)
    lic = os.path.join(a.sdl2, "Resources", "License.txt")
    copy(lic, os.path.join(stage, "SDL2.framework", "License.txt"))
    copy(a.zstd, os.path.join(stage, "libzstd.1.dylib"), 0o755)
    copy(a.zstd_license, os.path.join(stage, "licenses", "zstd-LICENSE.txt"))
    run(["install_name_tool", "-id", "@executable_path/libzstd.1.dylib", os.path.join(stage, "libzstd.1.dylib")])
    run(["codesign", "-f", "-s", "-", os.path.join(stage, "libzstd.1.dylib")], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for src, name in ((a.rt_boot, "rt-boot"), (a.broker, "ttt-broker")):
        dst = os.path.join(stage, name)
        copy(src, dst, 0o755)
        libs = subprocess.run(["otool", "-L", dst], check=True, capture_output=True, text=True).stdout.splitlines()[1:]
        for line in libs:
            p = line.strip().split(" (")[0]
            if "libSDL2" in p or p.endswith("SDL2.framework/Versions/A/SDL2"):
                run(["install_name_tool", "-change", p, "@executable_path/" + sdl_lib, dst])
            elif "libzstd" in p:
                run(["install_name_tool", "-change", p, "@executable_path/libzstd.1.dylib", dst])
            elif p.startswith(("/opt/", "/usr/local/", "/Users/")):
                sys.exit("package: %s links %s, which a player does not have" % (name, p))
        run(["codesign", "-f", "-s", "-", dst], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    run(["codesign", "-f", "-s", "-", os.path.join(stage, sdl_lib)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    clang = os.path.realpath(os.path.join(a.llvm, "bin", "clang"))
    lld = os.path.realpath(os.path.join(a.llvm, "bin", "lld"))
    copy(clang, os.path.join(stage, "toolchain", "bin", "clang"), 0o755)
    copy(lld, os.path.join(stage, "toolchain", "bin", "ld64.lld"), 0o755)
    for f in ("TTT.command", "TTT-single.command"):
        copy(os.path.join(ROOT, "scripts", "release", f), os.path.join(stage, f), 0o755)


def stage_windows(stage, a):
    for f in ("rt-boot.exe", "ttt-broker.exe", "SDL2.dll"):
        copy(os.path.join(a.bin, f), os.path.join(stage, f))
    copy(os.path.join(a.llvm, "bin", "clang.exe"), os.path.join(stage, "toolchain", "bin", "clang.exe"))
    copy(os.path.join(a.llvm, "bin", "lld-link.exe"), os.path.join(stage, "toolchain", "bin", "lld-link.exe"))
    for f in ("TTT.bat", "TTT-single.bat"):
        with open(os.path.join(ROOT, "scripts", "release", f), encoding="utf-8") as h:
            t = h.read()
        with open(os.path.join(stage, f), "w", encoding="utf-8", newline="\r\n") as h:
            h.write(t)
    with open(os.path.join(stage, "portable.txt"), "w", newline="\r\n") as f:
        f.write("This file makes the program keep its data (the game module, the memory card) in data\\ beside it.\n")


# ---- the check ----

def scan_bytes(rel, data, problems, pats):
    ascii_res, utf16_res, _ = pats
    for r in ascii_res:
        m = r.search(data)
        if m:
            problems.append("%s: personal string %r at %d" % (rel, m.group(0)[:40], m.start()))
            return
    for r in utf16_res:
        m = r.search(data)
        if m:
            problems.append("%s: personal string (UTF-16) at %d" % (rel, m.start()))
            return


def check_tree(top, platform, problems):
    files = []
    for dp, dns, fns in os.walk(top):
        for fn in fns:
            p = os.path.join(dp, fn)
            rel = os.path.relpath(p, top).replace(os.sep, "/")
            files.append((p, rel))
            if os.path.islink(p):
                problems.append("%s: a symbolic link" % rel)
    allow = ALLOW[platform]
    pats = personal_patterns()
    for p, rel in files:
        if not any(fnmatch.fnmatchcase(rel, g) for g in allow):
            problems.append("%s: not on the release layout's allow-list" % rel)
        with open(p, "rb") as f:
            scan_bytes(rel, f.read(), problems, pats)
    # tools/guard.py's artifact policy: disc images, ELF/IRX, modules, generated C, snapshots...
    with tempfile.NamedTemporaryFile("wb", delete=False) as lst:
        lst.write(b"\0".join(p.encode("utf-8") for p, _ in files))
        lst_path = lst.name
    try:
        g = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "guard.py"), "--policy", "artifact",
                            "--paths-from", lst_path, "-0"], capture_output=True, text=True)
    finally:
        os.unlink(lst_path)
    if g.returncode != 0:
        problems.append("tools/guard.py --policy artifact:\n" + (g.stdout + g.stderr).strip())
    need = ["rt-boot" + (".exe" if platform == "windows" else ""), "recipe/ttt/recipe.txt", "include/rc_abi.h",
            "uifont/uifont.txt", "toolchain/bin/clang" + (".exe" if platform == "windows" else "")]
    have = {rel for _, rel in files}
    for n in need:
        if n not in have:
            problems.append("missing: " + n)
    return len(files)


def platform_of(top):
    return "windows" if os.path.exists(os.path.join(top, "rt-boot.exe")) else "mac"


def check(path, commit=None):
    problems = []
    if os.path.isdir(path):
        n = check_tree(path, platform_of(path), problems)
        verify_manifest(path, platform_of(path), problems, commit)
    else:
        with tempfile.TemporaryDirectory() as t:
            with zipfile.ZipFile(path) as z:
                for i in z.infolist():
                    if i.filename.startswith("/") or ".." in i.filename.split("/"):
                        problems.append("%s: unsafe member name" % i.filename)
                z.extractall(t)
            tops = os.listdir(t)
            if len(tops) != 1:
                problems.append("the archive must hold one top folder, not %r" % tops)
            top = os.path.join(t, tops[0])
            n = check_tree(top, platform_of(top), problems)
            verify_manifest(top, platform_of(top), problems, commit)
        g = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "guard.py"), "--policy", "artifact",
                            "--paths", path], capture_output=True, text=True)
        if g.returncode != 0:
            problems.append("tools/guard.py on the archive:\n" + (g.stdout + g.stderr).strip())
    for p in problems:
        print("CHECK FAIL " + p)
    print("check %s: %d files, %s" % (os.path.basename(path), n, "clean" if not problems else "%d problem(s)" % len(problems)))
    return not problems


def write_zip(stage, top, out_zip, platform):
    names = []
    for dp, _, fns in os.walk(stage):
        for fn in fns:
            names.append(os.path.join(dp, fn))
    names.sort()
    with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for p in names:
            rel = top + "/" + os.path.relpath(p, stage).replace(os.sep, "/")
            info = zipfile.ZipInfo(rel, date_time=(2026, 1, 1, 0, 0, 0))
            mode = os.stat(p).st_mode
            info.external_attr = ((stat.S_IFREG | (0o755 if mode & 0o111 else 0o644)) << 16)
            info.create_system = 3  # Unix: the mode bits are kept
            info.compress_type = zipfile.ZIP_DEFLATED
            with open(p, "rb") as f:
                z.writestr(info, f.read(), compresslevel=9)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("platform", choices=["mac", "windows", "check"])
    ap.add_argument("paths", nargs="*")
    ap.add_argument("--rt-boot")
    ap.add_argument("--broker")
    ap.add_argument("--sdl2")
    ap.add_argument("--zstd")
    ap.add_argument("--zstd-license")
    ap.add_argument("--bin")
    ap.add_argument("--llvm")
    ap.add_argument("--llvm-license")
    ap.add_argument("--uifont")
    ap.add_argument("--version")
    ap.add_argument("--commit", help="the commit every binary of ours must report, clean (and this checkout's HEAD)")
    ap.add_argument("--out", default=os.path.join(ROOT, "dist"))
    a = ap.parse_args()
    if a.platform == "check":
        commit = None
        if a.commit:
            commit = a.commit if re.fullmatch(r"[0-9a-f]{40}", a.commit) else resolve_commit(a.commit)
            if not commit:
                ap.error("--commit %s: not a commit here (give the full SHA-1)" % a.commit)
        return 0 if all(check(p, commit) for p in a.paths) else 1
    for k in ("llvm", "llvm_license", "uifont", "version", "commit") + (("rt_boot", "broker", "sdl2", "zstd", "zstd_license") if a.platform == "mac" else ("bin",)):
        if not getattr(a, k):
            ap.error("--%s is needed" % k.replace("_", "-"))
    if not VERSION_RE.match(a.version):
        ap.error("--version %r: letters, digits and . _ + - only" % a.version)
    commit = resolve_commit(a.commit)
    if not commit:
        sys.exit("package: --commit %s is not a commit of this repository" % a.commit)
    head, changes = tree_state()
    if head != commit or changes:
        sys.exit("package: this checkout must be at %s with no change (HEAD %s, %d changed or untracked "
                 "path(s)); use scripts/release/make-release.py" % (commit, head, len(changes)))
    top = "%s-%s-%s" % (NAME, a.version, "macos-arm64" if a.platform == "mac" else "windows-x64")
    stage = os.path.join(a.out, top)
    out_zip = os.path.join(a.out, top + ".zip")
    for p in (stage, out_zip):
        if os.path.exists(p):
            sys.exit("package: %s exists; a release is staged into a new folder only" % p)
    os.makedirs(stage)
    stage_common(stage, a)
    (stage_mac if a.platform == "mac" else stage_windows)(stage, a)
    problems = []
    verify_binaries(stage, a.platform, commit, problems)
    for p in problems:
        print("PROVENANCE FAIL " + p)
    if problems:
        print("package: the binaries are not a clean build of %s; no archive written" % commit, file=sys.stderr)
        return 1
    write_manifest(stage, a.version, commit, a.platform)
    if not check(stage, commit):
        print("package: the staged folder failed the check; no archive written", file=sys.stderr)
        return 1
    write_zip(stage, top, out_zip, a.platform)
    if not check(out_zip):
        os.unlink(out_zip)
        return 1
    print("package: %s (%.1f MB)" % (out_zip, os.path.getsize(out_zip) / 1e6))
    return 0


if __name__ == "__main__":
    sys.exit(main())
