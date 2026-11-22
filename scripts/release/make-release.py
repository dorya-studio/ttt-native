#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The one way to cut a release: the final build of one exact commit, nothing else.

  make-release.py mac --commit SHA|TAG --version V [inputs] [--dist DIR] [--work DIR] [--keep-work]
      Refuses unless the commit is an ancestor of origin/main (a tag on it counts: its commit);
      refuses when DIST/V exists (default DIST: dist/ of this checkout). Exports exactly that
      commit into a NEW work folder (a depth-1 git fetch of the commit and a detached checkout:
      never this working tree, never an earlier build), configures a NEW empty build folder
      (Release, no sanitizers, macOS 14, no build paths in the binaries), builds rt-boot and
      ttt-broker, and runs the export's own scripts/release/package.py with --commit into
      DIST/V/, which checks that both binaries report that commit and "clean", writes the
      archive's MANIFEST.txt and checks the archive. DIST/V/RELEASE.txt records the commit.

  make-release.py windows-source --commit SHA|TAG --version V [--work DIR] [--win-deps DIR]
      The same commit check, then a tar of the export's .git (a depth-1 repository at the
      commit, a few MB) for the Windows machine, and the exact commands to run there.

  make-release.py windows-build --commit SHA --version V --work DIR [inputs] [--deps DIR] [--jobs N]
      On Windows, from inside the unpacked export (the commands above): checks that this
      checkout is at the commit with no change, builds with scripts/windows/build.ps1 -Release
      into WORK/build and WORK/out (both must be new), and packages into WORK/dist/V/.

  make-release.py import --version V ZIP
      Checks a Windows archive (package.py check --commit) against DIST/V/RELEASE.txt and copies
      it in beside the Mac archive (it must not be there yet).

