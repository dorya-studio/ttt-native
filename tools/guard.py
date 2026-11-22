#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Data guard: refuse disc images, BIOS dumps, memory cards, save states, GS dumps, crash
dumps and signing secrets, plus archives and media inside the repository. It also refuses the
game-derived artifacts of the recompilation pipeline: PS2 executables, IRX/ERX and SNR2 modules,
SYSTEM.CNF, generated code (marker line), objects and modules built from it (marker bytes),
VU captures, traces, learned databases, game facts and raw census dumps.

The rules live in tools/guard/rules.json (each rule with a note on what it matches). The guard
prints only rule ids, paths and sizes, never file content.

Sources (exactly one):
  --paths PATH...       files and directories (".git" folders are skipped; symlinks are skipped
                        under the repo policy and followed under the artifact policy)
  --paths-from FILE     one path per line, or NUL-separated with -0; "-" reads stdin;
                        entries that no longer exist are skipped
  --git-staged          blobs staged for the next commit (pre-commit hook)
  --git-range OLD NEW   every blob a commit in OLD..NEW adds or changes, under every path it
                        has there, plus every object reachable from NEW but not from OLD; when
                        OLD is 40 zeros or unknown here, the whole history of NEW
  --git-all             the same for the whole history of every ref
  --pre-push REMOTE     the pushed ranges, read from git's pre-push lines on stdin; a new
                        branch is scanned against the commits REMOTE has now (git ls-remote),
                        or with its whole history when REMOTE cannot be listed

--names-only (with --paths or --paths-from) applies only the name and exact-size rules, opens
no file and does not descend into a directory (git lists a nested repository as "dir/"), so it
is cheap on large ignored files. It also judges listed paths that do not exist by their names,
so a tree listing (git ls-tree of a study clone not yet checked out) can be checked first.

Policies:
  repo (default)  repository content: every name rule (archives and media too); the 1 MiB
                  size cap is off for every policy
  artifact        build and test outputs, release assets: no archive or audio name rules,
                  no size cap; symlinks are followed like uploaders follow them, and one
                  that leaves the scanned folders is a finding (E-SYMLINK-OUTSIDE)

Name rules match the base name and every directory name of a path, so a folder memory card
"Mcd001.ps2/" is caught by its files. Both policies open zip (also behind leading bytes, such
as a self-extractor stub), tar, gzip, bzip2, xz, zlib and lzma-alone content up to 3 levels
deep and judge every member like a file. Members are read up to 64 MiB; a larger member that
is itself an archive is E-MEMBER-TOO-LARGE, and an archive at a fourth level is E-TOO-DEEP.
7z, RAR, zstd, LZ4 and split-zip content cannot be opened and is M-OPAQUE-ARCHIVE.

