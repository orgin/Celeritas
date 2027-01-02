# Celeritas

*Celeritas* (Latin for "speed") is a build of [QEMU](https://www.qemu.org/)
made for running AmigaOS 4. It contains only the parts of QEMU that
`qemu-system-ppc` needs for the AmigaOS 4 machines, and it is the base for
changes that make the emulated AmigaOS 4 machine faster.

Celeritas is based on QEMU but is not part of the QEMU project and is not
endorsed by it. QEMU is a trademark of Fabrice Bellard.

## Documentation

- **[Quick start](docs/quickstart.md): start here.** What Celeritas, Vividus and
  Vividus-Mesa are, and which ones you need. Then the guide for your computer:
  [Linux on a PC](docs/quickstart-linux-x86-64.md),
  [Linux on arm64](docs/quickstart-linux-arm64.md),
  [Windows](docs/quickstart-windows.md),
  [Mac with Apple silicon](docs/quickstart-macos-arm64.md) and
  [Intel Mac](docs/quickstart-macos-x86-64.md).
- [docs/setup.md](docs/setup.md): setting up an AmigaOS 4.1 system on
  Celeritas, step by step (build, Kickstart, the AmigaOS parts, the command
  line, checking it).
- [docs/reference.md](docs/reference.md): every device, option, speed-up and
  environment switch.
- [docs/development.md](docs/development.md): the tree, building, tests,
  profiling and the rules the code follows.
- [amigaos/README.md](amigaos/README.md): the AmigaOS programs and libraries.

Every Celeritas part is optional: without a device or AmigaOS part, AmigaOS
does that work itself, and the same disk boots on standard QEMU and on real
hardware.

## Status

The tree is QEMU 11.2.0 with everything removed that the AmigaOS 4 build does
not use, plus speed changes for AmigaOS 4: faster PowerPC emulation (TLB
congruence-class flushes, fast system calls, the kernel's MSR helper without
the `sc` round trip, idle-loop halting, jump caches for indirect jumps and
cross-page branches with a shared table, compare and branch done as one,
direct access to guest memory on Linux and Windows x86-64 hosts, recognised
AmiSSL routines done by the host, AltiVec, floating point on the host FPU when
it is exact, MMIO without the global lock for regions marked lockless), fixes
that make floppy disks work with AmigaOS 4's `a1floppy.device`, and three
devices that hand work to the host, with their AmigaOS 4 side in `amigaos/`
(see `amigaos/README.md`). All speed-ups are listed in
[docs/reference.md](docs/reference.md#cpu-emulation).

## What is included

Machines:

- `amigaone` (Eyetech AmigaOne / Mai Logic Teron)
- `pegasos1`, `pegasos2` (Genesi/bPlan Pegasos I and II)
- `sam460ex` (aCube Sam460ex; `bamboo` comes along with its PowerPC 440 code)

Devices (the VIA IDE controller, OHCI and EHCI are part of a machine and cannot
be added with `-device`):

| Kind | Devices |
| --- | --- |
| Graphics | `sm501`, `ati-vga`, `virtio-gpu-pci`, `virtio-gpu-gl-pci` |
| Network | `e1000e`, `e1000`, `rtl8139` |
| Sound | `es1370` |
| Storage | IDE (VIA, `sii3112`), `ide-cd`, `ide-hd`, `usb-storage`, floppy |
| USB | OHCI, EHCI, UHCI, keyboard, mouse, tablet, hub |
| Celeritas | `celeritas-fs`, `celeritas-net`, `celeritas-accel` (below) |

The Celeritas devices:

- `celeritas-fs,drive=ID[,unit=N,devname=NAME,cache-mb=64,meta-mb=64]`:
  AmigaDOS file systems (OFS/FFS, DOS\0 to DOS\7) of a drive's partitions
  done by the host; one device per drive, any number of drives. The AmigaOS
  side is `celfs.kmod` in the Kickstart (`tools/mkkick.py`). Writes are queued and committed asynchronously; the
  root's "bitmap valid" flag is cleared while a volume has unwritten
  changes, and a volume found invalid at mount is validated (its bitmap
  rebuilt from the directory tree), as FFS does.
- `celeritas-net[,host-loopback=on|off][,hostname=NAME]`: the guest's sockets are host
  sockets (IPv4 TCP and UDP). Raw sockets are refused, so programs that need
  them, such as AmigaOS's `ping`, do not work on any host
  ([details](docs/reference.md#celeritas-net-pci-1b3600ce)). `host-loopback=off` keeps
  guest programs away from services on the host itself (127.0.0.0/8,
  0.0.0.0/8, the host's own addresses and broadcasts). `hostname=` sets the
  guest's host name (default: the host's, up to its first dot).
- `celeritas-accel`: work the guest hands to the host, by version: memory
  copies (1), 2D drawing for a display driver (2), AES-CTR/GCM with the
  host's libcrypto (3), memory fills (4), host-side status for
  celeritasprobe (5), JPEG/PNG decoding exactly as AmigaOS 4's datatypes do
  (6), zlib decompression for z.library (7), archive unpacking for
  xadmaster.library (8), a clipboard shared with the host (9: text both
  ways through the SDL window's desktop on Linux, Windows and macOS, or a
  VNC viewer; guest program celclip). Its registers are served without
  QEMU's global lock (the clipboard's under it). Details and exactness rules:
  [docs/reference.md](docs/reference.md#celeritas-accel-pci-1b3600cf).

Display refresh to the guest: the SDL display passes the refresh rate of the
monitor its window is on (updated when the window moves to another display),
like the GTK display; virtio-gpu puts it in the EDID's preferred timing.
`-device virtio-gpu...,refresh_rate=<mHz>` sets the rate when the display
passes none (egl-headless, VNC; otherwise QEMU's default 75 Hz).

egl-headless (`ui/egl-headless.c`): after a GL flush only the flushed
rectangle is read back from the GPU, and nothing while no VNC client is
connected (the screen is read back in full when one connects). Upstream
read the whole screen after every flush (~3 ms at 1920x1080, on the main
thread that also runs virgl). `CELERITAS_EGL_FULL_READBACK=1` gives
upstream's behaviour; `CELERITAS_EGL_VERIFY=1` checks the kept surface
against full readbacks.

virtio queue notifies under TCG (`hw/virtio/virtio-pci.c`): the notify
register is served without the BQL; a queue with ioeventfd started is
notified by setting its event notifier, so the vCPU does not wait while the
main thread renders (virgl). virtio-gpu keeps upstream's ioeventfd=off by
default: with it on, the Vividus 2D/GL present path lost ~20% (Deuteros 2D
screens 28-29 pictures/s against stock's 35-39; with it off 39-40, measured
12-21); `ioeventfd=on` on the device turns it on.
`CELERITAS_VIRTIO_FASTNOTIFY=0` turns the lockless notify off.

Guest routines done by the host (`target/ppc/celeritas_funcs.c`): when a
translation block starts at OpenSSL's PowerPC `AES_encrypt`, its 4-bit GHASH
functions or `CRYPTO_gcm128_encrypt`/`decrypt`, recognised by their machine
code (the same in AmiSSL 5 and 6), the host does that call's work with the
same code as the device (`hw/misc/celeritas_crypto.c`). The official AmiSSL
releases need no change: wget HTTPS 32 MB 2.55 -> 0.56 s on a G3 guest.
Anything unusual (memory that is not plain RAM, another block function,
pending AAD with no data) runs the guest's own code. `CELERITAS_FUNCS=0`
turns it off. Needs libcrypto on the host like the device's crypto.

`celeritas-fs` and `celeritas-net` keep host state (caches, the allocation
bitmap, queued writes; open sockets) that cannot be saved: with either
device, savevm and migration are refused.

Host side: TCG, OpenGL with virglrenderer, SDL, GTK, VNC, egl-headless,
user-mode networking (slirp), on Linux hosts (macOS: see below, OpenGL
through the SDL window only); Windows hosts build with
MSYS2 UCRT64 (celeritas-net uses Winsock there; one known limit: two
guest contexts cannot both wait on duplicates of one socket).

Graphics: the graphics cards in the table above work as on standard QEMU; its
other cards (`VGA`, `cirrus-vga`, `bochs-display`) are not included. Host
2D, the monitor refresh rate in the EDID and the faster virtio paths are used by [Vividus](https://github.com/orgin/vividus-virtualis), a separate AmigaOS 4 driver for
virtio-gpu (not part of Celeritas; OpenGL comes with
[Vividus-Mesa](https://github.com/orgin/vividus-mesa)); without it they simply go unused. See
[Vividus on Celeritas](https://github.com/orgin/vividus-virtualis#on-celeritas).

Firmware files in `pc-bios/`: the option ROMs that `e1000e`, `e1000`,
`rtl8139` and `ati-vga` load (`efi-*.rom`, `vgabios-ati.bin`), the Sam460ex
U-Boot (`u-boot-sam460.bin`), the Pegasos II firmware (`vof.bin`) and the
device trees in `pc-bios/dtb/`.

## Building

Needs the usual QEMU build dependencies: a C compiler, Python 3, Meson and
Ninja (Meson comes with the tree), GLib, pixman, zlib, libslirp, libfdt, and
for the displays SDL2, GTK 3, libepoxy, libgbm and virglrenderer. Optional:
libcrypto (host crypto, AmiSSL routines), libjpeg and libpng (host picture
decoding); without them those features are simply absent. Package names:
[docs/setup.md](docs/setup.md#2-build-celeritas).

```
./configure --target-list=ppc-softmmu --enable-opengl --enable-virglrenderer \
    --enable-slirp --enable-sdl --enable-gtk --enable-vnc \
    --disable-docs --disable-rust --disable-tools --disable-guest-agent
make -j$(nproc)
```

The result is `build/qemu-system-ppc`. `make install` installs it with its
firmware files. For `virtio-gpu-gl`, build virglrenderer with its security fix
first and configure against it (`tools/virglrenderer/build.sh`;
docs/setup.md section 2): released virglrenderer up to 1.3.0 lets a guest
program reach memory past its buffers.

### Windows (MSYS2 UCRT64)

In an MSYS2 UCRT64 shell (MSYS2 no longer builds libslirp or virglrenderer
for MINGW64; an older MINGW64 install that still has them builds as well):

```
pacman -S --needed git base-devel mingw-w64-ucrt-x86_64-toolchain mingw-w64-ucrt-x86_64-ninja \
    mingw-w64-ucrt-x86_64-python mingw-w64-ucrt-x86_64-glib2 mingw-w64-ucrt-x86_64-pixman \
    mingw-w64-ucrt-x86_64-libslirp mingw-w64-ucrt-x86_64-SDL2 \
    mingw-w64-ucrt-x86_64-gtk3 mingw-w64-ucrt-x86_64-libepoxy \
    mingw-w64-ucrt-x86_64-openssl mingw-w64-ucrt-x86_64-libjpeg-turbo mingw-w64-ucrt-x86_64-libpng \
    mingw-w64-ucrt-x86_64-meson mingw-w64-ucrt-x86_64-python-yaml
```

Then build virglrenderer with its security fix (`tools/virglrenderer/build.sh`,
docs/setup.md section 2) and run the same `./configure` and `make` as above,
with `PKG_CONFIG_PATH=$HOME/.local/celeritas-virgl/lib/pkgconfig`. Copy
`~/.local/celeritas-virgl/bin/libvirglrenderer-1.dll` next to
`build/qemu-system-ppc.exe`, which needs it to start. `make installer`
(with `makensis` from `mingw-w64-ucrt-x86_64-nsis`) builds
`celeritas-setup-VERSION.exe`.

### macOS (Apple Silicon)

Builds on macOS arm64 with Homebrew (tested on an Apple M1 Pro, macOS 26.5):
AmigaOS 4.1 boots on `pegasos2`, and Mesa GL programs run through
`virtio-gpu-gl-pci` (Chaos Theory renders correctly). The steps below are
the short version; [docs/setup.md](docs/setup.md#macos-apple-silicon) has
the details.

Install the build tools and libraries:

```
brew install pkg-config ninja sdl2 dtc glib pixman libslirp openssl@3 jpeg-turbo libpng
brew install mesa
```

OpenGL needs two upstream libraries built with small macOS patches
(`tools/macos/patches`): libepoxy (EGL on Apple) and virglrenderer (shaders,
multisample, blits and GL context handling for Apple's OpenGL, listed in
docs/setup.md). The patches are written for macOS only. The
script downloads the pinned upstream releases, checks their SHA-256, applies
the patches and installs them to `~/.local/celeritas-deps`:

```
brew install meson
python3 -m pip install --user --break-system-packages pyyaml
tools/macos/build-deps.sh
```

Skip the OpenGL parts (`--disable-opengl --disable-virglrenderer`) if you
only need the 2D displays. Then the script above is not needed.

Configure with OpenGL (set `PKG_CONFIG_PATH` so the patched libepoxy is found
first, and Homebrew's keg-only OpenSSL at all; the libjpeg-turbo part matters
only where Homebrew keeps that one keg-only too. configure's "Celeritas"
summary shows whether host crypto and image decoding were found):

```
export PKG_CONFIG_PATH=$HOME/.local/celeritas-deps/lib/pkgconfig:$(brew --prefix openssl@3)/lib/pkgconfig:$(brew --prefix jpeg-turbo)/lib/pkgconfig
./configure --target-list=ppc-softmmu --enable-sdl --enable-slirp --enable-vnc \
    --disable-vnc-sasl --disable-vmnet --enable-opengl --enable-virglrenderer \
    --disable-gtk --disable-docs --disable-rust --disable-tools --disable-guest-agent
make -C build -j$(sysctl -n hw.ncpu) qemu-system-ppc
```

Without OpenGL, drop `--enable-opengl --enable-virglrenderer` and the
`celeritas-deps` part of `PKG_CONFIG_PATH`. `make -C build` then builds without the patched
libepoxy.

`make -C build qemu-system-ppc` makes the signed `build/qemu-system-ppc`.
`make -C build` alone makes `build/qemu-system-ppc-unsigned`.

Install (root, into `/usr/local`):

```
sudo make -C build install
```

Or into your home directory: reconfigure with `--prefix=$HOME/celeritas`,
rebuild, and run `make -C build install`. The binary then finds its firmware
in `$HOME/celeritas/share/qemu`. Without an install, pass the firmware
directory with `-L <source>/pc-bios`.

Displays on macOS:

- `-display cocoa`: native window, no OpenGL (upstream has no GL support in
  this display).
- `-display sdl,gl=off`: 2D only, works with `virtio-gpu-pci`.
- `-display sdl,gl=on`: the SDL window uses a macOS OpenGL 4.1 core context
  (CGL). Use it with `-device virtio-gpu-gl-pci,addr=0x0F`. Do not add
  `blob=true,hostmem=...`: blob resources need GL buffer storage, which CGL
  does not provide, and virglrenderer rejects them.

Known limits on macOS:

- OpenGL runs through CGL 4.1 core, not Mesa. The blit shaders are rewritten
  to desktop GLSL 1.50 at compile time (`ui/shader.c`).
- Blob resources (`blob=true`, `hostmem`) are not supported.
- Programs that ask for an OpenGL ES 3.1 context cannot run: Apple's OpenGL
  4.1 has no compute shaders, and ANGLE on Metal gives ES 3.0 only (tested
  with three builds). ES 2.0, ES 3.0 and desktop GL up to 4.1 are not affected.
- `-display egl-headless` (EGL without a window) does not work on macOS:
  EGL display setup is only done for Windows and GBM hosts.

## How the tree was made

`tools/trim.py` makes this tree from the upstream release, using the list of
files in `tools/keep.txt`:

1. The first import (QEMU 11.0.1) was made from the upstream tarball
   `qemu-11.0.1.tar.xz` (SHA-256
   `0d235f5820278d914a3155ec27af8e4258d697ea892895570807d69c0cb8cd64`,
   signature checked against the QEMU release key
   `CEAC C9E1 5534 EBAB B82D 3FA0 3353 C9CE F108 B584`). The update to
   11.2.0 was made from the `v11.2.0` tag of the QEMU git repository
   (commit `88504569ca0b866453260fbc01f7990bbbf40b47`); the submodules this tree keeps
   (keycodemapdb, ipxe, seabios, u-boot-sam460ex) are the same as in 11.0.1.
   Celeritas was then merged onto it, so `git log` shows both imports.
2. `tools/keep.txt` is the list of files that configuring and building
   `qemu-system-ppc` with the options above reads, plus the license files,
   the host CPU support directories and the firmware with its sources.
3. `tools/trim.py` copied those files and removed the references to the
   files that were left out from the `meson.build`, `Kconfig` and `Makefile`
   files. Every edit is listed in `TRIM.log`, and each edited file says so at
   its top. Kconfig symbols of removed files are declared in
   `Kconfig.trimmed`.
4. Files found to be needed later (`disas/capstone.c` for builds with
   capstone installed, the Windows and macOS host files, and for 11.2 the
   new headers and stubs the kept files use) are in `tools/keep.txt`, so
   `tools/trim.py` copies them like the rest.

The device list itself is in `configs/devices/ppc-softmmu/default.mak`.

## License

Celeritas is distributed under the same terms as QEMU. As a whole it is
licensed under the GNU General Public License, version 2 (see `COPYING`).
Individual files carry their own license notices, which are kept unchanged;
some are under the GNU LGPL 2.1 (`COPYING.LIB`), BSD, MIT or other
GPL-compatible licenses. `LICENSE` and `docs/about/license.rst` are QEMU's own
license explanations. Files under `linux-headers/` come from Linux and carry
the Linux syscall note (`linux-headers/COPYING`, `linux-headers/LICENSES/`).

Celeritas' own changes are under the GNU GPL, version 2 or (at your option)
any later version, unless a file says otherwise.

Firmware: the binary files in `pc-bios/` come unchanged from the QEMU
release. Their source code is in this repository:

| File | Source | License |
| --- | --- | --- |
| `efi-e1000.rom`, `efi-e1000e.rom`, `efi-rtl8139.rom` | `roms/ipxe` (iPXE) | GPL 2 or later (some files UBDL) |
| `vgabios-ati.bin` | `roms/seabios` (SeaBIOS VGA BIOS, `roms/config.vga-ati`) | LGPL 3 |
| `u-boot-sam460.bin` | `roms/u-boot-sam460ex` (U-Boot) | GPL 2 or later |
| `vof.bin` | `pc-bios/vof` | GPL 2 or later |
| `dtb/*.dtb` | `dtb/*.dts` next to them | as stated in each `.dts` file |

`roms/Makefile` and `pc-bios/README` describe how QEMU builds these files.

## Upstream

QEMU: <https://www.qemu.org/>, source <https://gitlab.com/qemu-project/qemu>.
Problems with Celeritas should be reported here, not to the QEMU project.