Inputs (third-party files, outside git; their SHA-256 lands in the archive's MANIFEST.txt):
--sdl2 SDL2.framework (mac), --zstd libzstd.1.dylib and --zstd-license (mac), --llvm DIR,
--llvm-license FILE, --uifont DIR; or --inputs FILE with "key = path" lines (the same names;
the command line wins). Nothing is published.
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
INPUT_KEYS = {"mac": ["sdl2", "zstd", "zstd-license", "llvm", "llvm-license", "uifont"],
              "windows": ["llvm", "llvm-license", "uifont"]}


def load_package():
    spec = importlib.util.spec_from_file_location("ttt_package", os.path.join(HERE, "package.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


pkg = load_package()


class Refused(Exception):
    pass


def run(cmd, **kw):
    print("+ " + " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def git_out(repo, *args):
    r = subprocess.run(["git", "-C", repo] + list(args), capture_output=True, text=True)
    return r.returncode, r.stdout.strip(), r.stderr.strip()


def released_commit(repo, rev, main_ref="origin/main"):
    """The full SHA-1 of rev, which must be main_ref or an ancestor of it."""
    sha = pkg.resolve_commit(rev, cwd=repo)
    if not sha:
        raise Refused("%s is not a commit of %s" % (rev, repo))
    main = pkg.resolve_commit(main_ref, cwd=repo)
    if not main:
        raise Refused("%s is not known here (git fetch origin)" % main_ref)
    rc, _, _ = git_out(repo, "merge-base", "--is-ancestor", sha, main)
    if rc != 0:
        raise Refused("%s (%s) is not on %s (%s): only merged commits are released" % (rev, sha, main_ref, main))
    return sha, main


def check_version(v):
    if not pkg.VERSION_RE.match(v or ""):
        raise Refused("--version %r: letters, digits and . _ + - only" % v)


def new_dir(path, what):
    """Create path, which must not exist or be an empty folder."""
    if os.path.exists(path) and (not os.path.isdir(path) or os.listdir(path)):
        raise Refused("%s %s exists; every release uses new folders" % (what, path))
    os.makedirs(path, exist_ok=True)
    return path


def export_commit(repo, sha, dest):
    """A depth-1 git repository at dest, checked out at sha, with no change: the only source a
    release is built from (not this working tree, not an archive without git)."""
    if os.path.exists(dest):
        raise Refused("%s exists" % dest)
    run(["git", "init", "-q", dest])
    run(["git", "-C", dest, "fetch", "-q", "--depth", "1", "--no-tags", "file://" + os.path.abspath(repo), sha])
    run(["git", "-C", dest, "-c", "advice.detachedHead=false", "checkout", "-q", "--detach", sha])
    fh = os.path.join(dest, ".git", "FETCH_HEAD")
    if os.path.exists(fh):
        os.unlink(fh)
    verify_checkout(dest, sha)


def verify_checkout(src, sha):
    head, changes = pkg.tree_state(cwd=src)
    if head != sha or changes:
        raise Refused("%s is at %s with %d change(s), not a clean checkout of %s" % (src, head, len(changes), sha))


def read_inputs(a, platform):
    vals = {}
    if a.inputs:
        with open(os.path.expanduser(a.inputs), encoding="utf-8") as f:
            for n, line in enumerate(f, 1):
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                if "=" not in line:
                    raise Refused("%s:%d: expected 'key = path'" % (a.inputs, n))
                k, v = (s.strip() for s in line.split("=", 1))
                vals[k] = v
    for k in INPUT_KEYS[platform]:
        v = getattr(a, k.replace("-", "_"), None)
        if v:
            vals[k] = v
    out = {}
    for k in INPUT_KEYS[platform]:
        if not vals.get(k):
            raise Refused("input --%s is needed (or %s = PATH in --inputs)" % (k, k))
        p = os.path.abspath(os.path.expanduser(vals[k]))
        if not os.path.exists(p):
            raise Refused("input %s: %s does not exist" % (k, p))
        out[k] = p
    return out


def write_release_record(dist_v, version, sha, main):
    with open(os.path.join(dist_v, "RELEASE.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("version: %s\ncommit: %s\nmain-at-release: %s\n" % (version, sha, main))


def read_release_record(dist_v):
    p = os.path.join(dist_v, "RELEASE.txt")
    rec = {}
    if os.path.exists(p):
        with open(p, encoding="utf-8") as f:
            for line in f:
                if ": " in line:
                    k, v = line.rstrip("\n").split(": ", 1)
                    rec[k] = v
    return rec


# ---- mac ----

def cmd_mac(a):
    check_version(a.version)
    inputs = read_inputs(a, "mac")
    sha, main = released_commit(ROOT, a.commit, a.main_ref)
    dist_v = os.path.join(os.path.abspath(a.dist), a.version)
    if os.path.exists(dist_v):
        raise Refused("%s exists: a version is built once, into a new folder" % dist_v)
    work = new_dir(a.work, "work folder") if a.work else tempfile.mkdtemp(prefix="ttt-release-")
    work = os.path.realpath(work)
    print("make-release: %s at %s (%s is %s), work %s" % (a.version, sha, a.main_ref, main, work), flush=True)
    src, build = os.path.join(work, "src"), os.path.join(work, "build")
    os.makedirs(os.path.dirname(dist_v), exist_ok=True)
    os.makedirs(dist_v)  # (exists check above; fails here on a race)
    ok = False
    try:
        export_commit(ROOT, sha, src)
        new_dir(build, "build folder")
        pm = "-ffile-prefix-map=%s=rel" % work
        run(["cmake", "-S", os.path.join(src, "runtime"), "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
             "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++", "-DRT_SANITIZE=OFF",
             "-DCMAKE_OSX_DEPLOYMENT_TARGET=14.0", "-DCMAKE_C_FLAGS=" + pm, "-DCMAKE_CXX_FLAGS=" + pm,
             "-DCMAKE_OBJCXX_FLAGS=" + pm], stdout=subprocess.DEVNULL)
        run(["cmake", "--build", build, "-j", str(a.jobs), "--target", "rt-boot", "ttt-broker"], stdout=subprocess.DEVNULL)
        verify_checkout(src, sha)  # the build wrote nothing into the source tree
        run([sys.executable, "-I", os.path.join(src, "scripts", "release", "package.py"), "mac",
             "--commit", sha, "--version", a.version, "--out", dist_v,
             "--rt-boot", os.path.join(build, "host", "tools", "rt-boot"),
             "--broker", os.path.join(build, "net", "ttt-broker"),
             "--sdl2", inputs["sdl2"], "--zstd", inputs["zstd"], "--zstd-license", inputs["zstd-license"],
             "--llvm", inputs["llvm"], "--llvm-license", inputs["llvm-license"], "--uifont", inputs["uifont"]])
        write_release_record(dist_v, a.version, sha, main)
        ok = True
    except subprocess.CalledProcessError as e:
        raise Refused("step failed (exit %d): %s" % (e.returncode, " ".join(e.cmd)))
    finally:
        if not ok:
            shutil.rmtree(dist_v, ignore_errors=True)  # (created by this run)
            print("make-release: failed; %s removed, work kept in %s" % (dist_v, work), file=sys.stderr)
    if not a.keep_work:
        shutil.rmtree(work)
    print("make-release: %s" % dist_v)
    for f in sorted(os.listdir(dist_v)):
        p = os.path.join(dist_v, f)
        if os.path.isfile(p):
            print("  %s  %.1f MB" % (f, os.path.getsize(p) / 1e6))
    return 0


# ---- windows ----

def cmd_windows_source(a):
    check_version(a.version)
    sha, main = released_commit(ROOT, a.commit, a.main_ref)
    work = new_dir(a.work, "work folder") if a.work else tempfile.mkdtemp(prefix="ttt-release-win-")
    src = os.path.join(work, "src")
    export_commit(ROOT, sha, src)
    tar_name = "ttt-src-%s.tar" % sha[:12]
    tar_path = os.path.join(work, tar_name)
    with tarfile.open(tar_path, "w") as t:
        t.add(os.path.join(src, ".git"), arcname="src/.git")
    shutil.rmtree(src)
    w = a.win_dir.rstrip("\\")
    wv = "%s\\%s" % (w, a.version)
    print("make-release: %s at %s (%s is %s)" % (a.version, sha, a.main_ref, main))
    print("source: %s (%.1f MB; a depth-1 git repository at the commit)" % (tar_path, os.path.getsize(tar_path) / 1e6))
    print("""
On the Windows machine (cmd; {wv} must not exist; inputs: LLVM's clang.exe, lld-link.exe and
lib\\clang under --llvm, LLVM's LICENSE.TXT and the uifont folder copied to {w}\\inputs\\):

  ssh {host} mkdir {wv}
  scp {tar} {host}:{wslash}/{tarname}
  ssh {host}
  tar -xf {w}\\{tarname} -C {wv}
  git -C {wv}\\src reset -q --hard {sha}
  set PATH=C:\\Program Files\\LLVM\\bin;%LOCALAPPDATA%\\Microsoft\\WinGet\\Links;%PATH%
  cd /d {wv}\\src
  python -I scripts\\release\\make-release.py windows-build --commit {sha} --version {v} --work {wv}\\work ^
      --llvm "C:\\Program Files\\LLVM" --llvm-license {w}\\inputs\\LLVM-LICENSE.TXT --uifont {w}\\inputs\\uifont --jobs 4{deps}

Back on this Mac:

  scp {host}:{wslash}/{v}/work/dist/{v}/TTT-Native-{v}-windows-x64.zip {work}/
  python3 -I scripts/release/make-release.py import --version {v} --dist {dist} {work}/TTT-Native-{v}-windows-x64.zip
""".format(wv=wv, w=w, wslash=w.replace("\\", "/"), tar=tar_path, tarname=tar_name, host=a.win_host, sha=sha,
           v=a.version, work=work, dist=os.path.abspath(a.dist),
           deps=(" --deps %s" % a.win_deps) if a.win_deps else ""))
    return 0


def cmd_windows_build(a):
    check_version(a.version)
    if not re.fullmatch(r"[0-9a-f]{40}", a.commit or ""):
        raise Refused("--commit must be the full SHA-1 printed by windows-source")
    inputs = read_inputs(a, "windows")
    if sys.platform == "win32":
        # The export was made on a Mac (core.filemode true): Windows has no executable bit.
        subprocess.run(["git", "-C", ROOT, "config", "core.filemode", "false"], check=True)
    verify_checkout(ROOT, a.commit)
    work = os.path.abspath(a.work)
    build, out, dist_v = os.path.join(work, "build"), os.path.join(work, "out"), os.path.join(work, "dist", a.version)
    for p in (build, out, dist_v):
        if os.path.exists(p):
            raise Refused("%s exists; every release uses new folders" % p)
    cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
           os.path.join(ROOT, "scripts", "windows", "build.ps1"), "-Repo", ROOT, "-Build", build, "-Prefix", out,
           "-Release", "-Jobs", str(a.jobs)]
    if a.deps:
        cmd += ["-Deps", a.deps]
    try:
        run(cmd)
        verify_checkout(ROOT, a.commit)
        os.makedirs(dist_v)
        run([sys.executable, "-I", os.path.join(ROOT, "scripts", "release", "package.py"), "windows",
             "--commit", a.commit, "--version", a.version, "--out", dist_v, "--bin", os.path.join(out, "bin"),
             "--llvm", inputs["llvm"], "--llvm-license", inputs["llvm-license"], "--uifont", inputs["uifont"]])
    except subprocess.CalledProcessError as e:
        raise Refused("step failed (exit %d): %s" % (e.returncode, " ".join(e.cmd)))
    print("make-release: %s" % dist_v)
    return 0


def cmd_import(a):
    check_version(a.version)
    dist_v = os.path.join(os.path.abspath(a.dist), a.version)
    rec = read_release_record(dist_v)
    if not rec.get("commit"):
        raise Refused("%s has no RELEASE.txt: run make-release.py mac first" % dist_v)
    name = os.path.basename(a.zip)
    if name != "TTT-Native-%s-windows-x64.zip" % a.version:
        raise Refused("%s is not this version's Windows archive" % name)
    dst = os.path.join(dist_v, name)
    if os.path.exists(dst):
        raise Refused("%s exists" % dst)
    if not pkg.check(a.zip, rec["commit"]):
        raise Refused("%s failed the check against commit %s" % (a.zip, rec["commit"]))
    shutil.copyfile(a.zip, dst)
    print("make-release: %s" % dst)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p, commit=True):
        if commit:
            p.add_argument("--commit", required=True)
        p.add_argument("--version", required=True)
        p.add_argument("--main-ref", default="origin/main")
        p.add_argument("--dist", default=os.path.join(ROOT, "dist"))
        p.add_argument("--work")
        p.add_argument("--jobs", type=int, default=4)

    def inputs(p, platform):
        p.add_argument("--inputs", help="a file of 'key = path' lines")
        for k in INPUT_KEYS[platform]:
            p.add_argument("--" + k)

    m = sub.add_parser("mac")
    common(m)
    inputs(m, "mac")
    m.add_argument("--keep-work", action="store_true")
    ws = sub.add_parser("windows-source")
    common(ws)
    ws.add_argument("--win-host", default="<windows-host>")
    ws.add_argument("--win-dir", default="C:\\ttt-release")
    ws.add_argument("--win-deps", help="the Windows machine's SDL2 and vcpkg folder (build.ps1 -Deps); "
                    "without it build.ps1 uses %%TTT_ROOT%%\\deps, else the checkout's build\\windows\\deps")
    wb = sub.add_parser("windows-build")
    common(wb)
    inputs(wb, "windows")
    wb.add_argument("--deps", help="build.ps1 -Deps (SDL2 and vcpkg)")
    im = sub.add_parser("import")
    common(im, commit=False)
    im.add_argument("zip")
    a = ap.parse_args()
    if a.cmd == "windows-build" and not a.work:
        ap.error("windows-build needs --work")
    try:
        return {"mac": cmd_mac, "windows-source": cmd_windows_source, "windows-build": cmd_windows_build,
                "import": cmd_import}[a.cmd](a)
    except Refused as e:
        print("make-release: refused: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
