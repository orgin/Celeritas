# Quick start on Windows: Celeritas + Vividus + Vividus-Mesa

A shortlist of the steps for an AmigaOS 4.1 system on Celeritas, on a 64-bit Windows PC with
an Intel or AMD processor, with Vividus graphics and OpenGL (Vividus-Mesa). Each step links to
the full instructions. (Other systems: [Linux](quickstart-linux-x86-64.md), [Linux on arm64](quickstart-linux-arm64.md),
[Mac with Apple silicon](quickstart-macos-arm64.md), [Intel Mac](quickstart-macos-x86-64.md).)

What to expect on Windows:
- **Speed:** about the same as on a Linux PC with the same processor. Every CPU speed-up works,
  the direct access to guest memory (fastmem) included.
- **Graphics:** Vividus and OpenGL need desktop OpenGL from the graphics card's driver. Current
  NVIDIA and AMD cards, and Intel graphics from about 2015 on (HD Graphics 510 and newer), have
  OpenGL 4.6, which is enough for everything here. Older Intel graphics have less (HD 4000: 4.0),
  so some OpenGL programs may not run on them.
- **Disks, network, sound and the clipboard** work as on Linux. AmigaOS's `ping` does not work
  through `celeritas-net`.
- **Building** takes longer than on Linux, because starting many small programs is slow on
  Windows and the virus scanner looks at every file.
- Every change is built and its self-tests run on Windows. Releases are tested with AmigaOS on
  Linux PCs. If something here differs from what you see, please report it (see Help).

You need:
- AmigaOS 4.1 Final Edition already installed on QEMU's AmigaOne: its system disk image,
  its `Kickstart.zip` and the `bboot` you boot it with today. Step 1 shows where to put them.
- Windows 10 (version 1809 or newer) or Windows 11, 64-bit. Windows on an Arm processor is not
  covered here.
- A working graphics driver. If Device Manager > Display adapters says "Microsoft Basic Display
  Adapter", or OpenGL does not start, install the driver from the card's or laptop's maker.
- About 10 GB of free disk space for MSYS2 and the build.

## On the PC

Type the commands of steps 1 to 8 and 11 in the **MSYS2 UCRT64** window of step 1 (paste with
Shift+Insert). Those of steps 9, 10 and 13 are for the Amiga.

