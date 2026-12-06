#!/usr/bin/env python3
# fdcfmt_qtest.py QEMU [WORKDIR]: drives the AmigaOne's floppy controller through qtest, with no
# guest code, to check FORMAT TRACK (CELERITAS_FDC_FORMAT, hw/block/fdc.c) byte by byte:
# non-DMA formats of cylinder 5 head 0 (filler E5) and head 1 (filler 5A, one ID out of range),
# a write-protected disk, and a format with the DMA gate on (old behaviour: ends at once).
# A blank 1.44 MB image (AA bytes) is made in WORKDIR (default: the current directory).
# Exit 0 = all passed. With CELERITAS_FDC_FORMAT=0 (or standard QEMU) it stops at the first
# format: the command ends before its ID bytes are taken.
import atexit, os, subprocess, sys
Q = sys.argv[1]
WORK = sys.argv[2] if len(sys.argv) > 2 else '.'
BIOS = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'pc-bios')
IMG = os.path.join(WORK, 'fdcfmt_qtest.img')
SPT = 18; SIZE = 1474560
procs = []
atexit.register(lambda: [q.kill() for q in procs if q.poll() is None])
def start(ro):
    global p
    open(IMG, 'wb').write(bytes([0xAA]) * SIZE)
    p = subprocess.Popen([Q, '-L', BIOS, '-machine', 'amigaone', '-display', 'none', '-qtest', 'stdio',
         '-drive', f'if=floppy,format=raw,file={IMG},index=0' + (',readonly=on' if ro else '')],
         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)
    procs.append(p)
    pcicfg_wb(0x85, 0x02)             # VT82C686B super I/O config ports on
    wb(0x3f0, 0xe2); wb(0x3f1, 0x1f)  # function select: floppy controller on
    pcicfg_wb(0x85, 0x00)             # config ports off again
def cmd(c):
    p.stdin.write(c + '\n'); p.stdin.flush()
    while True:
        l = p.stdout.readline()
        if l.startswith('OK') or l.startswith('ERR') or l == '': return l.strip()
IO = 0xfe000000
def wb(a, v): cmd(f'writeb {IO + a:#x} {v:#x}')
def rb(a): return int(cmd(f'readb {IO + a:#x}').split()[1], 16)
def pcicfg_wb(reg, v):  # VIA ISA bridge, bus 0 dev 7 fn 0; Articia config regs are little endian
    a = 0x80000000 | (7 << 11) | (reg & 0xfc)
    cmd(f'writel {0xfec00cf8:#x} {int.from_bytes(a.to_bytes(4, "little"), "big"):#x}')
    cmd(f'writeb {0xfee00cfc + (reg & 3):#x} {v:#x}')
def msr(): return rb(0x3f4)
def out(*bs):
    for b in bs:
        for _ in range(100):
            m = msr()
            if m & 0xc0 == 0x80: break
        else: raise SystemExit(f'not ready to write, MSR {m:#x}')
        wb(0x3f5, b)
def res(n):
    r = []
    for _ in range(n):
        for _ in range(100):
            m = msr()
            if m & 0xc0 == 0xc0: break
        else: raise SystemExit(f'no result byte, MSR {m:#x}, got {r}')
        r.append(rb(0x3f5))
    return r
fails = 0
def check(name, ok):
    global fails
    print(('PASS ' if ok else 'FAIL ') + name); fails += not ok
def reset(dma):
    wb(0x3f2, 0x00); wb(0x3f2, 0x1c if dma else 0x14)  # motor A, nRESET, DMA gate
    for _ in range(4): out(0x08); res(2)
    wb(0x3f7, 0x00)            # 500 kbit/s = 1.44 MB
    out(0x03, 0xdf, 0x02 | (0 if dma else 1))  # SPECIFY (ND = non-DMA)
    out(0x07, 0x00); out(0x08); res(2)        # RECALIBRATE + SENSE
    out(0x0f, 0x00, 5); out(0x08); st = res(2)  # SEEK cylinder 5
    return st
def fmt(head, filler, ids):
    out(0x4d, head << 2, 0x02, len(ids), 0x6c, filler)
    for c, h, r, n in ids: out(c, h, r, n)
    return res(7)
start(False)
st = reset(False)
check(f'seek to 5 (sense {st[0]:#x} {st[1]})', st[1] == 5)
r = fmt(0, 0xe5, [(5, 0, s, 2) for s in range(1, SPT + 1)])
check(f'format c5 h0 result {[hex(x) for x in r]}', r[0] & 0xc0 == 0 and r[1] == 0 and r[3] == 5 and r[4] == 0)
ids = [(5, 1, s, 2) for s in range(1, SPT + 1)]; ids[3] = (5, 1, 0x20, 2)  # sector 4 not in the image's range
r = fmt(1, 0x5a, ids)
check(f'format c5 h1 result {[hex(x) for x in r]}', r[0] & 0xc0 == 0 and r[0] & 4 and r[4] == 1)
# DMA gate on: the format keeps the old behaviour (ends at once, nothing written)
reset(True)
r = fmt(0, 0x11, [])  # no ID bytes are taken
check(f'DMA-mode format ends at once {[hex(x) for x in r]}', len(r) == 7)
check('controller back in command phase', msr() & 0xd0 == 0x80)
p.kill(); p.wait()  # blk_pwrite is synchronous: the image is complete
d = open(IMG, 'rb').read()
def sect(c, h, s): o = ((c * 2 + h) * SPT + s - 1) * 512; return d[o:o + 512]
check('c5 h0: all 18 sectors E5', all(sect(5, 0, s) == bytes([0xe5]) * 512 for s in range(1, 19)))
check('c5 h1: sectors 1-3, 5-18 5A', all(sect(5, 1, s) == bytes([0x5a]) * 512 for s in range(1, 19) if s != 4))
check('c5 h1: sector 4 (ID R=0x20) untouched', sect(5, 1, 4) == bytes([0xaa]) * 512)
o0 = (5 * 2) * SPT * 512; o1 = (5 * 2 + 2) * SPT * 512
check('rest of the image untouched', d[:o0] == bytes([0xaa]) * o0 and d[o1:] == bytes([0xaa]) * (SIZE - o1))
start(True)
reset(False)
r = fmt(0, 0xe5, [(5, 0, s, 2) for s in range(1, SPT + 1)][:0])
check(f'write-protected: abnormal end, ST1 NW {[hex(x) for x in r]}', r[0] & 0xc0 == 0x40 and r[1] == 0x02)
p.kill(); p.wait()
check('write-protected image untouched', open(IMG, 'rb').read() == bytes([0xaa]) * SIZE)
os.remove(IMG)
print('ALL PASS' if not fails else f'{fails} FAIL')
sys.exit(1 if fails else 0)
