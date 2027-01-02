# Setting up Celeritas

This guide takes you from nothing to an AmigaOS 4.1 system running on
Celeritas with every speed-up active. Every part is optional: each one you
leave out simply means AmigaOS does that work itself, as on any other QEMU.
Nothing here changes how your AmigaOS installation behaves elsewhere: the
same disk still boots on standard QEMU or on real hardware.

Contents:

1. [What you need](#1-what-you-need)
2. [Build Celeritas](#2-build-celeritas)
3. [The parts and what each one gives](#3-the-parts-and-what-each-one-gives)
4. [Kickstart with celfs](#4-kickstart-with-celfs)
5. [The AmigaOS side: Celeritas.lha](#5-the-amigaos-side-celeritaslha)
6. [The QEMU command line](#6-the-qemu-command-line)
7. [Check that it works](#7-check-that-it-works)
8. [Troubleshooting](#8-troubleshooting)

For a short introduction see [quickstart.md](quickstart.md), and for short guides, Vividus and
OpenGL included, the quick starts for
[Linux on a PC](quickstart-linux-x86-64.md), [Linux on arm64](quickstart-linux-arm64.md),
[Windows](quickstart-windows.md), [Macs with Apple silicon](quickstart-macos-arm64.md) and
[Intel Macs](quickstart-macos-x86-64.md). For the details of every device, option and switch see
[reference.md](reference.md); for working on Celeritas itself see
[development.md](development.md).

## 1. What you need

- A PC with Linux (x86-64), where Celeritas is developed and tested. It also
  builds and runs on Windows with MSYS2 UCRT64 (tested on Windows 11 with
  `-display sdl,gl=on`, `celeritas-accel`, `celeritas-net` and
  `celeritas-fs`) and macOS on Apple Silicon (section 2, macOS part); the
  steps below are for Linux; for Windows and macOS follow their quick starts.
- AmigaOS 4.1 Final Edition, with the latest updates from Hyperion installed
  (tested with Update 3), on a disk image
  for QEMU's AmigaOne machine (`-machine amigaone`), and the Kickstart zip
  you boot it with (`-kernel bboot -initrd Kickstart.zip`). If your system
  runs on standard QEMU today, you have both.
- The build dependencies for QEMU (section 2).
- For the AmigaOS parts, either a ready `Celeritas.lha` or the AmigaOS 4
  cross compiler to build them (section 5).

## 2. Build Celeritas

Install the usual QEMU build dependencies. On Debian/Ubuntu:

```
sudo apt install build-essential python3 ninja-build pkg-config \
    libglib2.0-dev libpixman-1-dev libslirp-dev libfdt-dev zlib1g-dev \
    libsdl2-dev libgtk-3-dev libepoxy-dev libgbm-dev libvirglrenderer-dev \
    libpulse-dev \
    libssl-dev libjpeg-dev libpng-dev
```

Three of them switch features on and are optional: `libssl-dev` (host
crypto), `libjpeg-dev` and `libpng-dev` (host picture decoding; JPEG only
with libjpeg-turbo, which is what `libjpeg-dev` installs on Debian and
Ubuntu). Also
optional: `libcapstone-dev` (host disassembly in QEMU's `-d` debug logs).
Without them Celeritas builds and runs, and the guest does that work itself.

```
./configure --target-list=ppc-softmmu --enable-opengl --enable-virglrenderer \
    --enable-slirp --enable-sdl --enable-gtk --enable-vnc \
    --disable-docs --disable-rust --disable-tools --disable-guest-agent
make -j$(nproc)
```

The result is `build/qemu-system-ppc`. Run it from the build directory with
`-L <source>/pc-bios` (as in section 6), or `make install` it.

**virglrenderer with the security fix (recommended for `virtio-gpu-gl`).**
virglrenderer releases up to 1.3.0 check the size of a guest's 3D transfer in
32 bits, so a guest program can make the renderer read or write gigabytes past
a buffer (a crash, or host memory shown to the guest). Upstream has fixed it,
but no release has the fix yet. `tools/virglrenderer/build.sh` downloads
virglrenderer 1.3.0, checks its SHA-256, applies the fix and installs it to
`~/.local/celeritas-virgl` (or the folder given as its argument). It also
works in an MSYS2 UCRT64 shell on Windows. Build it first, then configure
with it on pkg-config's path:

```
tools/virglrenderer/build.sh
export PKG_CONFIG_PATH=$HOME/.local/celeritas-virgl/lib/pkgconfig
./configure ... --extra-ldflags=-Wl,-rpath,$HOME/.local/celeritas-virgl/lib
```

configure's summary must then show virglrenderer 1.3.0 (`ldd
build/qemu-system-ppc | grep virgl` shows the folder). On Windows, copy
`~/.local/celeritas-virgl/bin/libvirglrenderer-1.dll` next to
`qemu-system-ppc.exe` instead of the `-rpath` part. For a build folder that was
configured before, add `-Dpkg_config_path=$HOME/.local/celeritas-virgl/lib/pkgconfig`
to `build/pyvenv/bin/meson setup --reconfigure --clearcache build`. The test
`iovbounds` in `meson test --suite celeritas` fails (or crashes) with a
virglrenderer that lacks the fix. The macOS script `tools/macos/build-deps.sh`
applies the same fix.

### macOS (Apple Silicon)

Celeritas builds on macOS arm64 with Homebrew. It was tested on an Apple M1
Pro with macOS 26.5: AmigaOS 4.1 boots on the `pegasos2` machine, and Mesa GL
programs run through `virtio-gpu-gl-pci` on Apple's OpenGL 4.1 (Chaos Theory
renders correctly). Programs that need OpenGL ES 3.1 cannot run (see the
limits below).

**1. Libraries and tools** (Homebrew):

```
brew install pkg-config ninja meson sdl2 dtc glib pixman libslirp openssl@3 \
    jpeg-turbo libpng mesa
python3 -m pip install --user --break-system-packages pyyaml
```

**2. libepoxy and virglrenderer, patched** (needed for OpenGL only). Homebrew's
libepoxy has no EGL on macOS, and virglrenderer 1.3.0 does not work with
Apple's OpenGL as it is. The script downloads the pinned upstream releases
(libepoxy 1.5.10, virglrenderer 1.3.0), checks their SHA-256, applies the
patches in `tools/macos/patches` and installs both to
`~/.local/celeritas-deps` (set `CELERITAS_DEPS_PREFIX` to change it):

```
tools/macos/build-deps.sh
```

`./configure` and `make` do not run it: run it first, again whenever a patch
changes. The patches are written for macOS only (`#ifdef __APPLE__`); built
for another host, the same files are identical to upstream.

| Patch | What it fixes |
|---|---|
| libepoxy | EGL on Apple, loaded from Homebrew's Mesa |
| virglrenderer: shaders | blit shaders and `ARB_fragment_coord_conventions` for GLSL 1.50; `#extension ... require` becomes `enable` (Apple does not list the ARB names of features that are core in GL 3.1-4.1); the `clip_dist_temp` declaration |
| virglrenderer: multisample | the 4-sample capability (guest `samples 4`), with GL 3.2 calls instead of GL 4.3's |
| virglrenderer: blits | a depth blit between different depth formats uses the shader path (Apple's GL rejects it) |
| virglrenderer: contexts | a `glFlush` when virgl switches GL contexts; without it, copies used as textures were read half done and frames came out white |
| virglrenderer: vertex inputs | packed integer vertex data is declared as integer in the shader (the colours of such inputs were wrong) |

Not yet confirmed with a program: the vertex-input change, RGTC compressed
formats offered from GL 3.0, and writing user clip planes to
`gl_ClipDistance`.

**3. Configure and build.** Set `PKG_CONFIG_PATH` so the patched libraries are
found first, and Homebrew's OpenSSL at all (it is "keg-only": not on
pkg-config's path by itself). The libjpeg-turbo part matters only where
Homebrew keeps that one keg-only too. Without these libraries QEMU builds
without host crypto or image decoding, and the "Celeritas" part of
configure's summary says so:

```
export PKG_CONFIG_PATH=$HOME/.local/celeritas-deps/lib/pkgconfig:$(brew --prefix openssl@3)/lib/pkgconfig:$(brew --prefix jpeg-turbo)/lib/pkgconfig
./configure --target-list=ppc-softmmu --enable-sdl --enable-slirp --enable-vnc \
    --disable-vnc-sasl --disable-vmnet --enable-opengl --enable-virglrenderer \
    --disable-gtk --disable-docs --disable-rust --disable-tools --disable-guest-agent
make -C build -j$(sysctl -n hw.ncpu) qemu-system-ppc
otool -L build/qemu-system-ppc | grep -i virgl
```

The last line must show `~/.local/celeritas-deps`: with another libvirglrenderer
(Homebrew's, for example) the 3D parts misbehave. For the 2D displays only,
use `--disable-opengl --disable-virglrenderer`, drop the
`celeritas-deps` part of `PKG_CONFIG_PATH`, and skip step 2. vmnet and VNC SASL are off because their sources are not in this
tree; virtfs (9p) is on.

`make -C build qemu-system-ppc` makes the signed `build/qemu-system-ppc`;
plain `make -C build` makes `build/qemu-system-ppc-unsigned`.

**4. Run it.** Without `make install`, pass the firmware directory:

```
build/qemu-system-ppc -L <source>/pc-bios -M pegasos2 ... \
    -display sdl,gl=on -device virtio-gpu-gl-pci,addr=0x0F
```

`sudo make -C build install` puts the firmware in `/usr/local` (it leaves
root-owned files in `build/`: run `sudo chown -R $USER build` afterwards). For a
home-directory install, configure with `--prefix=$HOME/celeritas`.

**Displays:**

- `-display sdl,gl=on`: the 3D display, on a macOS OpenGL 4.1 core context
  (CGL). Use it with `virtio-gpu-gl-pci`.
- `-display sdl,gl=off` or `-display cocoa`: 2D only, with `virtio-gpu-pci`.
  The Cocoa display has no OpenGL.
- `-display egl-headless` does not work on macOS.

**Limits:**

- **Intel Macs** are untested and not in CI. Homebrew no longer has ready-built
  packages for them (`brew install` builds everything from source, which takes
  hours), so use MacPorts: see
  [quickstart-macos-x86-64.md](quickstart-macos-x86-64.md). The script finds
  MacPorts by itself.
- **No fastmem.** Direct guest memory access needs an x86-64 host with Linux
  or Windows; on macOS (and on any ARM64 host) the soft TLB is used, which
  is slower for memory-heavy programs.
- **OpenGL ES 3.1.** Apple's OpenGL stops at 4.1 and has no compute shaders.
  ANGLE on Metal does not help: the builds in VS Code, OBS and Firefox gave
  ES 3.0 only. A program that asks for an ES 3.1 context (WordCraft does) is
  refused by `mesa.library`. Programs that ask for ES 2.0, ES 3.0 or desktop GL
  up to 4.1 are not affected.
- **Leave out `blob=true` and `hostmem=`.** CGL has no buffer storage, so blob
  resources fail and Vividus uses its RAM board anyway. QEMU warns if you add
  them; a GL route with buffer storage can use them.
- The debug switches `VREND_DEBUG` of virglrenderer are compiled out in this
  build (they are off in upstream release builds too).

## 3. The parts and what each one gives

Celeritas has three layers. You can stop after any of them.

| Layer | What it gives | Needs |
| --- | --- | --- |
| **The Celeritas QEMU binary** | Faster PowerPC emulation for AmigaOS 4: system calls, Disable/Enable, TLB handling, idle loops, calls and returns between functions; AmiSSL's AES-GCM encryption done by the host (HTTPS, SFTP; when built with libssl) | nothing else: just use this `qemu-system-ppc` instead of your current one |
| **Celeritas devices** (`-device ...`) | `celeritas-accel`: memory copies, fills, 2D drawing, encryption, JPEG/PNG decoding, zlib and archive unpacking done by the host. `celeritas-net`: the guest's sockets are the PC's sockets. `celeritas-fs`: the system disk's (and other disks') file system done by the host | the matching AmigaOS parts (section 5); `celeritas-fs` also the Kickstart module (section 4) |
| **AmigaOS parts** (`Celeritas.lha`, `celfs.kmod`) | use the devices from inside AmigaOS | the devices; without them every part stays inactive |

What happens when a part is missing:

| Missing | Result |
| --- | --- |
| `celeritas-accel` or `celaccel.library` | memory copies and fills are done by the emulated CPU, as before |
| `celdt.library` | jpeg.datatype, png.datatype and z.library decode as before |
| `celxad.library` | xadmaster.library unpacks archives as before |
| `celeritas-net` or the Celeritas `bsdsocket.library` | Roadshow starts as before, on the emulated network card |
| `celeritas-fs` or `celfs.kmod` | AmigaOS's own FastFileSystem serves the disks, as before |
| libssl / libjpeg / libpng on the build host | the device reports that feature as absent; the guest does the work |

### Graphics and Vividus

Celeritas has the graphics cards `sm501`, `ati-vga`, `virtio-gpu-pci` and
`virtio-gpu-gl-pci`, and they work as on standard QEMU: for example
`-device sm501` with AmigaOS's own SM501 driver. Nothing in Celeritas needs a particular graphics driver.

*Vividus* is a separate AmigaOS 4 graphics driver for QEMU's virtio-gpu
(32-bit screens, OpenGL on the PC's graphics card). It is not part of
Celeritas; get it from [vividus-virtualis](https://github.com/orgin/vividus-virtualis) and, for OpenGL,
[vividus-mesa](https://github.com/orgin/vividus-mesa). It works on standard QEMU too.
When Vividus runs on Celeritas, it also uses:

- host 2D drawing (`celeritas-accel`) for fills, blits, text and lines;
- the monitor's refresh rate, passed by Celeritas's SDL display (so the
  screen updates at 165 Hz on a 165 Hz monitor);
- faster virtio notifications and GL screen updates (`egl-headless`).

Without Vividus, these simply go unused; everything else in this guide is
the same.
Vividus's own README explains how to set these up:
[On Celeritas](https://github.com/orgin/vividus-virtualis#on-celeritas).

## 4. Kickstart with celfs

celfs (the Celeritas file system) runs as a Kickstart module, `celfs.kmod`,
so that the system disk itself can be served by the host from the first
moment of booting. Skip this section if you do not use `celeritas-fs`.

The module is in `Celeritas.lha` (section 5). Unpack the archive on the PC
(`lha x Celeritas.lha`; Debian and Ubuntu have `lha` in the package
`lhasa`), then add the module to your Kickstart zip:

```
tools/mkkick.py /path/to/Kickstart.zip /path/to/Kickstart-celeritas.zip \
    /path/to/Celeritas/Kickstart/celfs.kmod
```

If you build the AmigaOS parts yourself, leave out the last argument: the
script then takes `amigaos/guest/build/celfs-handler`.

It puts the module in as `Kickstart/celfs.kmod` and adds
`MODULE Kickstart/celfs.kmod` right after
`MODULE Kickstart/fastfilesystem` in the Kicklayout. Boot with
`-initrd Kickstart-celeritas.zip` from then on. Without a `celeritas-fs`
device the module does nothing, so this Kickstart also boots standard QEMU.

celfs takes over **DOS\7** partitions (the standard AmigaOS 4 type) on the
drives you give it a `celeritas-fs` device for. Partitions of other types,
and drives without a device, stay with FastFileSystem.

## 5. The AmigaOS side: Celeritas.lha

`Celeritas.lha` holds the AmigaOS parts, an Installer script and
`Celeritas.guide` (AmigaGuide, the same information for Amiga users):

| File | What it does |
| --- | --- |
| `Install` | the Installer script: install or uninstall |
| `Celeritas.guide` | the documentation |
| `Libs/bsdsocket.library` | the socket library for `celeritas-net`; replaces Roadshow while that device is there |
| `Libs/celaccel.library` | host memory copies and fills |
| `Libs/celdt.library` | host JPEG/PNG decoding for jpeg.datatype and png.datatype, host z.library decompression |
| `Libs/celxad.library` | host unpacking of LhA, LZX, Zip and gzip archives for xadmaster.library |
| `C/CelProbe` | loads the parts above at boot, each only when its device is present |
| `C/celeritasprobe` | shows what is active; `celeritasprobe BENCHMARK` measures it |
| `C/celclip` | the clipboard shared with the PC |
| `Kickstart/celfs.kmod` | the Celeritas file system (section 4) |
| `CelInstall` | installs and uninstalls from a Shell; the Installer uses it for the startup files |

Every program and library carries a `$VER` tag (`Version <file> FULL`).

Download it from the
[releases](https://github.com/orgin/Celeritas/releases), or build it
(needs Docker for the AmigaOS cross compiler and the AmiSSL 5 SDK for
celeritasprobe's encryption test):

```
sh amigaos/build.sh
AMISSL_SDK_DIR=/path/to/amissl-sdk sh amigaos/package/make_lha.sh
```

The archive is `amigaos/package/dist/Celeritas.lha`.

**Install:** copy the archive to the Amiga, unpack it and double-click
`Install` in the `Celeritas` drawer (or type `CelInstall` in a Shell
there). It copies the libraries to `SYS:Celeritas/` and the commands to
`C:`, and changes the startup files once, keeping copies of the originals
(`S:Startup-Sequence.pre-celeritas`, `S:Network-Startup.pre-celeritas`):

- `S:Startup-Sequence` runs `C:CelProbe` before the DOS drivers are mounted,
  so the Celeritas socket library is loaded before any handler (for example
  an SFTP or WebDAV handler mounted at boot) opens one;
- in `S:Network-Startup`, Roadshow (`AddNetInterface`) only starts when
  CelProbe finds no Celeritas network device;
- `S:User-Startup` starts `C:celclip`, the clipboard shared with the host
  (a marked block at the end).

Optionally it copies the guide to `SYS:Documentation/Celeritas`. celfs goes
into the Kickstart zip on the PC (`tools/mkkick.py`, section 4). Installing
again updates the files and changes only what is not done yet. Uninstalling
(the Installer's "Uninstall Celeritas", or `CelInstall UNINSTALL`) restores
the startup files, takes the celclip block out, and removes the parts (and
`SYS:Kickstart/celfs.kmod` with its Kicklayout change, which versions before
1.3 could add).

**Install while your current network still works:** without the parts
installed, `celeritas-net` gives the guest no network at all (Roadshow has
no card, the Celeritas socket library is not there yet). So install with
your usual command line first, then switch to `celeritas-net`.

## 6. The QEMU command line

A complete example (system disk and work disk on celfs, Celeritas network,
Vividus graphics, sound):

```
qemu-system-ppc -machine amigaone -L /path/to/celeritas/pc-bios -rtc base=localtime \
  -cpu g3 -m 2048 \
  -display sdl,gl=on -vga none \
  -device virtio-gpu-gl-pci,addr=0x0F,blob=true,hostmem=256M \
  -device es1370,addr=0x0A \
  -drive id=hd0,media=disk,format=raw,file=system.img \
  -device celeritas-fs,drive=hd0,unit=0 \
  -drive id=hd1,media=disk,format=raw,file=work.img \
  -device celeritas-fs,drive=hd1,unit=1 \
  -kernel bboot -initrd Kickstart-celeritas.zip \
  -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
  -nic none -device celeritas-net \
  -audio pa \
  -device celeritas-accel
```

Line by line, what is Celeritas-specific:

- **`-device celeritas-accel`**: the accelerator. No options.
- **`-nic none -device celeritas-net`**: the Celeritas network instead of
  an emulated card. The Amiga's sockets are the PC's own: no NAT and no port
  forwarding. A server started on the Amiga listens on the PC, and
  `127.0.0.1` on the Amiga is the PC. Add `host-loopback=off` to keep
  Amiga programs away from services on the PC itself (its `127.0.0.0/8`,
  `0.0.0.0` and its own network addresses, and broadcasts, which the PC
  receives as well). Add `hostname=NAME` to give the Amiga its own
  host name (default: the PC's name up to the first dot). To keep the
  emulated card instead, use your usual `-device e1000e,...` line: Roadshow
  then starts as before.
- **`-device celeritas-fs,drive=hdN,unit=N`**: one per disk that celfs
  should serve, `drive=` naming the `-drive id=`. `unit=` is the AmigaOS
  unit of that disk on the IDE controller: the first `-drive` is unit 0, the
  second unit 1. Any number of disks.
- **G3 or G4?** The example uses a G3 processor (`-cpu g3`), which suits most programs. For programs
  made for AltiVec, the G4's vector unit, use `-cpu 7457_v1.2` instead. Celeritas speeds up AltiVec
  too. You can switch back at any time.
- **Sound:** `-audio pa` is for Linux (PulseAudio, or PipeWire's stand-in for it). On Windows use
  `-audio dsound`, on a Mac `-audio coreaudio`.
- **Graphics:** the example uses Vividus (`virtio-gpu-gl-pci` with
  `-display sdl,gl=on`). Without Vividus, use the card you use today, for
  example `-device sm501`.

**Put devices with a fixed `addr=` first.** QEMU gives devices without an
address the next free PCI slot in command-line order. If a Celeritas device
comes before, say, `-device es1370,addr=0x0A`, it may already have taken
slot 10, and QEMU stops with "slot 10 function 0 not available".

Not supported: `savevm` and migration while `celeritas-fs` or
`celeritas-net` is in use (they hold host state, such as queued writes and
open sockets). Never let two QEMUs use the same disk image at once.

## 7. Check that it works

Reboot after `CelInstall`, then in a Shell:

```
celeritasprobe
```

It lists every part and whether it is active: the devices, the CPU
speed-ups, which partitions the host serves, whether `bsdsocket.library`
is the Celeritas one, the guest libraries, and the graphics (including the
screen's measured update rate). It runs on any AmigaOS 4.1 system and says
so when no Celeritas device is there.

```
celeritasprobe BENCHMARK
```

also times memory, system calls, 2D drawing, files (in a temporary drawer
in `SYS:`; `DIR=Work:` uses another disk), encryption through AmiSSL and
the network over `127.0.0.1`, about 20 seconds in all. Run it on standard
QEMU too to compare.

## 8. Troubleshooting

For a report, run the probe programs as described in [probes.md](probes.md) and send their output.

**No network with `celeritas-net`; `celeritasprobe` shows Roadshow's
`bsdsocket.library`.** Something opened `bsdsocket.library` before CelProbe
ran, so Roadshow's library was loaded first. Run `CelInstall` again (it
puts `C:CelProbe` before the DOS drivers are mounted), or add
`C:CelProbe >NIL:` by hand above the `Mount ... DEVS:DOSDrivers` line in
`S:Startup-Sequence`. Until then, boot with your old network card line:
the installed startup falls back to Roadshow when `celeritas-net` is
missing.

**QEMU: "slot N function 0 not available".** A device without `addr=` took
that slot; move the devices with fixed addresses before the others
(section 6).

**A disk is not listed under "Partitions done by the host".** Check that it
has its own `-device celeritas-fs,drive=...,unit=...`, that `unit=` matches
its position, that the partition is DOS\7, and that you boot the Kickstart
with `celfs.kmod` (section 4).

**The screen updates at 60 Hz on a faster monitor (Vividus).** Use the SDL
display (`-display sdl,gl=on`); it passes the monitor's rate. With
`egl-headless` or VNC there is no monitor: set it with
`-device virtio-gpu-gl-pci,...,refresh_rate=<mHz>` (for example
`refresh_rate=144000`).

**An OpenGL window stays black; QEMU prints "IOV data size exceeds resource
capacity" and then "Illegal command buffer 852011".** This is a bug in
Vividus-Mesa's `mesa.library` 1.104 and older, and it happens with stock QEMU too
(it was seen with Yamagi Quake II's "OpenGL 3.2 (gl3)" renderer). After the
first such error, OpenGL programs that are running freeze, and new ones draw
wrongly, until every OpenGL program has been closed. If one of them crashed
instead of closing, a guest reboot may be needed.
Install [Vividus-Mesa](https://github.com/orgin/vividus-mesa/releases/latest)
1.2 or newer (`mesa.library` 1.105), or until then use a program's older GL
renderer (in Yamagi Quake II: "OpenGL 1.4 (gl1)").

**macOS: "Could not find firmware 'vof.bin'" or "Could not find dtb file
'pegasos2.dtb'".** The binary looks for its files in the install directory.
Pass `-L <source>/pc-bios`, or run `sudo make -C build install`.

**macOS: "The display backend does not have OpenGL support enabled".**
`virtio-gpu-gl-pci` needs the SDL display with GL: `-display sdl,gl=on`.

**macOS: "virtio-gpu blob=true on macOS: works only if the host GL has buffer
storage".** A warning only. Blob resources need GL buffer storage (OpenGL 4.4,
or GL_EXT_buffer_storage), which Apple's OpenGL 4.1 lacks. Without it each blob
resource fails, and Vividus uses its RAM board instead. If the guest shows
errors, remove `blob=true` and `hostmem=` from the device (section 2, macOS
part).

**macOS: frames flash white, or a GL program shows wrong colours.** Check
that QEMU loads the patched libraries: `otool -L build/qemu-system-ppc | grep
-i virgl` must show `~/.local/celeritas-deps`. Run `tools/macos/build-deps.sh`
again after a patch changes, then rebuild QEMU.

**A speed-up seems to misbehave.** Every one of them can be switched off
with an environment variable when starting QEMU, for example
`CELERITAS_TB_TABLE=0 qemu-system-ppc ...`; see
[reference.md](reference.md#environment-switches). Comparing with it off
tells whether it is involved.
