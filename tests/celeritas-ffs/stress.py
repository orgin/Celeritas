#!/usr/bin/env python3
"""
Random write test of the Celeritas host FFS engine (through ffstest), with
a shadow copy of what the partition should hold. After the operations it
checks that
  - the engine reads back exactly the shadow (sizes, data, protection,
    comments, directories),
  - amitools' fsck finds the partition clean,
  - amitools' xdftool reads the same files and data.

  stress.py FFSTEST XDFTOOL IMAGE BLOCKSIZE OPS SEED
  (NOLINKS=1: without link operations, which amitools' fsck reports as
  invalid blocks although they are valid; LONGNAMES=0: names of at most
  30 characters, for formats without long names)

SPDX-License-Identifier: GPL-2.0-or-later
"""
import os
import random
import subprocess
import sys
import tempfile
import zlib

FFSTEST, XDF, IMG, BS, OPS, SEED = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6])
rnd = random.Random(SEED)
tmp = tempfile.mkdtemp()
image = f"{IMG}@{BS}"

files = {}     # path -> {'data': bytes, 'prot': int, 'comment': str}
dirs = {""}    # paths of directories ("" = root)
links = {}     # soft link path -> text
hard = {}      # hard link path -> target path


def run(*args, ok=True):
    # Amiga names are Latin-1: the engine gets Latin-1 bytes
    r = subprocess.run([FFSTEST.encode(), image.encode()] + [a.encode("latin-1") for a in args],
                       capture_output=True, text=True, encoding="latin-1")
    if ok and r.returncode != 0:
        raise SystemExit(f"ffstest {' '.join(args)} failed: {r.stderr.strip()}")
    return r


# names over 30 characters only where the format has long names (DOS\6, \7)
LONGNAMES = os.environ.get("LONGNAMES", "1") != "0"


def name(longok=True):
    base = rnd.choice(["a", "file", "Data", "x", "Long name with spaces" if LONGNAMES else "Name with spaces",
                       "émile", "test.info"])
    n = f"{base}{rnd.randrange(1000)}"
    if longok and LONGNAMES and rnd.random() < 0.2:
        n += "_" + "y" * rnd.randrange(20, 80)
    return n


def children(d):
    pre = d + "/" if d else ""
    return [p for p in list(files) + list(dirs) + list(links) + list(hard)
            if p.startswith(pre) and p != d and "/" not in p[len(pre):]]


def exists_ci(path):
    low = path.lower()
    return any(p.lower() == low for p in list(files) + list(dirs) + list(links) + list(hard))


def write_host(data):
    f = os.path.join(tmp, "d")
    open(f, "wb").write(data)
    return f


