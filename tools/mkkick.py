#!/usr/bin/env python3
"""
mkkick.py: adds celfs (the Celeritas file system, amigaos/guest/celfs.c) to
an AmigaOS 4 Kickstart zip as booted by QEMU's AmigaOne machine
(-kernel bboot -initrd KICKSTART.zip).

    tools/mkkick.py SRC.zip DST.zip [CELFS_KMOD]

SRC.zip: a zip of a Kickstart drawer (Kickstart/Kicklayout and the
Kickstart/*.kmod modules). DST.zip gets the same contents with
Kickstart/celfs.kmod added and "MODULE Kickstart/celfs.kmod" in the
Kicklayout right after every "MODULE Kickstart/fastfilesystem" line (any
letter case; celfs takes over
the DOS\\7 file system, so it must come after it). An older celfs.kmod in
SRC is replaced. CELFS_KMOD defaults to amigaos/guest/build/celfs-handler.

For a system that boots its Kickstart from disk instead, do the same by
hand: copy celfs-handler to SYS:Kickstart/celfs.kmod and add the MODULE
line after fastfilesystem in SYS:Kickstart/Kicklayout.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import hashlib
import os
import sys
import zipfile


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__.strip().split('\n\n')[1])
    src, dst = sys.argv[1], sys.argv[2]
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    kmod = sys.argv[3] if len(sys.argv) == 4 else os.path.join(here, 'amigaos', 'guest', 'build', 'celfs-handler')
    if not os.path.exists(kmod):
        sys.exit(f'{kmod}: not found (build amigaos/guest first)')
    zi = zipfile.ZipFile(src)
    tmp = dst + '.new'
    zo = zipfile.ZipFile(tmp, 'w', zipfile.ZIP_DEFLATED)
    seen = False
    for it in zi.infolist():
        if it.filename.endswith('celfs.kmod'):
            continue  # an older one: replaced below
        data = zi.read(it.filename)
        if it.filename.endswith('Kicklayout'):
            out, found = [], False
            for line in data.decode('latin-1').splitlines(keepends=True):
                key = line.strip().lower()
                if key == 'module kickstart/celfs.kmod':
                    continue  # an older line: put back after the file system
                out.append(line)
                if key == 'module kickstart/fastfilesystem':
                    out.append('MODULE Kickstart/celfs.kmod\n')
                    found = True
            if not found:
                zo.close()
                os.unlink(tmp)
                sys.exit(f'no "MODULE Kickstart/fastfilesystem" line in the Kicklayout of {src}')
            data = ''.join(out).encode('latin-1')
            seen = True
        zo.writestr(it, data)
    if not seen:
        zo.close()
        os.unlink(tmp)
        sys.exit(f'no Kicklayout in {src}')
    zo.write(kmod, 'Kickstart/celfs.kmod')
    zo.close()
    zi.close()  # Windows: an open SRC cannot be replaced when DST is SRC
    os.replace(tmp, dst)
    md5 = hashlib.md5(open(dst, 'rb').read()).hexdigest()[:8]
    print(f'{os.path.basename(dst)} <- {os.path.basename(src)}: {dst} ({md5})')


if __name__ == '__main__':
    main()
