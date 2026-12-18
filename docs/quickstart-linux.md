# Quick start on Linux: Celeritas + Vividus + Vividus-Mesa

A shortlist of the steps for an AmigaOS 4.1 system on Celeritas, on a Linux x86-64 PC,
with every speed-up, Vividus graphics and OpenGL (Vividus-Mesa). Each step links to the
full instructions.

You need AmigaOS 4.1 Final Edition already installed on QEMU's AmigaOne (a system disk
image and its `Kickstart.zip`), and Linux 6.13 or newer for the shared graphics memory
(`blob=true`).

## On the PC

1. **Install the build dependencies** (Debian/Ubuntu `apt` line in
   [setup.md, section 2](setup.md#2-build-celeritas)). Include `libssl-dev`,
   `libjpeg-dev` and `libpng-dev`: without them, host encryption and picture decoding are
   left out.
2. **Build the patched virglrenderer** (recommended for Vividus 3D):
   `tools/virglrenderer/build.sh`, then point configure at it
   ([setup.md, section 2](setup.md#2-build-celeritas)).
3. **Build Celeritas**: `./configure --target-list=ppc-softmmu --enable-opengl
   --enable-virglrenderer --enable-slirp --enable-sdl ...` and `make`
   ([setup.md, section 2](setup.md#2-build-celeritas)). For a few percent more speed,
   build with LTO, PGO and `--march=native` instead ([tuned-build.md](tuned-build.md)).
   The CPU speed-ups (fastmem, hardfloat, AltiVec on the host and the rest) are on by
   default; [reference.md](reference.md) lists their switches.
4. **Download the three AmigaOS archives:**
   - `Celeritas.lha`: [Celeritas releases](https://github.com/orgin/Celeritas/releases)
   - `Vividus.lha`: [Vividus releases](https://github.com/orgin/vividus-virtualis/releases)
   - `Vividus-Mesa.lha`: [Vividus-Mesa releases](https://github.com/orgin/vividus-mesa/releases)
5. **Make the Kickstart**: unpack `Vividus.lha` and `Celeritas.lha` on the PC (with
   `lha` / lhasa), then add Vividus's drivers and celfs to a copy of your `Kickstart.zip`:

       python3 Vividus/Host/mkkick.py Kickstart.zip Kickstart-vividus.zip \
           vividus.library=Vividus/Kickstart/vividus.library \
           vividus.chip=Vividus/Kickstart/vividus.chip
       python3 <celeritas>/tools/mkkick.py Kickstart-vividus.zip Kickstart-celeritas.zip \
           Celeritas/Kickstart/celfs.kmod

   Your `Kickstart.zip` stays as it is. Details:
   [setup.md, section 4](setup.md#4-kickstart-with-celfs) and `Vividus.guide`
   ("The Kickstart").

## In AmigaOS

Boot your old setup first: your network card still works there (see the note in
[setup.md, section 5](setup.md#5-the-amigaos-side-celeritaslha)).

6. **Install clib4.library 2.5 or newer** (needed by Vividus-Mesa):
   [clib4 releases](https://github.com/AmigaLabs/clib4/releases).
7. **Install the three archives**: copy them to the Amiga, unpack them and double-click
   `Install` in each drawer, in this order:
   1. `Celeritas`;
   2. `Vividus`: say yes when it offers to install the Vividus monitor (`DEVS:Monitors/Vividus`);
   3. `Vividus-Mesa`, which keeps your earlier `mesa.library` so it can be restored.

   Each archive has a guide: `Celeritas.guide`, `Vividus.guide` and `Vividus-Mesa.guide`.

## Start it

8. **Start Celeritas with every device** (the full example, explained line by line, is
   in [setup.md, section 6](setup.md#6-the-qemu-command-line)):

       qemu-system-ppc -machine amigaone -L <celeritas>/pc-bios -rtc base=localtime \
         -cpu g3 -m 2048 \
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

   Keep the devices with a fixed `addr=` first. Add one `-drive` +
   `-device celeritas-fs` pair per extra disk.
9. **Choose a Vividus screen mode** in Prefs/ScreenMode: RGB16PC is the fastest for GL,
   and ARGB32 gives the best colours.

## Check it

10. In a Shell, run:
    - `celeritasprobe`: every Celeritas part, and whether it is active;
    - `vividusprobe`: what Vividus uses, and why where something is off;
    - `vgltri` from the `Vividus-Mesa/Tests` drawer: a quick OpenGL check.

    `celeritasprobe BENCHMARK` also times it; run it on standard QEMU too to compare.

## Help

- Troubleshooting: [setup.md, section 8](setup.md#8-troubleshooting) and `Vividus.guide`.
- Questions and bugs:
  - Celeritas: [Celeritas issues](https://github.com/orgin/Celeritas/issues)
  - Vividus: [Vividus issues](https://github.com/orgin/vividus-virtualis/issues)
  - Vividus-Mesa: [Vividus-Mesa issues](https://github.com/orgin/vividus-mesa/issues)
