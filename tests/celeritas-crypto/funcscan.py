#!/usr/bin/env python3
"""
funcscan.py: checks whether guest binaries (an AmiSSL library, for example)
hold the routines Celeritas recognises (target/ppc/celeritas_funcs.c).

    python3 -I tests/celeritas-crypto/funcscan.py LIBRARY...

The first word, length and masked hash of each routine are read from
celeritas_funcs.c itself, so this stays in step with QEMU. Every 4-byte
aligned file offset that starts with a routine's first word is hashed the
same way QEMU hashes the guest's code (addi/addis immediates and branch
offsets masked: they change when the library is relinked). Prints the file
offsets found for each routine; exit status 1 when one is missing.

Copyright (c) 2026 Celeritas contributors
SPDX-License-Identifier: GPL-2.0-or-later
"""
import os
import re
import struct
import sys

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "target", "ppc", "celeritas_funcs.c")


def table():
    text = open(SRC).read()
    rows = re.findall(r"\[CEL_FN_(\w+)\]\s*=\s*\{\s*(0x[0-9a-f]+),\s*(\d+),\s*(0x[0-9a-f]+)ull\s*\}", text)
    if not rows:
        sys.exit(f"no routine table found in {SRC}")
    return [(name, int(first, 16), int(words), int(h, 16)) for name, first, words, h in rows]


def mask(w):
    op = w >> 26
    if op in (14, 15):
        return w & 0xFFFF0000
    if op == 18:
        return w & 0xFC000003
    return w


def code_hash(words):
    h = 0xCBF29CE484222325
    for w in words:
        h = ((h ^ mask(w)) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def main(paths):
    funcs = table()
    missing = 0
    for path in paths:
        data = open(path, "rb").read()
        n = len(data) // 4
        words = struct.unpack(">%dI" % n, data[: n * 4])
        starts = {}
        firsts = {f[1] for f in funcs}
        for i, w in enumerate(words):
            if w in firsts:
                starts.setdefault(w, []).append(i)
        print(path)
        for name, first, count, h in funcs:
            hits = [i * 4 for i in starts.get(first, []) if i + count <= n and code_hash(words[i : i + count]) == h]
            missing += not hits
            print(f"  {name:<12} {' '.join(hex(x) for x in hits) if hits else 'NOT FOUND'}")
    return 1 if missing else 0


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__.strip().splitlines()[2].strip())
    sys.exit(main(sys.argv[1:]))