1. **Install MSYS2** from [msys2.org](https://www.msys2.org), then open **MSYS2 UCRT64** from
   the Start menu (not "MSYS2 MSYS" or "MINGW64"). Update it. If the window closes itself, open
   it again and run the same command once more:

       pacman -Syu

   `~` is your MSYS2 home folder, normally `C:\msys64\home\<your name>`. If your Windows user name
   has a space or an accented or other non-English letter in it (é, ö, ...), type this first in every new window; `~`
   is then `C:\celeritas`:

       mkdir -p /c/celeritas && export HOME=/c/celeritas && cd

   Make the folder for your AmigaOS files and open it:

       mkdir -p ~/amiga && explorer "$(cygpath -w ~/amiga)"

   Shut AmigaOS down, and move your disk image, `Kickstart.zip` and `bboot` there, or copy them
   and keep the originals as a backup. The commands below expect the names `system.img`,
   `Kickstart.zip` (not unpacked) and `bboot`. Check them with `ls ~/amiga`: Explorer
   hides endings, so a file can really be called `Kickstart.zip.zip`.
   From then on use only the disk image in this folder.

2. **Install the build tools and libraries**
   ([README.md, Windows](../README.md#windows-msys2-ucrt64)):

       pacman -S --needed git base-devel 7zip mingw-w64-ucrt-x86_64-toolchain \
           mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-python \
           mingw-w64-ucrt-x86_64-glib2 mingw-w64-ucrt-x86_64-pixman \
           mingw-w64-ucrt-x86_64-libslirp mingw-w64-ucrt-x86_64-SDL2 \
           mingw-w64-ucrt-x86_64-gtk3 mingw-w64-ucrt-x86_64-libepoxy \
           mingw-w64-ucrt-x86_64-openssl mingw-w64-ucrt-x86_64-libjpeg-turbo \
           mingw-w64-ucrt-x86_64-libpng mingw-w64-ucrt-x86_64-meson \
           mingw-w64-ucrt-x86_64-python-yaml

   Press Enter when it asks which packages to install. `7zip` unpacks the AmigaOS archives in
   step 6.

3. **Get Celeritas:**

       git clone https://github.com/orgin/Celeritas.git ~/Celeritas

4. **Build virglrenderer with the security fix** (Vividus needs virglrenderer; this goes to
   `~/.local/celeritas-virgl`):

       cd ~/Celeritas
       tools/virglrenderer/build.sh

5. **Build Celeritas** against it, and put virglrenderer's DLL next to the program:

       cd ~/Celeritas
       export PKG_CONFIG_PATH=$HOME/.local/celeritas-virgl/lib/pkgconfig
       ./configure --target-list=ppc-softmmu --enable-opengl --enable-virglrenderer \
           --enable-slirp --enable-sdl --enable-gtk --enable-vnc \
           --disable-docs --disable-rust --disable-tools --disable-guest-agent
       make -C build -j$(nproc) qemu-system-ppc.exe
       cp ~/.local/celeritas-virgl/bin/libvirglrenderer-1.dll build/

   The summary that `configure` prints must show `VirGL support` as `YES 1.3.0`. The result is
   `~/Celeritas/build/qemu-system-ppc.exe`. It needs the DLLs of MSYS2, so start it from the
   MSYS2 UCRT64 window, as in step 11.

   The CPU speed-ups (fastmem, hardfloat, AltiVec on the host and the rest) are on by
   default; [reference.md](reference.md) lists their switches.

6. **Download the AmigaOS archives, and unpack two of them:**

       mkdir -p ~/amiga/archives && cd ~/amiga/archives
       curl -LO https://github.com/orgin/Celeritas/releases/latest/download/Celeritas.lha
       curl -LO https://github.com/orgin/vividus-virtualis/releases/latest/download/Vividus.lha
       curl -LO https://github.com/orgin/vividus-mesa/releases/latest/download/Vividus-Mesa.lha
       curl -LO https://github.com/AmigaLabs/clib4/releases/download/v2.6/clib4-v2.6.lha
       7z x Celeritas.lha && 7z x Vividus.lha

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
   usually copy files. If you have no such way, let the PC serve them:

       cd ~/amiga/archives
       python3 -m http.server --bind 127.0.0.1 8000

   and open `http://10.0.2.2:8000/` in a web browser on the Amiga (with QEMU's usual `user`
   network, that address is the PC). Save the files to `RAM:`, then press Ctrl+C on the PC.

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
        ~/Celeritas/build/qemu-system-ppc.exe -machine amigaone -L ~/Celeritas/pc-bios \
          -rtc base=localtime -cpu g3 -m 2048 \
          -display sdl,gl=on -vga none \
          -device virtio-gpu-gl-pci,addr=0x0F \
          -device es1370,addr=0x0A \
          -drive id=hd0,media=disk,format=raw,file=system.img \
          -device celeritas-fs,drive=hd0,unit=0 \
          -kernel bboot -initrd Kickstart-celeritas.zip \
          -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
          -nic none -device celeritas-net \
          -audio dsound \
          -device celeritas-accel

    - Keep the devices with a fixed `addr=` first.
    - For a second disk (for example `work.img`), add
      `-drive id=hd1,media=disk,format=raw,file=work.img -device celeritas-fs,drive=hd1,unit=1`
      after the first disk's two lines.
    - **Ctrl+Alt+G** releases the mouse, **Ctrl+Alt+F** switches full screen.
    - **Firewall:** when a program on the Amiga starts a server, Windows may ask whether to let
      QEMU through. Allow it if other computers should reach that server (this needs administrator
      rights). If it was refused, Windows does not ask again: tick QEMU under "Allow an app
      through Windows Firewall" instead. Programs that connect to others (a browser, mail) work
      either way.
    - **Two graphics chips** (many laptops): in Settings > System > Display > Graphics (Windows 10:
      "Graphics settings"), add
      `qemu-system-ppc.exe` from `Celeritas\build` and choose "High performance" under Options.
    - **Blurred picture** with Windows scaling above 100%: right-click `qemu-system-ppc.exe`,
      Properties > Compatibility > Change high DPI settings, tick the override and choose
      "Application".
    - **Remote Desktop** may give QEMU no usable OpenGL: sit at the PC itself.
    - **Shared graphics memory** lets the graphics card do large 2D work and the window effects
      too. Try it once all this works: add `,blob=true,hostmem=256M` after `addr=0x0F`. It needs
      OpenGL 4.4, which most Intel graphics from before about 2015 do not have. Leave it out if
      the picture gets slower or wrong.
    - **Without the MSYS2 window:** make a `.bat` file in your `amiga` folder. Its first line is
      `set PATH=C:\msys64\ucrt64\bin;%PATH%`, its second the whole command above on one line,
      without the `\` at the line ends and with `..\Celeritas\build\qemu-system-ppc.exe` and
      `-L ..\Celeritas\pc-bios` in place of the `~` paths.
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
- On Windows, include in a report (instead of the Linux commands in probes.md): the Windows
  version, the processor, the graphics card and its driver version, and everything QEMU printed
  in the MSYS2 window.
- Questions and bugs:
  - Celeritas: [Celeritas issues](https://github.com/orgin/Celeritas/issues)
  - Vividus: [Vividus issues](https://github.com/orgin/vividus-virtualis/issues)
  - Vividus-Mesa: [Vividus-Mesa issues](https://github.com/orgin/vividus-mesa/issues)
