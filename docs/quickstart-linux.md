# Quick start on Linux: Celeritas + Vividus + Vividus-Mesa

A shortlist of the steps for an AmigaOS 4.1 system on Celeritas, on a Linux x86-64 PC,
with every speed-up, Vividus graphics and OpenGL (Vividus-Mesa). The commands are for
Debian and Ubuntu; each step links to the full instructions.

You need:
- AmigaOS 4.1 Final Edition already installed on QEMU's AmigaOne: its system disk image,
  its `Kickstart.zip` and the `bboot` you boot it with today. The commands below expect
  them in `~/amiga` as `system.img`, `Kickstart.zip` and `bboot`; use your own names if
  they differ.
- Linux 6.13 or newer, for the graphics memory shared with the host (`blob=true`).

## On the PC

1. **Install the build tools and libraries**
   ([setup.md, section 2](setup.md#2-build-celeritas)):

       sudo apt install build-essential git curl python3 python3-yaml meson ninja-build \
           pkg-config libglib2.0-dev libpixman-1-dev libslirp-dev libfdt-dev zlib1g-dev \
           libsdl2-dev libgtk-3-dev libepoxy-dev libgbm-dev libdrm-dev \
           libvirglrenderer-dev libssl-dev libjpeg-dev libpng-dev lhasa

   `libssl-dev`, `libjpeg-dev` and `libpng-dev` give host encryption and host picture
   decoding; `lhasa` unpacks the AmigaOS archives in step 5.

2. **Get Celeritas:**

       git clone https://github.com/orgin/Celeritas.git ~/Celeritas
       cd ~/Celeritas

3. **Build virglrenderer with the security fix** (recommended for Vividus 3D; it goes to
   `~/.local/celeritas-virgl` and leaves the system's copy alone):

       tools/virglrenderer/build.sh

4. **Build Celeritas** against it:

       export PKG_CONFIG_PATH=$HOME/.local/celeritas-virgl/lib/pkgconfig
       ./configure --target-list=ppc-softmmu --enable-opengl --enable-virglrenderer \
           --enable-slirp --enable-sdl --enable-gtk --enable-vnc \
           --disable-docs --disable-rust --disable-tools --disable-guest-agent \
           --extra-ldflags=-Wl,-rpath,$HOME/.local/celeritas-virgl/lib
       make -j$(nproc)

   The result is `~/Celeritas/build/qemu-system-ppc`. Check that it uses the fixed
   virglrenderer: `ldd build/qemu-system-ppc | grep virgl` must show
   `.local/celeritas-virgl`.

   The CPU speed-ups (fastmem, hardfloat, AltiVec on the host and the rest) are on by
   default; [reference.md](reference.md) lists their switches. For a few percent more
   speed, a tuned build (LTO, PGO, `--march=native`) is in [tuned-build.md](tuned-build.md).

5. **Download and unpack the three AmigaOS archives:**

       mkdir -p ~/amiga/archives && cd ~/amiga/archives
       curl -LO https://github.com/orgin/Celeritas/releases/latest/download/Celeritas.lha
       curl -LO https://github.com/orgin/vividus-virtualis/releases/latest/download/Vividus.lha
       curl -LO https://github.com/orgin/vividus-mesa/releases/latest/download/Vividus-Mesa.lha
       lha x Celeritas.lha && lha x Vividus.lha

   The release pages: [Celeritas](https://github.com/orgin/Celeritas/releases),
   [Vividus](https://github.com/orgin/vividus-virtualis/releases),
   [Vividus-Mesa](https://github.com/orgin/vividus-mesa/releases).

6. **Make the Kickstart**: add Vividus's two drivers, then celfs (the file system done by
   the host), to a copy of your `Kickstart.zip`. Your `Kickstart.zip` stays as it is.

       cd ~/amiga
       python3 archives/Vividus/Host/mkkick.py Kickstart.zip Kickstart-vividus.zip \
           vividus.library=archives/Vividus/Kickstart/vividus.library \
           vividus.chip=archives/Vividus/Kickstart/vividus.chip
       python3 ~/Celeritas/tools/mkkick.py Kickstart-vividus.zip Kickstart-celeritas.zip \
           archives/Celeritas/Kickstart/celfs.kmod

   Details: [setup.md, section 4](setup.md#4-kickstart-with-celfs) and `Vividus.guide`
   ("The Kickstart").

## In AmigaOS

7. **Boot AmigaOS the way you do today** (your current QEMU, network card and Kickstart),
   so that the network still works while you install
   ([setup.md, section 5](setup.md#5-the-amigaos-side-celeritaslha)). Copy the three
   `.lha` files from `~/amiga/archives` to the Amiga, for example to `RAM:`.

8. **Install clib4.library 2.5 or newer** (Vividus-Mesa needs it) from the
   [clib4 releases](https://github.com/AmigaLabs/clib4/releases).

9. **Install the three archives.** In a Shell:

       cd RAM:
       lha x Celeritas.lha
       lha x Vividus.lha
       lha x Vividus-Mesa.lha

   Then double-click `Install` in each drawer, in this order:
   1. `RAM:Celeritas`;
   2. `RAM:Vividus`: say yes when it offers to install the Vividus monitor
      (`DEVS:Monitors/Vividus`);
   3. `RAM:Vividus-Mesa`: it keeps your earlier `mesa.library`, so you can go back.

   Each drawer has a guide: `Celeritas.guide`, `Vividus.guide`, `Vividus-Mesa.guide`.
   Keep the OpenGL test for step 12, then shut AmigaOS down:

       copy RAM:Vividus-Mesa/Tests/vgltri C:

## Start it

10. **Start Celeritas with every device** (each line is explained in
    [setup.md, section 6](setup.md#6-the-qemu-command-line)):

        cd ~/amiga
        ~/Celeritas/build/qemu-system-ppc -machine amigaone -L ~/Celeritas/pc-bios \
          -rtc base=localtime -cpu g3 -m 2048 \
          -display sdl,gl=on -vga none \
          -device virtio-gpu-gl-pci,addr=0x0F,blob=true,hostmem=256M \
          -device es1370,addr=0x0A \
          -drive id=hd0,media=disk,format=raw,file=system.img \
          -device celeritas-fs,drive=hd0,unit=0 \
          -kernel bboot -initrd Kickstart-celeritas.zip \
          -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
          -nic none -device celeritas-net \
          -audio pipewire \
          -device celeritas-accel

    - Keep the devices with a fixed `addr=` first.
    - For a second disk (for example `work.img`), add
      `-drive id=hd1,media=disk,format=raw,file=work.img -device celeritas-fs,drive=hd1,unit=1`
      after the first disk's two lines.
    - Without PipeWire, use `-audio pa` (PulseAudio) or `-audio alsa`.

11. **Choose a Vividus screen mode** in Prefs/ScreenMode: RGB16PC is the fastest for
    OpenGL, ARGB32 gives the best colours.

## Check it

12. In a Shell:

        celeritasprobe
        vividusprobe
        vgltri

    `celeritasprobe` lists every Celeritas part and whether it is active, `vividusprobe`
    what Vividus uses (and why, where something is off), and `vgltri` draws a triangle
    with OpenGL. `celeritasprobe BENCHMARK` also times Celeritas; run it on standard QEMU
    too to compare.

## Help

- Troubleshooting: [setup.md, section 8](setup.md#8-troubleshooting), and the
  troubleshooting part of `Vividus.guide`.
- Questions and bugs:
  - Celeritas: [Celeritas issues](https://github.com/orgin/Celeritas/issues)
  - Vividus: [Vividus issues](https://github.com/orgin/vividus-virtualis/issues)
  - Vividus-Mesa: [Vividus-Mesa issues](https://github.com/orgin/vividus-mesa/issues)