for i in range(OPS):
    # NOLINKS=1: no link operations (amitools' fsck does not know link entries)
    lw = 0 if os.environ.get("NOLINKS") else 3
    op = rnd.choices(["mkdir", "put", "putat", "trunc", "rm", "mv", "comment", "prot", "slink", "link", "rmdir"],
                     [8, 25, 10, 8, 10, 10, 6, 5, lw, lw, 3])[0]
    d = rnd.choice(sorted(dirs))
    pre = d + "/" if d else ""
    if op == "mkdir":
        p = pre + name()
        if exists_ci(p):
            continue
        run("mkdir", p)
        dirs.add(p)
    elif op == "put":
        p = pre + name()
        if exists_ci(p) and p not in files:
            continue
        size = rnd.choice([0, 1, BS - 1, BS, BS + 1, rnd.randrange(5000), rnd.randrange(300000), rnd.randrange(2500000)])
        data = rnd.randbytes(size)
        run("put", write_host(data), p)
        files[p] = {"data": data, "prot": files.get(p, {}).get("prot", 0), "comment": files.get(p, {}).get("comment", "")}
    elif op == "putat" and files:
        p = rnd.choice(sorted(files))
        old = files[p]["data"]
        pos = rnd.randrange(len(old) + 1)
        add = rnd.randbytes(rnd.choice([1, 100, BS, rnd.randrange(400000)]))
        run("putat", write_host(add), p, str(pos))
        files[p]["data"] = old[:pos] + add + old[pos + len(add):]
    elif op == "trunc" and files:
        p = rnd.choice(sorted(files))
        old = files[p]["data"]
        size = rnd.choice([0, len(old) // 2, len(old) + rnd.randrange(70000)])
        run("trunc", p, str(size))
        files[p]["data"] = old[:size] + bytes(max(0, size - len(old)))
    elif op == "rm" and files:
        p = rnd.choice(sorted(files))
        run("rm", p)
        linked = [h for h, t in hard.items() if t == p]
        if linked:
            # as FFS: the file moves to its newest hard link, which stops
            # being a link; the other links now point at the new place
            # (with the link's protection and comment: the defaults here)
            newp = linked[-1]
            del hard[newp]
            files[newp] = {"data": files.pop(p)["data"], "prot": 0, "comment": ""}
            for h in linked[:-1]:
                hard[h] = newp
        else:
            del files[p]
    elif op == "rmdir" and len(dirs) > 1:
        p = rnd.choice(sorted(dirs - {""}))
        if children(p) or any(t == p for t in hard.values()):
            r = run("rm", p, ok=False)
            assert r.returncode != 0, "delete of a non-empty directory succeeded"
            continue
        run("rm", p)
        dirs.discard(p)
    elif op == "mv" and files:
        p = rnd.choice(sorted(files))
        q = rnd.choice(sorted(dirs))
        np = (q + "/" if q else "") + name()
        if exists_ci(np):
            continue
        run("mv", p, np)
        files[np] = files.pop(p)
        for h, t in hard.items():
            if t == p:
                hard[h] = np
    elif op == "comment" and files:
        p = rnd.choice(sorted(files))
        c = rnd.choice(["", "short", "a comment of medium length " * 2, "z" * rnd.randrange(70, 80), "long" * 25])
        if len(c) > 79:
            # FFS allows 79 characters at most: refused, comment unchanged
            r = run("comment", p, c, ok=False)
            assert r.returncode != 0, "a comment over 79 characters was accepted"
            continue
        run("comment", p, c)
        files[p]["comment"] = c
    elif op == "prot" and files:
        p = rnd.choice(sorted(files))
        v = rnd.choice([0, 0x2, 0xf0, 0x40])
        run("prot", p, f"{v:x}")
        files[p]["prot"] = v
    elif op == "slink":
        p = pre + name(False)
        if exists_ci(p):
            continue
        t = rnd.choice(["Data:target", "/rel/path", "C:Copy"])
        run("slink", p, t)
        links[p] = t
    elif op == "link" and files:
        p = pre + name(False)
        if exists_ci(p):
            continue
        t = rnd.choice(sorted(files))
        run("link", p, t)
        hard[p] = t

# ---- checks ----
fail = 0
tree = run("tree").stdout.splitlines()
seen = {}
for line in tree:
    if line.startswith("F "):
        parts = line.split(None, 4)
        seen[parts[4]] = ("F", int(parts[1]), int(parts[2], 16), parts[3])
    elif line.startswith("D "):
        seen[line.split(None, 2)[2]] = ("D",)
    elif line.startswith("L "):
        p, t = line.split(None, 2)[2].split(" -> ", 1)
        seen[p] = ("L", t)
for p, f in files.items():
    s = seen.get(p)
    want = ("F", len(f["data"]), f["prot"], "%08x" % zlib.crc32(f["data"]))
    if s != want:
        print("MISMATCH", p, s, want)
        fail += 1
for p, t in hard.items():
    f = files.get(t)
    s = seen.get(p)
    if not f or s is None or s[1] != len(f["data"]) or s[3] != "%08x" % zlib.crc32(f["data"]):
        print("HARDLINK MISMATCH", p, t, s)
        fail += 1
for p in dirs - {""}:
    if seen.get(p) != ("D",):
        print("DIR MISSING", p)
        fail += 1
for p, t in links.items():
    if seen.get(p) != ("L", t):
        print("SOFTLINK MISMATCH", p, seen.get(p), t)
        fail += 1
extra = set(seen) - set(files) - dirs - set(links) - set(hard)
for p in extra:
    print("EXTRA", p)
    fail += 1
# comments through ls of each directory
for d in sorted(dirs):
    out = run("ls", d).stdout.splitlines() if d else run("ls", "").stdout.splitlines()
    for line in out:
        nm = line[:40].rstrip() if len(line) > 40 else line.split()[0]
        p = (d + "/" if d else "") + nm
        if p in files:
            c = line.split(None)[-1] if files[p]["comment"] else ""
            if files[p]["comment"] and not line.rstrip().endswith(files[p]["comment"].strip()):
                print("COMMENT MISMATCH", p, repr(line[-60:]), repr(files[p]["comment"]))
                fail += 1

r = subprocess.run([XDF, IMG, "open", f"bs={BS}", "+", "fsck"], capture_output=True, text=True, errors="replace")
clean = "Filesystem is clean" in r.stdout
if not clean:
    print("FSCK:", (r.stdout + r.stderr)[-2000:])
    fail += 1
# xdftool reads every file
for p, f in list(files.items())[:400]:
    out = os.path.join(tmp, "x")
    r = subprocess.run([XDF, IMG, "open", f"bs={BS}", "+", "read", p, out], capture_output=True, text=True, errors="replace")
    if r.returncode != 0 or open(out, "rb").read() != f["data"]:
        print("XDFTOOL READ MISMATCH", p, r.stderr[-200:])
        fail += 1
# directory caches (DOS\4, \5): what each directory's cache should hold
r = run("dccheck", ok=False)
if r.returncode != 0:
    print("DIRCACHE:", r.stderr[-2000:])
    fail += 1
print(f"seed {SEED}: {OPS} ops, {len(files)} files, {len(dirs) - 1} dirs, {len(links)} soft, {len(hard)} hard links; "
      f"fsck {'clean' if clean else 'NOT CLEAN'}; {fail} problems")
sys.exit(1 if fail else 0)
