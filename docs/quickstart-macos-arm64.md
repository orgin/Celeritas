# Quick start on a Mac with Apple silicon: Celeritas + Vividus + Vividus-Mesa

A shortlist of the steps for an AmigaOS 4.1 system on Celeritas, on a Mac with an Apple processor (M1 or newer), with
Vividus graphics and OpenGL (Vividus-Mesa). Each step links to the full instructions. (Other
systems: [Intel Mac](quickstart-macos-x86-64.md), [Linux](quickstart-linux-x86-64.md),
[Linux on arm64](quickstart-linux-arm64.md), [Windows](quickstart-windows.md).)

What to expect:
- **Speed:** AmigaOS's floating point and AltiVec run on the Mac's own units. One speed-up is
  missing: fastmem, the direct access to guest memory. Programs that work a lot on memory gain
  less from Celeritas than on a Linux or Windows PC.
- **Graphics:** Vividus and OpenGL use Apple's own OpenGL. macOS still has it, but Apple stopped
  at version 4.1: programs that ask for more, or for OpenGL ES 3.1, do not run. Vividus's 2D work
  and the window effects are done by the Mac's processor, because Apple's OpenGL lacks what they
  need on the graphics chip. Graphics memory cannot be shared (`blob=true`).
- **Disks, network, sound and the clipboard** work as on Linux.
- Everything is built for Apple silicon; Rosetta is not needed.
- Every change is built and its self-tests run on a Mac with Apple silicon. Releases are tested
  with AmigaOS on Linux PCs. On a Mac, AmigaOS has run on QEMU's `pegasos2` machine with OpenGL
  programs. This page's `amigaone` machine and Vividus's screen driver should work the same way.
  Please tell us how it goes (see Help).

You need:
- AmigaOS 4.1 Final Edition already installed on QEMU's AmigaOne: its system disk image,
  its `Kickstart.zip` and the `bboot` you boot it with today. Step 1 shows where to put them.
- macOS 15 or newer, with the latest updates.
- About 10 GB of free disk space.

## On the Mac

Type the commands of steps 1 to 8 and 11 in Terminal. Those of steps 9, 10 and 13 are for the
Amiga.

