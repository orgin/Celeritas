# Celeritas reference

Everything Celeritas adds to QEMU 11.2.0, with its options and switches.
For setting a system up see [setup.md](setup.md); for working on Celeritas
see [development.md](development.md).

Principles that hold for every part:

- **Same results.** Whatever the host does for the guest gives exactly the
  result the guest's own code would: the same bytes, pixels, attributes and
  return codes. Anything the host cannot do exactly that way is handed back,
  and the guest's own code does it.
- **Always a fallback.** Every device and AmigaOS part is optional. Without
  it, AmigaOS does the work itself; the same disk boots on standard QEMU and
  on real hardware.
- **Programs run unmodified.** Nothing needs changes in AmigaOS programs.

## Devices

### celeritas-accel (PCI 1b36:00cf)

`-device celeritas-accel` (no options). One 4 KB register window; requests
are guest addresses of small structures, done before the register write
returns, with status done or refused (refused: the guest does it itself).
The register layout is in `include/hw/misc/celeritas_accel.h`.

| Version | Adds | Used by |
| --- | --- | --- |
| 1 | memory copies (`CA_REG_COPY`) | celaccel.library: CopyMem, CopyMemQuick, memcpy/memmove/bcopy of newlib and clib4 |
| 2 | 2D drawing in registered board memory (`CA_REG_REGION`, `CA_REG_BLIT`): fills, copies with minterms, templates, patterns, lines, alpha composites | a display driver (Vividus's vividus.chip) |
| 3 | AES-CTR and AES-GCM (`CA_REG_CRYPTO`), with the host's libcrypto | an AmiSSL built with `amigaos/amissl/0001-celeritas-host-crypto.patch` (the official AmiSSL is handled by routine recognition instead, below) |
| 4 | memory fills (`CA_REG_FILL`) | celaccel.library: memset/bzero, clearing allocations |
| 5 | host-side status (`CA_REG_INFO`): which speed-ups are on, routines recognised, request counts, the build | celeritasprobe |
| 6 | JPEG and PNG decoding (`CA_REG_IMAGE`), with libjpeg and libpng | celdt.library (jpeg.datatype, png.datatype) |
| 7 | zlib decompression (`CA_REG_ZLIB`) | celdt.library (z.library's Uncompress/Uncompress2) |
| 8 | archive decoding (`CA_REG_XAD`): LhA lh4-lh7, LZX, deflate (Zip, gzip), with zlib | celxad.library (xadmaster.library's LhA, LZX, Zip and GZip clients) |
| 9 | shared clipboard (`CA_REG_CLIP`, `CA_REG_CLIPSEQ`): UTF-8 text both ways, at most 1 MB in each direction (a larger text is not passed and the other side keeps its old text; the euro sign passes only when the guest's charset is ISO-8859-15, else it becomes `EUR`), as a peer of QEMU's clipboard (the SDL window's desktop, VNC viewers with the extended clipboard) | celclip |

Capabilities depend on the build: crypto needs libcrypto, pictures need
libjpeg and libpng. The device reports what it has (`CA_REG_CAPS`), and the
guest only uses what is reported. JPEG is decoded on the host only with
libjpeg-turbo (any version): IJG libjpeg 7-9 upsamples and smooths otherwise
than the datatype's libjpeg 6b, so with it every JPEG goes to the datatype.

Exactness of the picture decoding: JPEG is decoded as AmigaOS 4's
jpeg.datatype 53.7 does (libjpeg's exact integer IDCT, no fancy upsampling,
Adobe CMYK converted as R = C·K/255), PNG as png.datatype 53.10 does
(16-bit samples keep their high byte, no gamma, the datatype's palette depth
and transparency rules). Arithmetic-coded, 12-bit and lossless JPEG, CMYK
without an Adobe marker, unusual PNG transparency and any damaged data are
refused and decoded by the guest's datatype.

### celeritas-net (PCI 1b36:00ce)

`-nic none -device celeritas-net[,host-loopback=on|off][,hostname=NAME]`

Sockets belong to the library base an AmigaOS program opened, as under
Roadshow: another task that calls through that base (a thread, or a file
system such as smb2-handler, whose functions DOS runs in the calling
Shell's or Workbench's task) uses the opener's sockets and errno
(bsdsocket.library 4.906 with this QEMU; older versions kept sockets per
task, and such file systems failed with EBADF).

The guest's sockets are host sockets (IPv4 TCP and UDP). **AmigaOS's `ping`
does not work on any host:** it needs a raw socket, and raw sockets are
refused ("Socket type not supported") so that guest programs cannot send
packets of their own making on the host's network.

A program written for it can send an ICMP echo through a datagram ICMP
socket (`SOCK_DGRAM` with `IPPROTO_ICMP`) where the host has them: Linux
allows them to the groups in `net.ipv4.ping_group_range`, macOS hands back
the reply with its IP header in front, and Windows has none (the socket
call fails).

The AmigaOS side is the Celeritas `bsdsocket.library` (same interface as
Roadshow's). No NAT: guest servers listen on the host, and `127.0.0.1` in
the guest is the host. `host-loopback=off` (default `on`) keeps guest
programs away from the host's own services: connections and datagrams to
`127.0.0.0/8`, `0.0.0.0/8`, the host's own interface addresses and
broadcast addresses (`255.255.255.255` and each interface's) are refused;
multicast is sent without looping back to the host (on Windows, where the
sender cannot ask for that, multicast is refused). Name lookups run on a host
thread while the calling task waits. `gethostname()` gives the guest
`hostname=NAME`, or without it the host's name up to its first dot (a long
fully qualified name broke programs with short name fields, such as
smbfs's 15-character NetBIOS name); a lookup of that name finds the host. `ObtainDomainNameServerList()` returns
the host's DNS servers (Linux and macOS: `/etc/resolv.conf`, Windows: the
adapters' servers; with `host-loopback=off` none of the host's own addresses), so clib4 programs resolve names without an entry in
`DEVS:Internet/name_resolution`.

### celeritas-fs (PCI 1b36:00d0)

`-device celeritas-fs,drive=ID[,unit=N,devname=NAME,cache-mb=64,meta-mb=64]`

AmigaDOS file systems (OFS/FFS, DOS\0 to DOS\7) of a drive's partitions
done by the host. One device per drive, any number of drives.

| Option | Default | Meaning |
| --- | --- | --- |
| `drive` | (required) | the `-drive id=` of the disk |
| `unit` | 0 | the AmigaOS unit of that disk (first IDE drive 0, second 1) |
| `devname` | `a1ide.device` | the AmigaOS device the partitions are mounted from |
| `cache-mb` | 64 | host cache for file data, per volume (MB) |
| `meta-mb` | 64 | host cache for directory and allocation blocks, per volume (MB) |

The AmigaOS side is `celfs.kmod` in the Kickstart (see setup.md). It takes
over the DOS\7 file system entry; partitions on a drive with a
`celeritas-fs` device are done by the host, all others go to
FastFileSystem. Writes are queued and committed in the background; while a
volume has unwritten changes its root block's "bitmap valid" flag is
cleared, so a volume found invalid at mount (after a crash) is validated
like FFS does. That validation runs in the host during the mount, with
the VM stopped meanwhile: a few seconds for a large volume with very many
files (FFS validates in the background instead); a validation that cannot
read the whole tree leaves the volume read-only. A write error is handled
as the drive's `werror` says (QEMU's default, `enospc`, stops the VM
when the host disk is full and reports other errors): after a stop the
failed blocks are written again when the VM goes on, and the guest hears
nothing of it; otherwise the next change gets the error. Failed blocks
stay queued and are tried again, less often while they keep failing
(changes are refused while more than 64 MB is queued then); the volume
is not marked valid until they are written. Directory listings come in FFS's own order (ascending header
block), so programs that act in listing order behave as with FFS.

### Limits

With `celeritas-fs` or `celeritas-net`, `savevm` and migration are refused:
they hold host state (queued writes, caches, open sockets).

## CPU emulation

These work with the Celeritas binary alone, no device or AmigaOS part
needed. Each has a switch (below) to turn it off for comparisons.

| Speed-up | What it does |
| --- | --- |
| TLB congruence-class flushes | `tlbie` of the 32-bit hash MMU flushes only its congruence class (one CPU) instead of the whole TLB; the soft TLB keeps a minimum and maximum size while class flushes are used |
| Fast system calls | `sc` on 7xx/74xx CPUs is delivered from translated code without taking QEMU's global lock |
| Fast Disable/Enable | the AmigaOS 4 kernel's MSR helper (behind Disable, Enable, Supervisor) is done directly instead of through a system call |
| Idle detection | the kernel's idle loop (`b .`) sleeps until an interrupt is pending instead of spinning |
| Jump site caches | every indirect jump (`blr`, `bctr`) and every direct branch to another page remembers its last two targets and jumps straight there while they are valid; when both miss, a table shared by all jumps is checked in generated code before the full lookup |
| Routine recognition | when code starts at a known routine (OpenSSL's AES and GCM functions as in AmiSSL 5 and 6), recognised by its machine code, the host does that call's work |
| Lockless MMIO | device registers marked lockless (the Celeritas devices, virtio notifications) are served without QEMU's global lock |
| AltiVec | faster `vperm`, `stvebx` and uniform `vsrb` (G4 CPUs) |
| AltiVec float on the host FPU | `vaddfp`, `vsubfp`, `vmaddfp`, `vnmsubfp`, `vminfp`, `vmaxfp`, `vrefp`, `vrsqrtefp`, the float compares (also record forms), `vctsxs`, `vctuxs`, `vcfsx`, `vcfux` and `vrfin`/`vrfiz`/`vrfip`/`vrfim` use host float arithmetic when the result is exactly what standard QEMU's softfloat gives (`vrefp`/`vrsqrtefp` are exact divisions there, not estimates): NaN operands and results, and with VSCR[NJ] set denormal results and results in the lowest normal binade, go to softfloat; denormal inputs are flushed as softfloat does. `vmaddfp`/`vnmsubfp` need a host FMA instruction (x86 FMA, AArch64). `vexptefp`/`vlogefp` stay softfloat |
| AltiVec integer helpers | `vmhaddshs`, `vmhraddshs`, `vmladduhm`, `vmsumshm`, `vmule*`/`vmulo*` (byte and halfword), the merges, the packs, `vpkpx` and `vavg*` (byte and halfword) with host vector code (SSE2 on x86-64, NEON on AArch64); `vsldoi` is generated code instead of a helper call |
| MSR[VR] out of the TB flags (opt-in) | with `CELERITAS_VR_RUNTIME=1`, on AltiVec CPUs without VSX (the G4s), the vector-unit enable bit is checked once per translated block at run time instead of being part of every block's flags; AmigaOS switches it per task, so standard QEMU may translate shared code once per value. Off by default: measured, the double translations cost nothing on everyday programs, while the check slows tight vector loops (copies) by up to 20% |
| Host FPU floating point | `fadd`, `fsub`, `fmul`, `fdiv`, the fused multiply-adds (each also single precision), `frsp`, `fctiw`, `fctiwz` and `fcmpu` run on the host FPU, each as one helper call instead of four, when the result is exactly softfloat's: no FP exception enabled, round to nearest, operands zero or normal (exponent within ±480), results not infinite or near the denormal range. Inexact (FPSCR FI, XX) is found exactly with error-free transformations, so FPRF, FI, FX and XX are as standard QEMU sets them. Everything else (NaNs, infinities, denormals, enabled exceptions, other rounding modes) is done by softfloat as before |
| Compare and branch fused | a compare (`cmpw`, `cmplw`, their immediate forms) or a record form (Rc=1, CR0) directly followed by a conditional branch on a bit of the same CR field (`bc`, `bclr`, `bcctr` without CTR decrement, not the SO bit) is translated as one comparison and branch on the operands; the branch writes the CR field on each of its paths from what the outcome already says (one more comparison on one path), so the field is exactly what the compare writes. A compare whose branch ends up in another block is computed as before |
| XER[SO] known per block | XER[SO] is part of the translation block's key, so compares and record forms put the SO bit into the CR field as a constant instead of reading XER; instructions that can change SO (the OE=1 forms, `mtxer`, `mcrxr`) end their block |
| Direct memory access (fastmem, on by default) | on Linux and Windows x86-64 hosts (32-bit guests; `CELERITAS_FASTMEM=0` turns it off): guest loads and stores of 1-8 bytes without an alignment requirement go straight to a 4 GB host arena per MMU index, where guest RAM pages are mapped at their guest virtual addresses with the rights the soft TLB gives them (written pages with translated code only readable); no TLB check in the generated code. Anything else faults: the handler maps the page when its TLB entry allows the access, or continues at the access's normal slow path (TLB fill, device registers, guest exceptions); an access that keeps taking the slow path (device registers, RAM the arena cannot map such as a GPU's host memory window) goes back to an inline soft-TLB check. Mappings stay until a TLB flush of the index, page or range, a guest `tlbie` of the page, or translated code in the page. A `tlbie` also drops its whole congruence class, as on the 750/74xx (64 sets, the low 6 bits of the page number): the class's other pages are checked against the guest page tables (one compare when their page table entry is as before) and kept, made read-only or unmapped. A host refusal to unmap or protect a page empties that arena instead (on Linux one call that cannot fail for want of mappings; on Windows, where that is a page at a time too, QEMU stops with an error if it fails again). Guest RAM and the other RAM blocks are then memfd-backed (Linux) or pagefile sections (Windows, where the arena is a placeholder reservation and the handler a vectored exception handler). `CELERITAS_FASTMEM_STATS=1` prints counts at exit. By default it stays off when guest RAM comes from `-mem-path` or a memory backend of your own (the arena maps RAM a second time, which needs the memfd backend on Linux and the default RAM backend on Windows). Not on macOS yet (the soft TLB is used there). Debugging QEMU with gdb: the arena's page faults are normal, so use `handle SIGSEGV nostop noprint` in gdb (or `CELERITAS_FASTMEM=0`) |
| Inline single-precision loads and stores | the single/double conversion of `lfs`, `lfsx`, `lfsu`, `stfs` and their forms is generated code instead of a helper call; denormals (and stores of doubles below the single normal range) still use the helper |

### Floppy controller (isa-fdc)

When the floppy controller raises an interrupt while an earlier one is still pending, Celeritas lowers and raises the line again, so the edge-triggered 8259 sees it. AmigaOS's a1floppy.device resets the controller without sending SENSE INTERRUPT STATUS for the reset interrupt; with standard QEMU the line then stays high, the interrupt of the following RECALIBRATE is lost, and the driver waits for its timeout, about 5 s per drive at every boot. Drivers that sense every interrupt see no difference. `CELERITAS_FDC_EDGE=0` turns it off.

Further differences from what a1floppy.device expects kept floppy disks from working, or from being formatted, with standard QEMU:

- **ST0 after a seek or recalibrate.** Standard QEMU ORs the seek-end bit onto the previous ST0, which holds 0xc0 ("ready changed") after a reset or after any SENSE INTERRUPT STATUS, so a recalibrate reads back as 0xe0. a1floppy.device takes that as a failed recalibrate and marks the drive as absent; `Mount` then fails with "Error -1". Celeritas reports a normal seek end (0x20). `CELERITAS_FDC_ST0=0` turns it off.
- **The end of a non-DMA transfer.** a1floppy.device reads and writes in PIO (non-DMA) mode. Without DMA there is no terminal count, so the controller stops at the end of the track and, on real hardware, reports abnormal termination with End of Cylinder and the sector after the last one. Standard QEMU reported a normal end, and a1floppy.device judged every read failed ("read error on disk block 0"); a PIO write that ended at the end of a track never finished at all. `CELERITAS_FDC_PIO=0` turns it off.

- **Seeks after a change of disk density.** A seek only steps the head, but QEMU carried the drive's current sector along and refused a sector beyond the medium. After a 1.44 MB disk (sector 18) was swapped for a 720 KB one (9 sectors), the head never stepped, the disk-changed bit was never cleared, and the drive reported "No disk present". `CELERITAS_FDC_SEEK=0` turns it off.
- **FORMAT TRACK.** Standard QEMU ends FORMAT TRACK at once, before the sector IDs are sent, so a full (low-level) format failed with "Format Failure: Couldn't format cylinder 0"; only a quick format worked. In non-DMA mode, as a1floppy.device uses it, Celeritas now takes the four ID bytes (C, H, R, N) of each sector and fills that sector of the track under the head with the filler byte, as a real controller does, then reports a normal end. IDs a raw image cannot hold (a sector number outside the disk's range, or a size other than 512 bytes) are accepted but not written. A write-protected image gives "not writable". The image's geometry never changes. DMA-mode formats, which AmigaOS does not use, behave as before. `tools/fdc/fdcfmt_qtest.py` checks the written bytes without a guest. `CELERITAS_FDC_FORMAT=0` turns it off.

Using floppy images: attach one with `-drive if=floppy,format=raw,file=disk.img,index=0,id=fd0` (1.44 MB HD or 720 KB DD, PC format). FD0: (and FD1:) are mounted at boot when the drives are found; the standard FD0 entry handles both densities. To swap disks, eject in the monitor (`eject -f fd0`), run `DiskChange FD0:` so AmigaOS sees the empty drive, insert the next one (`change fd0 other.img raw`) and run `DiskChange FD0:` again. a1floppy.device does not watch for disk changes by itself (a PC floppy controller has no disk-change interrupt), and it steps the head before it reads the disk-changed bit, which a step with a disk inserted clears: a disk swapped without AmigaOS seeing the empty drive is taken for the old one, and a different density then gives read errors. Wait a few seconds after writing before ejecting, so the filesystem has written its buffers. Full and quick formats both work, from the Shell (`Format DRIVE FD0: NAME Empty`, add `QUICK` for a quick one) and from Workbench's Format Disk, for both densities with the standard FD0 entry (a1floppy.device sizes a 720 KB disk by itself). Amiga-format disks (ADF contents, 11 sectors per track) cannot be read: the AmigaOne's PC-style controller and a1floppy.device use PC formats.

## Display

- **Refresh rate (SDL):** `-display sdl` passes the refresh rate of the
  monitor its window is on (updated when the window moves to another
  monitor), from the moment QEMU starts. virtio-gpu puts it in the EDID's
  preferred timing; Vividus sets its screen update rate from it.
- **`refresh_rate=<mHz>`** on `virtio-gpu-pci`/`virtio-gpu-gl-pci`: the rate
  when the display passes none (egl-headless, VNC; otherwise QEMU's default
  75 Hz).
- **egl-headless:** after a GL flush only the flushed rectangle is read back,
  and nothing while no VNC client is connected.
- **virtio notifications under TCG:** served without the global lock. A
  queue with ioeventfd is notified through its event notifier. virtio-gpu
  keeps `ioeventfd=off` by default, as standard QEMU: with it on, 2D and GL
  presents were ~20% slower (December 2026); `ioeventfd=on` turns it on.

## Environment switches

Set when starting QEMU, for example `CELERITAS_TB_TABLE=0 qemu-system-ppc ...`.
Defaults are the normal setting; the switches are for comparisons and
diagnosis.

### Speed-ups (on by default; `=0` turns them off)

| Switch | Turns off |
| --- | --- |
| `CELERITAS_TLB_CLASSES=0` | TLB congruence-class flushes (full flushes) |
| `CELERITAS_TLB_MIN_BITS=n` | (not on/off) log2 of the soft TLB's smallest size with class flushes, default 10 |
| `CELERITAS_TLB_MAX_BITS=n` | (not on/off) log2 of its largest size, default 12 |
| `CELERITAS_FAST_SC=0` | fast system calls |
| `CELERITAS_MSRSC=0` | fast Disable/Enable (`=check`: run the kernel's path and compare) |
| `CELERITAS_IDLE=0` | idle detection |
| `CELERITAS_CR_FUSE=0` | compare and branch fused |
| `CELERITAS_SO_FLAG=0` | XER[SO] known per block |
| `CELERITAS_FASTMEM=0` | turns off direct memory access (fastmem; on by default on Linux and Windows x86-64 hosts); `=1` forces it on where the default leaves it off; `=check`: before every direct access compare the arena's page with a fresh walk of the guest page tables, report the first 50 mismatches (guest PC, address, MMU index) and unmap the page; counts at exit |
| `CELERITAS_FASTMEM_CLASSES=0` | a guest `tlbie` drops only the pages it names from the fastmem arena, not the rest of their congruence classes (the behaviour before December 2026; for comparisons) |
| `CELERITAS_FASTMEM_FAILTEST=N` | for tests: every Nth unmap or protect of a fastmem arena page fails, so the fallback (emptying that arena) runs |
| `CELERITAS_FPCONV=0` | inline single-precision load/store conversion (`=check`: run the helper as well and abort on a difference) |
| `CELERITAS_HARDFLOAT=0` | floating point on the host FPU (`=check`: run softfloat as well, abort with the operands on any difference, and print at exit how many operations were done and how many took the fast path); off by itself on x86 hosts without FMA and on hosts other than x86 and AArch64 |
| `CELERITAS_VFLOAT=0` | AltiVec float on the host FPU (`=check`: run softfloat as well, abort with the operands on any difference, print at exit how often the host path was taken) |
| `CELERITAS_VMX_INLINE=0` | AltiVec integer helpers with host vector code and inline `vsldoi` (`=check`: the helpers also run the standard code and abort on a difference) |
| `CELERITAS_VR_RUNTIME=1` | MSR[VR] out of the TB flags, checked at run time once per block (default: in the TB flags, as standard QEMU) |
| `CELERITAS_FDC_EDGE=0` | the floppy controller's fresh interrupt edge (see Devices: floppy controller) |
| `CELERITAS_FDC_ST0=0` | the floppy controller's normal ST0 after seeks |
| `CELERITAS_FDC_PIO=0` | the floppy controller's end-of-track result for non-DMA transfers |
| `CELERITAS_FDC_SEEK=0` | the floppy controller's seeks after a change to a disk with fewer sectors |
| `CELERITAS_FDC_FORMAT=0` | the floppy controller's FORMAT TRACK in non-DMA mode (full format) |
| `CELERITAS_TB_SITES=0` | all jump site caches |
| `CELERITAS_TB_SITES_DIRECT=0` | the caches on direct branches to another page |
| `CELERITAS_TB_TABLE=0` | the shared jump table |
| `CELERITAS_TB_REVALIDATE=0` | reusing a known block after a tlbie of its TLB class without the hash table lookup (`=check`: both, differences counted at exit) |
| `CELERITAS_TB_DATA_PAGES=0` | dropping the translated blocks of a page that is written as data over and over (without it every write to a page that once held code stays slow) |
| `CELERITAS_FUNCS=0` | routine recognition |
| `CELERITAS_VIRTIO_FASTNOTIFY=0` | virtio notifications without the global lock |
| `CELERITAS_IMAGE=0` | picture decoding (`celeritas-accel` reports none) |
| `CELERITAS_XAD=0` | archive decoding (`celeritas-accel` reports none) |
| `CELERITAS_ZLIB=0` | zlib decompression (`celeritas-accel` reports none) |
| `CELERITAS_CLIPBOARD=0` | the shared clipboard: `celeritas-accel` reports none, and the SDL window leaves the desktop's clipboard alone. With the SDL window and `-vnc` together, the desktop's clipboard text also reaches a VNC viewer that supports the clipboard extension (QEMU's clipboard has one owner for all its peers): set this when the viewer is on another machine |
| `CELERITAS_ACCEL_TLB=0` | the fast guest-memory path of `celeritas-accel` |
| `CELERITAS_NET_NODELAY=0` | TCP_NODELAY on `celeritas-net` sockets (on by default; the guest can still change it per socket) |
| `CELERITAS_NET_SPIN_US=n` | (not on/off) how long `celeritas-net` waits for a fast reply before using an interrupt, default 200 µs; 0 never waits |
| `CELERITAS_FS_SYNC=1` | (off by default) commit `celeritas-fs` writes at once instead of in the background |
| `CELERITAS_ECOQOS=1` | (off by default) Windows 11: let Windows move a background QEMU to efficiency cores at low clocks (EcoQoS) |
| `CELERITAS_EGL_FULL_READBACK=1` | (off by default) egl-headless reads the whole screen after every flush, as standard QEMU |

### Statistics and diagnosis (off by default)

| Switch | Prints |
| --- | --- |
| `CELERITAS_TB_STATS=1` | at exit: why jump site caches missed (empty, other target, invalid block, TLB flush) |
| `CELERITAS_TB_STATS_DIR=dir` | with the above: when a file `dir/tbdump.req` exists, the jumps that miss most (guest addresses) are written to `dir/tbdump.txt` |
| `CELERITAS_TB_TRACE_FROM=addr` | with the above: the targets of the jump at guest address `addr` (hex), first 300 misses |
| `CELERITAS_TLB_CLASSES_CHECK=1` | at exit: class flushes skipped because the class was empty, and entries found there all the same (must be 0) |
| `CELERITAS_FUNCS_STATS=1` | at exit: what routine recognition looked at, matched, and its time |
| `CELERITAS_ACCEL_STATS=1` | where the time of host 2D requests goes |
| `CELERITAS_FS_STATS=1` | at exit: `celeritas-fs` calls per operation, disk I/O and guest memory time |
| `CELERITAS_NET_TRACE=file` | every `celeritas-net` call (context, operation, arguments, result, errno) appended to `file` |
| `CELERITAS_EGL_VERIFY=1` | egl-headless checks its kept screen against full readbacks (to stdout) |
| `CELERITAS_XAD_MAXMB=n` | largest unpacked entry the host decodes for celxad (default 1024 MB); larger ones are unpacked by the guest |
| `CELERITAS_XAD_BUDGETMB=n` | host memory of all celxad sessions together (default twice the above plus 256 MB); past it the guest decodes |
| `CELERITAS_FASTMEM_DEBUG=1` | the first 40 fastmem faults on pages the arena does not map, with their cause, to stderr |

Fault injection, for testing guest drivers' error paths (off by default;
read once when the device starts; QEMU prints a warning when one is set):

| Variable | Effect |
|---|---|
| `CELERITAS_2D_REFUSE_EVERY=n` | `celeritas-accel` answers every nth host 2D request (not NOPs) with REFUSED and draws nothing, so the guest's own drawing for that operation runs |
| `CELERITAS_GPU_STALL_MS=n` | `virtio-gpu` stops working through its control queue once, for n ms: the guest's commands wait in the ring, which can fill, as on a host GPU that hangs |
| `CELERITAS_GPU_STALL_AFTER=m` | with the above: the stall starts after the m-th command (default 0: after the first) |

For example, every 7th 2D request refused, and a 5-second GPU stall after 2000
commands (past start-up):

```
CELERITAS_2D_REFUSE_EVERY=7 CELERITAS_GPU_STALL_MS=5000 CELERITAS_GPU_STALL_AFTER=2000 qemu-system-ppc ...
```

With the first, the picture must stay the same: compare a `screendump` with
one taken without the switch. With the second, the guest's driver must wait or time out without
locking up, and carry on after the stall.

Switches that turn one CPU optimisation off, for comparisons and for
finding which one a guest problem comes from (all on by default):

| Variable | Effect |
|---|---|
| `CELERITAS_HF_LAZY=0` | FPSCR's FI and FPRF are computed at once after each FP operation, not when read |
| `CELERITAS_HF_INLINE=0` | the lazy FP path goes through a helper instead of host FP code in the translated block; `=check` compares every inline result with the helper's |
| `CELERITAS_HF_TBCHECK=0` | the inline FP path tests its entry condition per operation instead of once per block |
| `CELERITAS_LFS_CVT=0` | `lfs` converts single to double with TCG integer code instead of the host's conversion |
| `CELERITAS_FPCONV_SHORT=0` | `lfs` uses the full bit formula for every value, without the short path for normal numbers |
| `CELERITAS_FPLS2=0` | `lfs` and `stfs` values are synced to stack slots instead of being kept in host registers within the block |
| `CELERITAS_TCG_LDX=0` | 64-bit loads that feed FP operations go through a general register instead of straight to a vector register |
| `CELERITAS_FPRDW1=1` | on CPUs without VSX, doubleword 1 of the FP registers is written as upstream QEMU does (Celeritas skips it: nothing can read it) |
| `CELERITAS_WIN64_XMM=0` | Windows: generated code does not use XMM6-XMM15, as before December 2026 |
| `CELERITAS_XMM_WIN64=1` | other hosts, for measuring the Windows way: XMM6-XMM15 left unused; `=save` saves them as on Windows (gdb's unwind information for generated code is then wrong: for measuring only) |

## AmigaOS programs

The AmigaOS parts and test programs are listed with their versions in
[amigaos/README.md](../amigaos/README.md). For users:

| Program | Purpose |
| --- | --- |
| `bsdsocket.library` | sockets for `celeritas-net` |
| `celaccel.library` | host copies and fills |
| `celdt.library` | host JPEG/PNG decoding and z.library decompression |
| `celxad.library` | host unpacking of LhA, LZX, Zip and gzip archives for xadmaster.library 13.2 |
| `celfs.kmod` | the file system for `celeritas-fs` (in the Kickstart) |
| `CelProbe` | loads the libraries at boot |
| `celclip [QUIT]` | shares the clipboard (unit 0) with the host; started from S:User-Startup, quits at once without the device |
| `CelInstall` | installs/uninstalls the parts |
| `celeritasprobe [BENCHMARK] [DIR=drawer]` | status and benchmarks |

## Graphics drivers

Celeritas does not need any particular graphics driver: its graphics cards
(`sm501`, `ati-vga`, `virtio-gpu-pci`, `virtio-gpu-gl-pci`) work as on
standard QEMU, whose other cards (`VGA`, `cirrus-vga`, `bochs-display`) are
not included. *Vividus* (a
separate AmigaOS 4 driver for virtio-gpu, not part of Celeritas:
[vividus-virtualis](https://github.com/orgin/vividus-virtualis)) uses Celeritas's host 2D, the refresh rate and the
faster virtio paths when it runs on Celeritas, and works without them on
standard QEMU. Without Vividus those features are simply unused.