Output: "GUARD <rule>\\t<path>\\t<size>" per finding; members are shown as "outer!inner",
blobs as "path (sha)". Exit status: 0 clean, 1 findings, 2 usage, rules or git error.
"""

import argparse
import bz2
import fnmatch
import gzip
import hashlib
import io
import json
import lzma
import os
import re
import struct
import subprocess
import sys
import tarfile
import zipfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_RULES = os.path.join(HERE, "guard", "rules.json")
DEFAULT_ALLOWLIST = os.path.join(os.path.dirname(HERE), ".guard-allowlist")
RULES_SCHEMA = "appliance-guard-rules/2"    # 2: elf_type, marker_line and whole_file bytes rules
ZERO = "0" * 40
CHUNK = 1 << 20
ZIP_TAIL = 65536 + 22                # the end-of-central-directory record sits in the last 64 KiB + 22 bytes
LZMA_MEMLIMIT = 1 << 28


class GitError(Exception):
    pass


class Decoder:
    """File-like reader over a raw zlib or lzma-alone stream, decoded in bounded steps. After a
    decoding error, `buf` still holds what was decoded and not yet returned."""

    def __init__(self, raw, kind):
        self.raw, self.zlib = raw, kind == "zlib"
        self.d = (zlib.decompressobj() if self.zlib
                  else lzma.LZMADecompressor(lzma.FORMAT_ALONE, memlimit=LZMA_MEMLIMIT))
        self.buf, self.done = bytearray(), False

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def _step(self):
        d = self.d
        if self.zlib:
            src = d.unconsumed_tail or self.raw.read(CHUNK)
            if not src:
                self.buf += d.flush()
                if not d.eof:
                    raise EOFError("the compressed stream ends early")
            else:
                self.buf += d.decompress(src, CHUNK)
        else:
            src = self.raw.read(CHUNK) if d.needs_input else b""
            if d.needs_input and not src:
                raise EOFError("the compressed stream ends early")
            self.buf += d.decompress(src, CHUNK)
        self.done = d.eof

    def read(self, n=-1):
        while not self.done and (n is None or n < 0 or len(self.buf) < n):
            self._step()
        n = len(self.buf) if n is None or n < 0 else min(n, len(self.buf))
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out


STREAMS = {
    "gzip": lambda f: gzip.GzipFile(fileobj=f, mode="rb"),
    "bzip2": lambda f: bz2.BZ2File(f, mode="rb"),
    "xz": lambda f: lzma.LZMAFile(f, mode="rb", format=lzma.FORMAT_XZ),
    "lzma": lambda f: Decoder(f, "lzma"),
    "zlib": lambda f: Decoder(f, "zlib"),
}
# Name of the decompressed member: "card.gzip" -> "card", "x.tgz" -> "x.tar".
COMPRESSED_SUFFIXES = [(".gzip", ""), (".gz", ""), (".bz2", ""), (".xz", ""), (".lzma", ""),
                       (".tgz", ".tar"), (".tbz2", ".tar"), (".txz", ".tar")]
ARCHIVE_ERRORS = (zipfile.BadZipFile, zipfile.LargeZipFile, tarfile.TarError, lzma.LZMAError,
                  zlib.error, EOFError, OSError, RuntimeError, NotImplementedError, ValueError,
                  MemoryError)


# ----------------------------------------------------------------------------- rules
def hex_tokens(spec):
    s = "".join(spec.split())
    if len(s) % 2 or not s:
        raise ValueError(f"empty or odd-length hex pattern: {spec!r}")
    return [s[i:i + 2] for i in range(0, len(s), 2)]


def hex_pattern(spec):
    """'52 45 ?? 00' -> compiled bytes regex; whitespace is ignored, '??' is any byte."""
    parts = [b"." if t == "??" else re.escape(bytes([int(t, 16)])) for t in hex_tokens(spec)]
    return re.compile(b"".join(parts), re.DOTALL)


def search_stream(rx, width, f):
    """True when rx, which always matches exactly `width` bytes, matches anywhere in the binary
    file f. Read in CHUNK steps; the last width-1 bytes are kept so a match across two chunks
    is found."""
    keep, tail = width - 1, b""
    while True:
        chunk = f.read(CHUNK)
        if not chunk:
            return False
        buf = tail + chunk
        if rx.search(buf):
            return True
        tail = buf[len(buf) - keep:] if keep else b""


def compile_check(rule):
    """Return check(head, size, lower_base, body) -> bool for one content rule. body is None or
    returns a binary file over all the content that was read (only whole_file rules use it)."""
    kind = rule["type"]
    if kind == "bytes":
        rx = hex_pattern(rule["hex"])
        width = len(hex_tokens(rule["hex"]))
        offsets = rule.get("offsets")
        within = rule.get("search_within")
        whole = bool(rule.get("whole_file"))
        size_eq, size_min = rule.get("size_eq"), rule.get("size_min")
        if whole and (offsets is not None or within is not None):
            raise ValueError(f"{rule.get('id')}: whole_file excludes offsets and search_within")

        def check(head, size, base, body=None):
            if size_eq is not None and size != size_eq:
                return False
            if size_min is not None and (size is None or size < size_min):
                return False
            if offsets is not None:
                return any(rx.match(head, off) for off in offsets)
            if (rx.search(head) if within is None else rx.search(head, 0, within)) is not None:
                return True
            if not whole or body is None or (size is not None and size <= len(head)):
                return False
            with body() as f:                      # content beyond the head: stream all of it
                return search_stream(rx, width, f)
        return check
    if kind == "gsdump":
        def check(head, size, base, body=None):
            if len(head) < 20 or head[:4] != b"\xff\xff\xff\xff":
                return False
            _header_size, version, state_size, serial_offset = struct.unpack_from("<4I", head, 4)
            return (serial_offset == rule["serial_offset"] and version < rule["state_version_lt"]
                    and state_size > rule["state_size_gt"])
        return check
    # ELF header fields are read in both byte orders: EI_DATA is one byte anyone can flip, and
    # no real machine or type value collides with a byte-swapped EM_MIPS or PS2 e_type.
    if kind == "elf_machine":
        def check(head, size, base, body=None):
            if len(head) < 20 or head[:4] != b"\x7fELF":
                return False
            return rule["machine"] in struct.unpack_from("<H", head, 18) + struct.unpack_from(">H", head, 18)
        return check
    if kind == "elf_type":
        types = set(rule["e_types"])

        def check(head, size, base, body=None):
            if len(head) < 18 or head[:4] != b"\x7fELF":
                return False
            return bool(types.intersection(struct.unpack_from("<H", head, 16) + struct.unpack_from(">H", head, 16)))
        return check
    if kind == "marker_line":
        marker = bytes.fromhex("".join(hex_tokens(rule["hex"])))
        within = rule.get("search_within")
        alt = b"|".join
        if not rule["line_prefixes"] or not all(rule["line_prefixes"]):
            raise ValueError(f"{rule.get('id')}: line_prefixes must list non-empty comment openers")

        # The whole line is: an optional diff mark (a patch of a generated file), blanks, one
        # comment opener, blanks, the marker, blanks, an optional comment closer, blanks. A line
        # that only mentions the marker never matches. Lines end at LF, CR or CRLF.
        marks = b"".join(re.escape(m.encode()) for m in rule.get("line_marks", []))
        line = re.compile(b"(?:\xef\xbb\xbf)?" + (b"[" + marks + b"]?" if marks else b"")
                          + b"[ \t]*(?:" + alt(re.escape(p.encode()) for p in rule["line_prefixes"])
                          + b")[ \t]*" + re.escape(marker) + b"[ \t]*(?:"
                          + alt(re.escape(s.encode()) for s in rule.get("line_suffixes", [])) + b")?[ \t]*")
        # utf16: the marker in UTF-16LE or BE text (a Windows PowerShell 5.1 '>' redirect writes
        # UTF-16LE): that text is transcoded to UTF-8 and judged by the same line rule.
        wide = ([(marker.decode("latin-1").encode(enc), enc) for enc in ("utf-16-le", "utf-16-be")]
                if rule.get("utf16") else [])

        def has_line(text):
            at = text.find(marker)
            while at >= 0:
                start = max(text.rfind(b"\n", 0, at), text.rfind(b"\r", 0, at)) + 1
                ends = [e for e in (text.find(b"\n", at), text.find(b"\r", at)) if e >= 0]
                if line.fullmatch(text, start, min(ends) if ends else len(text)):
                    return True
                at = text.find(marker, at + 1)
            return False

        def check(head, size, base, body=None):
            text = head if within is None else head[:within]
            if has_line(text):
                return True
            for wide_marker, enc in wide:
                at = text.find(wide_marker)
                if at >= 0:
                    units = text[at % 2:]
                    units = units[:len(units) - len(units) % 2]
                    if has_line(units.decode(enc, "replace").encode("utf-8")):
                        return True
            return False
        return check
    if kind == "text_regex":
        rx = re.compile(rule["regex"].encode())
        names = [n.lower() for n in rule["names"]]

        def check(head, size, base, body=None):
            return any(fnmatch.fnmatchcase(base, n) for n in names) and rx.search(head) is not None
        return check
    raise ValueError(f"unknown content rule type {kind!r} in {rule.get('id')}")


def plausible_stream(kind, head):
    """A weak magic is only a container when its header makes sense. An lzma-alone header is
    the properties byte, a 32-bit dictionary size and a 64-bit size (all ones when unknown)."""
    if kind == "lzma":
        if len(head) < 13:
            return False
        dict_size = int.from_bytes(head[1:5], "little")
        size = int.from_bytes(head[5:13], "little")
        return 4096 <= dict_size <= LZMA_MEMLIMIT and (size == (1 << 64) - 1 or size < 1 << 40)
    return len(head) > 2


def zip_behind_prefix(opener):
    """True for a zip that does not start at offset 0 (a self-extractor stub, a script header, a
    polyglot): zipfile, unzip and 7-Zip all find it from its end-of-central-directory record."""
    with opener() as f:
        f.seek(0, os.SEEK_END)
        size = f.tell()
        f.seek(max(0, size - ZIP_TAIL))
        if b"PK\x05\x06" not in f.read(ZIP_TAIL):
            return False
        f.seek(0)
        try:
            with zipfile.ZipFile(f) as z:
                return bool(z.infolist())
        except ARCHIVE_ERRORS:
            return False


class Rules:
    def __init__(self, path, policy):
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
        if data.get("schema") != RULES_SCHEMA:
            raise ValueError(f"{path}: schema is not {RULES_SCHEMA}")

        def on(rule):
            return policy in rule["policies"]

        limits = data["limits"]
        self.head_bytes = limits["head_bytes"]
        self.max_member = limits["max_member_bytes"]
        self.max_depth = limits["max_archive_depth"]
        self.names = [(r["id"], [p.lower() for p in r["patterns"]]) for r in data["names"] if on(r)]
        self.sizes = [(r["id"], set(r["exact_bytes"])) for r in data["sizes"] if on(r)]
        cap = data["size_cap"]
        self.cap = (cap["id"], cap["max_bytes"]) if on(cap) else None
        self.content = [(r["id"], compile_check(r)) for r in data["content"] if on(r)]
        self.members = [(r["id"], {n.lower() for n in r["names"]})
                        for r in data["archive_members"] if on(r)]
        self.containers = [(c["kind"], c.get("offset", 0), [bytes.fromhex(h) for h in c.get("hex", [])],
                            [n.lower() for n in c.get("names", [])], bool(c.get("probe")))
                           for c in data["containers"]]
        unknown = {c[0] for c in self.containers} - set(STREAMS) - {"zip", "tar"}
        if unknown:
            raise ValueError(f"unknown container kinds: {sorted(unknown)}")

    def detect(self, head, base, opener=None):
        """(kind, lenient) for content to open member by member, or None. Lenient means a weak
        magic (a "probe" container): content that fails to decode is not that format after all,
        and what decoded before the failure is still judged."""
        for kind, offset, magics, names, probe in self.containers:
            if any(fnmatch.fnmatchcase(base, n) for n in names):
                return kind, False
            if any(head.startswith(m, offset) for m in magics):
                if not probe:
                    return kind, False
                if plausible_stream(kind, head):
                    return kind, True
        if opener is not None and zip_behind_prefix(opener):
            return "zip", False
        return None


def load_allowlist(path):
    """'<sha256> <path>' per line, '#' comments. Returns the set of allowed digests."""
    allowed = set()
    if not path or not os.path.exists(path):
        return allowed
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            digest = line.split()[0].lower()
            if not re.fullmatch(r"[0-9a-f]{64}", digest):
                raise ValueError(f"{path}:{n}: expected '<sha256> <path>'")
            allowed.add(digest)
    return allowed


# ----------------------------------------------------------------------------- scanning
def leaf(name):
    return name.replace("\\", "/").rstrip("/").rsplit("/", 1)[-1]


def components(name):
    """Lower-case directory and base names of a path, without '', '.' and '..'."""
    return [p.lower() for p in name.replace("\\", "/").split("/") if p not in ("", ".", "..")]


def inner_name(name):
    low = name.lower()
    for suffix, replacement in COMPRESSED_SUFFIXES:
        if low.endswith(suffix) and len(name) > len(suffix):
            return name[:-len(suffix)] + replacement
    return name


def drain(f):
    total = 0
    while True:
        chunk = f.read(CHUNK)
        if not chunk:
            return total
        total += len(chunk)


class Guard:
    def __init__(self, rules, allowed, follow_links=False, names_only=False):
        self.rules = rules
        self.allowed = allowed
        self.follow = follow_links
        self.names_only = names_only
        self.findings = []            # (rule, where, size or None)
        self._seen = set()
        self._roots = []

    def add(self, rule, where, size):
        if (rule, where) not in self._seen:
            self._seen.add((rule, where))
            self.findings.append((rule, where, size))

    def judge(self, where, name, size, head, opener, depth, digest=None, body=None):
        """Apply every rule to one file, blob or member.

        where: display path; name: its path for the name rules (every component counts);
        head: the first bytes; opener: returns a binary file with the whole content, or None
        when only part of it was read; digest: returns the SHA-256 (top level only, for the
        allow-list); body: returns a binary file over all the content that was read, whole or
        not (default: opener), for the whole_file rules."""
        r = self.rules
        parts = components(name)
        base = parts[-1] if parts else ""
        for rid, patterns in r.names:
            if any(fnmatch.fnmatchcase(part, p) for part in parts for p in patterns):
                self.add(rid, where, size)
        for rid, sizes in r.sizes:
            if size in sizes:
                self.add(rid, where, size)
        if self.names_only:
            return
        body = body or opener
        for rid, check in r.content:
            if check(head, size, base, body):
                self.add(rid, where, size)
        if depth == 0 and r.cap and size > r.cap[1] and (digest is None or digest() not in self.allowed):
            self.add(r.cap[0], where, size)
        try:
            found = r.detect(head, base, opener)
        except OSError:
            self.add("E-UNREADABLE-ARCHIVE", where, size)
            return
        if found is None:
            return
        kind, lenient = found
        if opener is None:
            self.add("E-MEMBER-TOO-LARGE", where, size)
        elif depth >= r.max_depth:
            self.add("E-TOO-DEEP", where, size)
        else:
            try:
                self.open_container(kind, where, leaf(name), opener, depth + 1, lenient)
            except ARCHIVE_ERRORS:
                self.add("E-UNREADABLE-ARCHIVE", where, size)

    def judge_data(self, where, name, size, data, depth):
        whole = len(data) >= size
        self.judge(where, name, size, data[:self.rules.head_bytes],
                   (lambda: io.BytesIO(data)) if whole else None, depth, body=lambda: io.BytesIO(data))

    def open_container(self, kind, where, name, opener, depth, lenient=False):
        if kind == "zip":
            self.scan_zip(where, opener, depth)
        elif kind == "tar":
            with opener() as f:
                self.scan_tar(where, f, depth)
        else:
            self.scan_stream(kind, where, name, opener, depth, lenient)

    def scan_zip(self, where, opener, depth):
        with opener() as f, zipfile.ZipFile(f) as z:
            infos = [i for i in z.infolist() if not i.is_dir()]
            leaves = {leaf(i.filename).lower() for i in infos}
            for rid, names in self.rules.members:
                if leaves & names:
                    self.add(rid, where, None)
            for info in infos:
                with z.open(info) as m:
                    data = m.read(self.rules.max_member)
                self.judge_data(f"{where}!{info.filename}", info.filename, info.file_size, data, depth)

    def scan_tar(self, where, f, depth):
        with tarfile.open(fileobj=f, mode="r|") as t:
            for m in t:
                if m.isfile():
                    data = t.extractfile(m).read(self.rules.max_member)
                    self.judge_data(f"{where}!{m.name}", m.name, m.size, data, depth)

    def scan_stream(self, kind, where, name, opener, depth, lenient):
        """A gzip, bzip2, xz, zlib or lzma stream: a compressed tar, or a single member. A
        lenient stream that fails to decode is judged on what decoded before the failure."""
        limit, data = self.rules.max_member, b""
        with opener() as raw, STREAMS[kind](raw) as s:
            try:
                data = s.read(limit)
                is_tar = self.rules.detect(data[:self.rules.head_bytes], "") == ("tar", False)
                size = None if is_tar else len(data) + drain(s)
            except ARCHIVE_ERRORS:
                if not lenient:
                    raise
                data = data or bytes(getattr(s, "buf", b"")[:limit])
                if not data:
                    return                     # nothing decodes: not this format after all
                is_tar, size = False, len(data)
        if is_tar:
            with opener() as raw, STREAMS[kind](raw) as s:
                self.scan_tar(where, s, depth)
        else:
            member = inner_name(name)
            self.judge_data(f"{where}!{member}", member, size, data, depth)

    # -- files on disk
    def outside(self, path):
        real = os.path.realpath(path)
        return not any(real == r or real.startswith(r.rstrip(os.sep) + os.sep) for r in self._roots)

    def scan_file(self, path, name):
        if os.path.islink(path):
            if not self.follow or not os.path.isfile(path):
                return
            if self.outside(path):
                self.add("E-SYMLINK-OUTSIDE", path, None)
        elif not os.path.isfile(path):
            return
        size = os.path.getsize(path)
        if self.names_only:
            self.judge(path, name, size, b"", None, 0)
            return
        with open(path, "rb") as f:
            head = f.read(self.rules.head_bytes)

        def digest():
            h = hashlib.sha256()
            with open(path, "rb") as f:
                for chunk in iter(lambda: f.read(CHUNK), b""):
                    h.update(chunk)
            return h.hexdigest()

        self.judge(path, name, size, head, lambda: open(path, "rb"), 0, digest)

    def walk(self, top):
        label = os.path.basename(os.path.normpath(top))
        seen = set()
        for root, dirs, files in os.walk(top, followlinks=self.follow):
            if self.follow:                     # a link back to an ancestor must not loop
                st = os.stat(root)
                if (st.st_dev, st.st_ino) in seen:
                    dirs[:] = []
                    continue
                seen.add((st.st_dev, st.st_ino))
            dirs[:] = sorted(d for d in dirs if d != ".git")
            if self.follow:
                for d in dirs:
                    full = os.path.join(root, d)
                    if os.path.islink(full) and self.outside(full):
                        self.add("E-SYMLINK-OUTSIDE", full, None)
            rel = os.path.relpath(root, top)
            for fn in sorted(files):
                self.scan_file(os.path.join(root, fn), os.path.join(label, rel, fn))

    def scan_paths(self, paths, missing_ok=False):
        if self.follow:
            self._roots = [os.path.realpath(p) for p in paths if os.path.lexists(p)]
        for p in paths:
            if os.path.isdir(p) and self.names_only:
                # Judged by its name only and never walked: git lists a nested repository as "dir/".
                self.judge(p, p, None, b"", None, 0)
            elif os.path.isdir(p) and (self.follow or not os.path.islink(p)):
                self.walk(p)
            elif os.path.lexists(p):
                self.scan_file(p, p)
            else:
                if self.names_only:
                    # A listing such as `git ls-tree` of a clone not checked out yet: names only.
                    self.judge(p, p, None, b"", None, 0)
                if not missing_ok:
                    self.add("E-MISSING", p, None)


# ----------------------------------------------------------------------------- git sources
def git(*args, stdin=b"", env=None):
    try:
        r = subprocess.run(["git", *args], input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           env=env, check=False)
    except OSError as e:
        raise GitError(f"cannot run git: {e}")
    if r.returncode != 0:
        raise GitError(f"git {' '.join(args)} failed: {r.stderr.decode(errors='replace').strip()}")
    return r.stdout


def known_commit(rev):
    if not rev or rev == ZERO:
        return False
    r = subprocess.run(["git", "cat-file", "-e", rev + "^{commit}"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
    return r.returncode == 0


def known_commits(shas):
    """The commits among shas (peeled, for tags) that exist in this repository."""
    shas = [s for s in shas if re.fullmatch(r"[0-9a-f]{40,64}", s) and s.strip("0")]
    if not shas:
        return []
    out = git("cat-file", "--batch-check", stdin="".join(f"{s}^{{commit}}\n" for s in shas).encode())
    found = set()
    for line in out.decode().splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] == "commit":
            found.add(parts[0])
    return sorted(found)


def remote_commits(remote):
    """Commits the remote has now that also exist here, from `git ls-remote`. Remote-tracking
    refs are never trusted for this: in a clone made before a history rewrite they still point
    at the old history. An empty list (the remote cannot be listed, or holds nothing known
    here) means the whole history of the pushed commits is scanned."""
    env = dict(os.environ, GIT_TERMINAL_PROMPT="0")
    try:
        r = subprocess.run(["git", "ls-remote", "--", remote], stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, check=False, timeout=300)
    except (OSError, subprocess.TimeoutExpired) as e:
        print(f"guard: cannot list {remote} ({e}); scanning the whole history of the pushed commits",
              file=sys.stderr)
        return []
    if r.returncode != 0:
        print(f"guard: cannot list {remote}; scanning the whole history of the pushed commits", file=sys.stderr)
        return []
    return known_commits({line.split()[0] for line in r.stdout.decode(errors="replace").splitlines() if line.strip()})


def history_pairs(revs, all_refs=False):
    """(object, path) pairs for the commits selected by revs ("<new>", "^<old>") or every ref.

    `git rev-list --objects` names each object once, under one path, and leaves out objects
    reachable from the excluded side, so a blob pushed as "key.p12" and renamed in the next
    commit, or added as "game.cue" with the content of an older "notes.txt", would never meet a
    name rule. So every blob a commit adds or changes is listed under the path it has in that
    commit (merges against each parent), and the rev-list objects are added for completeness."""
    common = ["--all"] if all_refs else []
    stdin = "".join(f"{r}\n" for r in revs).encode()
    out = git("-c", "log.diffMerges=separate", "log", "--raw", "-z", "--no-abbrev", "--no-renames",
              "--no-color", "--no-show-signature", "-m", "--root", "--format=", "--diff-filter=ACMT",
              *common, "--stdin", stdin=stdin)
    fields = out.split(b"\0")
    i = 0
    while i < len(fields):
        meta = fields[i].lstrip(b"\n")
        if meta.startswith(b":") and i + 1 < len(fields):
            cols = meta[1:].split()
            if len(cols) >= 4:
                yield cols[3].decode(), fields[i + 1].decode("utf-8", "surrogateescape")
            i += 2
        else:
            i += 1
    out = git("rev-list", "--objects", *common, "--stdin", stdin=stdin)
    for line in out.decode("utf-8", "surrogateescape").splitlines():
        sha, _, path = line.partition(" ")
        if path:
            yield sha, path


def range_revs(old, new):
    """Revisions for the objects introduced by old..new, or None for a deletion."""
    if new == ZERO:
        return None
    return [new, f"^{old}"] if known_commit(old) else [new]


def staged_pairs():
    changed = set(git("diff", "--cached", "--name-only", "-z", "--no-renames",
                      "--diff-filter=ACMRT").split(b"\0")) - {b""}
    for entry in git("ls-files", "--stage", "-z").split(b"\0"):
        meta, _, path = entry.partition(b"\t")
        if path in changed:
            yield meta.split()[1].decode(), path.decode("utf-8", "surrogateescape")


class BlobReader:
    """Streams objects through one `git cat-file --batch` process."""

    def __init__(self):
        try:
            self.proc = subprocess.Popen(["git", "cat-file", "--batch"], stdin=subprocess.PIPE,
                                         stdout=subprocess.PIPE)
        except OSError as e:
            raise GitError(f"cannot run git: {e}")

    def read(self, sha, keep_whole_up_to, head_bytes):
        """Return (size, kept bytes, sha256) for a blob, or None for anything else. The whole
        blob is kept when it is at most keep_whole_up_to bytes, else only its head."""
        self.proc.stdin.write(sha.encode() + b"\n")
        self.proc.stdin.flush()
        header = self.proc.stdout.readline().split()
        if len(header) != 3:                       # "<sha> missing"
            return None
        kind, size = header[1], int(header[2])
        keep = size if size <= keep_whole_up_to else head_bytes
        h, kept, left = hashlib.sha256(), [], size
        while left:
            chunk = self.proc.stdout.read(min(left, CHUNK))
            if not chunk:
                raise GitError("git cat-file ended early")
            left -= len(chunk)
            h.update(chunk)
            room = keep - sum(len(k) for k in kept)
            if room > 0:
                kept.append(chunk[:room])
        self.proc.stdout.read(1)                   # the newline after every object
        return (size, b"".join(kept), h.hexdigest()) if kind == b"blob" else None

    def close(self):
        self.proc.stdin.close()
        self.proc.wait()


def scan_blobs(guard, pairs):
    """pairs: (object sha, path); each blob is read once and judged under each of its paths."""
    by_sha = {}
    for sha, path in pairs:
        by_sha.setdefault(sha, {})[path] = None
    if not by_sha:
        return
    rules = guard.rules
    reader = BlobReader()
    try:
        for sha, paths in by_sha.items():
            blob = reader.read(sha, rules.max_member, rules.head_bytes)
            if blob is None:
                continue
            size, data, digest = blob
            opener = (lambda d=data: io.BytesIO(d)) if len(data) == size else None
            for path in paths:
                guard.judge(f"{path} ({sha[:12]})", path, size, data[:rules.head_bytes],
                            opener, 0, lambda d=digest: d, body=lambda d=data: io.BytesIO(d))
    finally:
        reader.close()


# ----------------------------------------------------------------------------- main
def read_path_list(src, nul):
    if src == "-":
        data = sys.stdin.buffer.read()
    else:
        with open(src, "rb") as f:
            data = f.read()
    entries = data.split(b"\0") if nul else [e.rstrip(b"\r") for e in data.split(b"\n")]
    return [os.fsdecode(e) for e in entries if e]


def pre_push(guard, remote):
    tips = None
    for line in sys.stdin:
        parts = line.split()
        if len(parts) != 4 or parts[1] == ZERO:
            continue                                # a deletion uploads nothing
        local, old = parts[1], parts[3]
        if known_commit(old):                       # the remote has old, so it has its history
            revs = [local, f"^{old}"]
        else:                                       # a new branch, or a remote ref unknown here
            if tips is None:
                tips = remote_commits(remote)
            revs = [local] + [f"^{t}" for t in tips]
        scan_blobs(guard, history_pairs(revs))


def main(argv=None):
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):          # paths may not be valid in the console code page
            stream.reconfigure(errors="backslashreplace")
    ap = argparse.ArgumentParser(prog="guard.py", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--policy", choices=["repo", "artifact"], default="repo")
    ap.add_argument("--rules", default=DEFAULT_RULES, help="rule file (default: %(default)s)")
    ap.add_argument("--allowlist", default=DEFAULT_ALLOWLIST,
                    help="size-cap allow-list, '<sha256> <path>' per line (default: %(default)s)")
    ap.add_argument("-0", "--null", action="store_true", help="--paths-from entries are NUL-separated")
    ap.add_argument("--names-only", action="store_true",
                    help="with --paths/--paths-from: name and exact-size rules only, no file is opened")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--paths", nargs="+", metavar="PATH")
    src.add_argument("--paths-from", metavar="FILE")
    src.add_argument("--git-staged", action="store_true")
    src.add_argument("--git-range", nargs=2, metavar=("OLD", "NEW"))
    src.add_argument("--git-all", action="store_true")
    src.add_argument("--pre-push", metavar="REMOTE")
    a = ap.parse_args(argv)
    if a.names_only and not (a.paths or a.paths_from):
        ap.error("--names-only needs --paths or --paths-from")

    try:
        guard = Guard(Rules(a.rules, a.policy), load_allowlist(a.allowlist),
                      follow_links=a.policy == "artifact", names_only=a.names_only)
    except (OSError, ValueError, KeyError, TypeError) as e:
        print(f"guard: cannot load the rules or the allow-list: {e}", file=sys.stderr)
        return 2
    try:
        if a.paths:
            guard.scan_paths(a.paths)
        elif a.paths_from:
            guard.scan_paths(read_path_list(a.paths_from, a.null), missing_ok=True)
        elif a.git_staged:
            scan_blobs(guard, staged_pairs())
        elif a.git_range:
            revs = range_revs(a.git_range[0], a.git_range[1])
            if revs:
                scan_blobs(guard, history_pairs(revs))
        elif a.git_all:
            scan_blobs(guard, history_pairs([], all_refs=True))
        else:
            pre_push(guard, a.pre_push)
    except GitError as e:
        print(f"guard: {e}", file=sys.stderr)
        return 2
    except OSError as e:
        print(f"guard: {e}", file=sys.stderr)
        return 2

    for rule, where, size in guard.findings:
        print(f"GUARD {rule}\t{where}\t{'-' if size is None else size}")
    sys.stdout.flush()
    if guard.findings:
        print(f"guard: {len(guard.findings)} finding(s), listed above as GUARD <rule> <path> <size>. Game data "
              "(disc images, BIOS files, memory cards, saves, GS dumps), game-derived files (the game's "
              "executables and modules, code generated from them, modules built from that code, traces, "
              "learned databases, game facts), archives, crash dumps and secrets never go "
              "into the repository, a build output or a release. To take a file out of the commit: "
              "git restore --staged <file>. Never change the rules or the allow-list, and never rename, "
              "split, compress or edit a file, to get past this.",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