1. **Install Apple's command line tools and Homebrew:**

       xcode-select --install

   Click Install in the window that opens, and wait until it has finished.
   Then install Homebrew as [brew.sh](https://brew.sh) says, do what it prints under "Next
   steps", and open a new Terminal window.

   Make the folder for your AmigaOS files and open it:

       mkdir -p ~/amiga && open ~/amiga

   Shut AmigaOS down, and move your disk image, `Kickstart.zip` and `bboot` there, or copy them
   and keep the originals as a backup. The commands below expect the names `system.img`,
   `Kickstart.zip` (not unpacked) and `bboot`. Check them with `ls ~/amiga`: Finder can hide
   endings such as `.zip`.
   From then on use only the disk image in this folder.

2. **Install the build tools and libraries**
   ([setup.md, macOS](setup.md#macos-apple-silicon)):

       brew install pkg-config ninja meson sdl2 dtc glib pixman libslirp openssl@3 \
           jpeg-turbo libpng mesa lhasa
       python3 -m pip install --user --break-system-packages pyyaml

   If the last command says `no such option`, open a new Terminal window and repeat it: Apple's
   older `python3` was used. `lhasa` unpacks the AmigaOS archives in step 6.

3. **Get Celeritas:**

       git clone https://github.com/orgin/Celeritas.git ~/Celeritas

4. **Build libepoxy and virglrenderer with the macOS patches** (OpenGL needs them; they go to
   `~/.local/celeritas-deps`, and virglrenderer gets its security fix too):

       cd ~/Celeritas
       tools/macos/build-deps.sh

5. **Build Celeritas** against them:

       cd ~/Celeritas
       export PKG_CONFIG_PATH=$HOME/.local/celeritas-deps/lib/pkgconfig:$(brew --prefix openssl@3)/lib/pkgconfig:$(brew --prefix jpeg-turbo)/lib/pkgconfig
       ./configure --target-list=ppc-softmmu --enable-sdl --enable-slirp --enable-vnc \
           --disable-vnc-sasl --disable-vmnet --enable-opengl --enable-virglrenderer \
           --disable-gtk --disable-docs --disable-rust --disable-tools --disable-guest-agent
       make -C build -j$(sysctl -n hw.ncpu) qemu-system-ppc

   The result is `~/Celeritas/build/qemu-system-ppc`. Check that it uses the patched
   virglrenderer: `otool -L build/qemu-system-ppc | grep -i virgl` must show
   `.local/celeritas-deps`.

   The CPU speed-ups that work on a Mac are on by default; [reference.md](reference.md)
   lists their switches.

6. **Download the AmigaOS archives, and unpack two of them:**

       mkdir -p ~/amiga/archives && cd ~/amiga/archives
       curl -LO https://github.com/orgin/Celeritas/releases/latest/download/Celeritas.lha
       curl -LO https://github.com/orgin/vividus-virtualis/releases/latest/download/Vividus.lha
       curl -LO https://github.com/orgin/vividus-mesa/releases/latest/download/Vividus-Mesa.lha
       curl -LO https://github.com/AmigaLabs/clib4/releases/download/v2.6/clib4-v2.6.lha
       lha x Celeritas.lha && lha x Vividus.lha

   The release pages: [Celeritas](https://github.com/orgin/Celeritas/releases),
   [Vividus](https://github.com/orgin/vividus-virtualis/releases),
   [Vividus-Mesa](https://github.com/orgin/vividus-mesa/releases),
   [clib4](https://github.com/AmigaLabs/clib4/releases) (Vividus-Mesa needs 2.5 or newer).

7. **Make the Kickstart**: add Vividus's two drivers, then celfs (the file system done by
   the host), to a copy of your `Kickstart.zip`. Your `Kickstart.zip` stays as it is.

       cd ~/amiga
       python3 archives/Vividus/Host/mkkick.py Kickstart.zip Kickstart-vividus.zip \
           vividus.library=archives/Vividus/Kickstart/vividus.library \
           vividus.chip=archives/Vividus/Kickstart/vividus.chip
       python3 ~/Celeritas/tools/mkkick.py Kickstart-vividus.zip Kickstart-celeritas.zip \
           archives/Celeritas/Kickstart/celfs.kmod

   Details: [setup.md, section 4](setup.md#4-kickstart-with-celfs), and "The Kickstart"
   in [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide).

## In AmigaOS

8. **Boot AmigaOS the way you do today** (your current QEMU, network card and Kickstart),
   so that the network still works while you install
   ([setup.md, section 5](setup.md#5-the-amigaos-side-celeritaslha)), but with the disk image
   in `~/amiga`: change the path in your start command if you moved or copied it. Never run two
   QEMUs on the same image.

   Copy the four `.lha` files from `~/amiga/archives` to `RAM:` on the Amiga, in the way you
   usually copy files. If you have no such way, let the Mac serve them:

       cd ~/amiga/archives
       python3 -m http.server --bind 127.0.0.1 8000

   and open `http://10.0.2.2:8000/` in a web browser on the Amiga (with QEMU's usual `user`
   network, that address is the Mac). Save the files to `RAM:`, then press Ctrl+C on the Mac.

9. **Install clib4.library**, which Vividus-Mesa needs. In an AmigaOS Shell:

       cd RAM:
       lha x clib4-v2.6.lha

   Then double-click `Install` in the `clib4` drawer.

10. **Install the three archives.** In the AmigaOS Shell:

        cd RAM:
        lha x Celeritas.lha
        lha x Vividus.lha
        lha x Vividus-Mesa.lha

    Then double-click `Install` in each drawer, in this order:
    1. `RAM:Celeritas`;
    2. `RAM:Vividus`: say yes when it offers to install the Vividus monitor
       (`DEVS:Monitors/Vividus`);
    3. `RAM:Vividus-Mesa`: it keeps your earlier `mesa.library`, so you can go back.

    Each drawer has a guide, also readable online:
    [Celeritas.guide](../amigaos/package/Celeritas/Celeritas.guide),
    [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide) ("Installing", "The monitor"),
    [Vividus-Mesa.guide](https://github.com/orgin/vividus-mesa/blob/main/mesa/release/Vividus-Mesa.guide).

    Copy the OpenGL test to `C:` for step 13 (`RAM:` is emptied when you shut down):

        copy RAM:Vividus-Mesa/Tests/vgltri C:

    Then shut AmigaOS down and close QEMU.

## Start it

11. **Start Celeritas with every device** (each line is explained in
    [setup.md, section 6](setup.md#6-the-qemu-command-line)):

        cd ~/amiga
        ~/Celeritas/build/qemu-system-ppc -machine amigaone -L ~/Celeritas/pc-bios \
          -rtc base=localtime -cpu g3 -m 2048 \
          -display sdl,gl=on,window-close=off -vga none \
          -device virtio-gpu-gl-pci,addr=0x0F \
          -device es1370,addr=0x0A \
          -drive id=hd0,media=disk,format=raw,file=system.img \
          -device celeritas-fs,drive=hd0,unit=0 \
          -kernel bboot -initrd Kickstart-celeritas.zip \
          -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
          -nic none -device celeritas-net \
          -audio coreaudio \
          -device celeritas-accel

    - Keep the devices with a fixed `addr=` first.
    - For a second disk (for example `work.img`), add
      `-drive id=hd1,media=disk,format=raw,file=work.img -device celeritas-fs,drive=hd1,unit=1`
      after the first disk's two lines.
    - The **Command keys are the Amiga keys**. macOS keeps some combinations for itself (Cmd+Q, W,
      H, M and Tab). `window-close=off` stops Cmd+Q from switching the Amiga off without a
      shutdown: shut down from AmigaOS, or press Ctrl+C in Terminal if it hangs.
    - **Control+Option+G** releases the mouse, **Control+Option+F** switches full screen.
    - Do not add `blob=true` or `hostmem=`: Apple's OpenGL cannot share graphics memory.
    - If AmigaOS does not start this way, try the command line you use today with Celeritas's
      program and `-L ~/Celeritas/pc-bios`, then add the devices one at a time, and tell us which
      one stops it.
    - The devices' options: [reference.md, Devices](reference.md#devices); Vividus's
      QEMU options: "QEMU's options" in [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide) and the
      [Vividus README](https://github.com/orgin/vividus-virtualis/blob/main/README.md).

12. **Choose a Vividus screen mode and turn on compositing.** In Prefs/ScreenMode, RGB16PC is the fastest for
    OpenGL, ARGB32 gives the best colours ("Screen modes" in [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide)).

    Then turn on window compositing (soft shadows, see-through windows): open Prefs/GUI,
    choose "Effects" in the Subsystem list, tick "Enable" under "Compositing effects" and
    click "Save". It works at once, on 16- and 32-bit screen modes. Details: [Turning on
    compositing](https://github.com/orgin/vividus-virtualis#turning-on-compositing) in the
    Vividus README, or "Compositing" in Vividus.guide.

    On a Retina display, choose a mode no larger than the "looks like" size in System Settings >
    Displays. macOS enlarges the picture, so it looks slightly soft.

## Check it

13. In an AmigaOS Shell:

        celeritasprobe
        vividusprobe
        vgltri

    `celeritasprobe` lists every Celeritas part and whether it is active, `vividusprobe`
    what Vividus uses (and why, where something is off), and `vgltri` draws a triangle
    with OpenGL. `celeritasprobe BENCHMARK` also times Celeritas; run it on standard QEMU
    too to compare. What they report: [setup.md, section 7](setup.md#7-check-that-it-works),
    "Checking it" in [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide) and the
    [vividusprobe README](https://github.com/orgin/vividus-virtualis/blob/main/tools/vividusprobe/README.md).

## More information

**Celeritas** (this repository):
- [setup.md](setup.md): the full setup guide, of which this page is the short form: what each part gives, what happens when one is left out, the virglrenderer fix, the Kickstart, the installer's changes to the startup files, and troubleshooting.
- [reference.md](reference.md): every device and its options, the CPU speed-ups, the display, every `CELERITAS_*` environment switch, the AmigaOS programs and the graphics drivers.
- [tuned-build.md](tuned-build.md): faster builds with LTO, PGO and `--march=native`.
- [Celeritas.guide](../amigaos/package/Celeritas/Celeritas.guide): the AmigaOS-side documentation (also in Celeritas.lha).
- [amigaos/README.md](../amigaos/README.md): the AmigaOS libraries and programs, and how to build them yourself.
- [bench/README.md](../bench/README.md): the benchmarks, for measuring your own setup.
- [development.md](development.md): for working on Celeritas itself.

**Vividus** (graphics card driver, [vividus-virtualis](https://github.com/orgin/vividus-virtualis)):
- [README.md](https://github.com/orgin/vividus-virtualis/blob/main/README.md): what Vividus is, what you need, building and installing by hand, and known QEMU issues.
- [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide): the user guide (also in Vividus.lha): installing, the Kickstart, QEMU's options, the monitor, screen modes, settings, known limits, troubleshooting and removing it.
- [chip/README.md](https://github.com/orgin/vividus-virtualis/blob/main/chip/README.md): vividus.chip, the graphics card driver: what it does and its logs.
- [library/README.md](https://github.com/orgin/vividus-virtualis/blob/main/library/README.md): vividus.library, the virtio-gpu driver underneath, and its interface.
- [tools/vividusprobe/README.md](https://github.com/orgin/vividus-virtualis/blob/main/tools/vividusprobe/README.md): what vividusprobe reports.
- [tests/README.md](https://github.com/orgin/vividus-virtualis/blob/main/tests/README.md): the test and measurement programs.

**Vividus-Mesa** (OpenGL, [vividus-mesa](https://github.com/orgin/vividus-mesa)):
- [README.md](https://github.com/orgin/vividus-mesa/blob/main/README.md): what is there, building the mesa.library, and what it needs to run.
- [Vividus-Mesa.guide](https://github.com/orgin/vividus-mesa/blob/main/mesa/release/Vividus-Mesa.guide): the user guide (also in Vividus-Mesa.lha).
- [mesa/README.md](https://github.com/orgin/vividus-mesa/blob/main/mesa/README.md): the AmigaOS winsys and each Mesa patch.
- [mesa/rig/README.md](https://github.com/orgin/vividus-mesa/blob/main/mesa/rig/README.md): the mesa.library build, the library and the GL test programs.

**clib4** (needed by Vividus-Mesa): [AmigaLabs/clib4](https://github.com/AmigaLabs/clib4).

## Help

- Making a report: [probes.md](probes.md) shows which probe programs to run and what to send.
- Troubleshooting: [setup.md, section 8](setup.md#8-troubleshooting), "When something is
  off" and "Known limits" in [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide), and [Vividus-Mesa.guide](https://github.com/orgin/vividus-mesa/blob/main/mesa/release/Vividus-Mesa.guide).
- On a Mac, include in a report (instead of the Linux commands in probes.md): the model and
  processor, the macOS version, and everything QEMU printed in Terminal.
- Questions and bugs:
  - Celeritas: [Celeritas issues](https://github.com/orgin/Celeritas/issues)
  - Vividus: [Vividus issues](https://github.com/orgin/vividus-virtualis/issues)
  - Vividus-Mesa: [Vividus-Mesa issues](https://github.com/orgin/vividus-mesa/issues)
