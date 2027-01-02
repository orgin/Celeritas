# Quick start: Linux on an Arm computer

How to install Celeritas, Vividus and Vividus-Mesa on an Arm (arm64) computer with Linux, for example a
Snapdragon X laptop.

What they are and what they give you: [quickstart.md](quickstart.md).

Other computers: [Linux on a PC](quickstart-linux-x86-64.md), [Windows](quickstart-windows.md), [Mac with Apple silicon](quickstart-macos-arm64.md), [Intel Mac](quickstart-macos-x86-64.md).

## Choose your parts

Every part is optional: do only the ones you want. Part 3 needs Part 2.

| Part | What you get | Do it if |
|---|---|---|
| [Get ready](#get-ready) | | always |
| [Part 1: Celeritas](#part-1-celeritas) | a faster AmigaOS | you want it. AmigaOS, Vividus and Vividus-Mesa do not need it |
| [Part 2: Vividus](#part-2-vividus) | a better picture | you want it. Works with Celeritas, and with any QEMU that has [these features](#what-your-qemu-must-have) |
| [Part 3: Vividus-Mesa](#part-3-vividus-mesa) | OpenGL for 3D games and programs | you want it. Needs Part 2 |

## What to expect on Arm

- Celeritas lacks one speed-up here: the direct access to the Amiga's memory (fastmem). Programs that work a lot
  on memory run slower than on a PC. All the other parts of Celeritas work.
- Every change to Celeritas is built on Arm, and its self-tests run there.
- Vividus has been reported to work on one Arm computer (Qualcomm). Nobody has reported on OpenGL
  programs there yet. Please tell us what `vividusprobe` and `vgltri` say, working or not.
- The Amiga's `ping` does not work with Celeritas's own network. Web, mail and file transfer do.
- The commands are for Ubuntu 24.04 or newer.

## Get ready

You need:
- AmigaOS 4.1 Final Edition, with the latest updates from Hyperion installed, already running on
  QEMU's AmigaOne: its disk image, its `Kickstart.zip` and the `bboot` you start it with today. Not sure where they are? Look in the
  command you start it with: the disk image comes after `file=`, `bboot` after `-kernel`, and the
  Kickstart after `-initrd`.

  Do you use the Pegasos II or the Sam460ex instead? Read
  [this note](quickstart.md#which-amiga-does-it-emulate) first.

Type or paste the commands in a Terminal window on the computer, unless the guide says "in an AmigaOS
Shell".

1. **Turn on Ubuntu's "universe" packages.**

       sudo apt install software-properties-common
       sudo add-apt-repository universe
       sudo apt update

   Some Arm versions of Ubuntu come with them turned off.

2. **Put your Amiga files in one folder.**

   Make the folder:

       mkdir -p ~/amiga

   Shut AmigaOS down. Then move your three files into that folder, or copy them and keep the
   originals as a backup. Give them the names `system.img` (the disk image), `Kickstart.zip` (do
   not unpack it) and `bboot`. Check them with `ls ~/amiga`.

   From now on, use only the disk image in this folder.

3. **Install the tools and libraries.**

       sudo apt install build-essential git curl python3 python3-venv python3-yaml xorriso meson ninja-build \
           pkg-config libglib2.0-dev libpixman-1-dev libslirp-dev libfdt-dev zlib1g-dev \
           libsdl2-dev libgtk-3-dev libepoxy-dev libgbm-dev libdrm-dev libpulse-dev \
           libvirglrenderer-dev libssl-dev libjpeg-dev libpng-dev lhasa

   `lhasa` unpacks the Amiga archives; the rest is for building ([setup.md, section 2](setup.md#2-build-celeritas)).

4. **Make a copy of your Kickstart.**

   The parts add their drivers to this copy. Your `Kickstart.zip` stays as it is.

       cd ~/amiga
       mkdir -p archives
       cp Kickstart.zip Kickstart-new.zip

   Do this once only. Doing it again later would take the drivers out again.

### How to copy files to the Amiga

Each part has an archive (`.lha`) to copy from `~/amiga/archives` on the computer to `RAM:` on the Amiga.
Use the way you copy files today. If you have no such way, here are two.

**With a CD image** (needs nothing extra on the Amiga):

1. In the Terminal window, put your archives on an Amiga CD:

       cd ~/amiga
       xorriso -as mkisofs -quiet -J -r -V AMIGAFILES -o files.iso archives

2. Put the CD in the Amiga's drive. In your start command, look for `id=cd` and write `,file=files.iso`
   right after it. If there is no `id=cd`, add `-cdrom files.iso` at the end. Type `cd ~/amiga` before
   you start it.
3. In an AmigaOS Shell, type:

       copy CD0:#?.lha RAM:

Make the CD again when you have downloaded new archives, and only while AmigaOS is not running.

**With a web browser on the Amiga:**

1. In a second Terminal window, type:

       cd ~/amiga/archives
       python3 -m http.server --bind 127.0.0.1 8000

2. In the browser on the Amiga, open `http://10.0.2.2:8000/` (this needs QEMU's usual `user` network).
   Once AmigaOS runs with Celeritas's own network (Part 1), open
   `http://127.0.0.1:8000/` instead.
3. Click the archive and save it to `RAM:`.
4. When you have all your files, press Ctrl+C in that window.

`RAM:` is emptied when the Amiga restarts, so install what you copied before you shut down.

---

## Part 1: Celeritas

*Optional. Skip it if you want to use another QEMU.*

### On the computer

1. **Get Celeritas.**

       git clone https://github.com/orgin/Celeritas.git ~/Celeritas

2. **Build the graphics library.**

       cd ~/Celeritas
       tools/virglrenderer/build.sh

   This is virglrenderer with a security fix. It goes to `~/.local/celeritas-virgl` and leaves the
   system's own copy alone. Vividus uses it; build it now, so you can add Vividus later.

3. **Build Celeritas.**

       cd ~/Celeritas
       export PKG_CONFIG_PATH=$HOME/.local/celeritas-virgl/lib/pkgconfig
       ./configure --target-list=ppc-softmmu --enable-opengl --enable-virglrenderer \
           --enable-slirp --enable-sdl --enable-gtk --enable-vnc \
           --disable-docs --disable-rust --disable-tools --disable-guest-agent \
           --extra-ldflags=-Wl,-rpath,$HOME/.local/celeritas-virgl/lib
       make -j$(nproc)

   The program is then `~/Celeritas/build/qemu-system-ppc`. For a few percent more speed there is a
   tuned build: [tuned-build.md](tuned-build.md).

4. **Download the AmigaOS part, and add its disk driver to the Kickstart.**

       cd ~/amiga/archives
       curl -LO https://github.com/orgin/Celeritas/releases/latest/download/Celeritas.lha
       lha x Celeritas.lha
       cd ~/amiga
       python3 ~/Celeritas/tools/mkkick.py Kickstart-new.zip Kickstart-new.zip \
           archives/Celeritas/Kickstart/celfs.kmod

   Details: [setup.md, section 4](setup.md#4-kickstart-with-celfs).

### In AmigaOS

5. **Start AmigaOS the way you do today.**

   Use your QEMU and your start command, but change the paths of the disk image, `Kickstart.zip` and `bboot` to
   the ones in `~/amiga`. Otherwise you install on the old disk. Do not use `Kickstart-new.zip` yet.

   **Already did Part 2?** Then use the start command from Part 2, unchanged.

   Copy `Celeritas.lha` to `RAM:` ([how](#how-to-copy-files-to-the-amiga)).

6. **Install it.**

   In an AmigaOS Shell:

       cd RAM:
       lha x Celeritas.lha

   Open the `Celeritas` drawer in `RAM:`, double-click `Install` and let it install. Then shut AmigaOS down and
   close QEMU.

### Start and check

7. **Start AmigaOS with Celeritas.**

   **Already did Part 2?** Then do not use this command, but the first one in
   [Part 2, "Start AmigaOS with Vividus"](#start-and-check-1).

       cd ~/amiga
       ~/Celeritas/build/qemu-system-ppc -machine amigaone -L ~/Celeritas/pc-bios \
         -rtc base=localtime -cpu g3 -m 2048 \
         -display sdl -vga none \
         -device sm501 \
         -device es1370,addr=0x0A \
         -drive id=hd0,media=disk,format=raw,file=system.img \
         -device celeritas-fs,drive=hd0,unit=0 \
         -kernel bboot -initrd Kickstart-new.zip \
         -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
         -nic none -device celeritas-net \
         -audio pa \
         -device celeritas-accel

   This uses the graphics card most people have today (`sm501`). If yours is another one, use your
   own `-device` line for it.

8. **Check it.**

   In an AmigaOS Shell, type `celeritasprobe`. It lists every Celeritas part and says whether it is
   active.

**Done.** You can stop here, or go on with Part 2.

More: [setup.md](setup.md) (what each part does, the start command line by line, problems),
[reference.md](reference.md) (every option and speed-up),
[Celeritas.guide](../amigaos/package/Celeritas/Celeritas.guide).

---

## Part 2: Vividus

*Optional. Needs a QEMU with the features below. Celeritas is one; it does not have to be Celeritas.*

### What your QEMU must have

| Feature | How to check it in the Terminal window |
|---|---|
| QEMU 11.2 or newer (older ones are not tested here) | `qemu-system-ppc --version` |
| The graphics card `virtio-gpu-gl-pci` | `qemu-system-ppc -device help` lists it |
| An `sdl` window | `qemu-system-ppc -display help` lists it |

Celeritas from Part 1 has all of this. **If you did Part 1, go to step 2.**

### On the computer

1. **Only if you skipped Part 1: get a QEMU with these features.**

   Does the QEMU you have pass all three checks? Then go to the next step.

   Otherwise build ordinary QEMU. It goes to its own folder and leaves your present QEMU alone:

       cd ~
       curl -LO https://download.qemu.org/qemu-11.2.0.tar.xz
       tar xf qemu-11.2.0.tar.xz
       cd qemu-11.2.0
       ./configure --target-list=ppc-softmmu --enable-opengl --enable-virglrenderer \
           --enable-slirp --enable-sdl --enable-gtk --enable-vnc \
           --disable-docs --disable-rust --disable-tools --disable-guest-agent
       make -j$(nproc)

   The program is then `~/qemu-11.2.0/build/qemu-system-ppc`.

2. **Download Vividus.**

       cd ~/amiga/archives
       curl -LO https://github.com/orgin/vividus-virtualis/releases/latest/download/Vividus.lha
       lha x Vividus.lha

### In AmigaOS

3. **Start AmigaOS the way you did until now.**

   Did you do Part 1? Use the start command from there. Otherwise start AmigaOS the way you do today,
   but change the paths of the disk image, `Kickstart.zip` and `bboot` to the ones in `~/amiga`.

   Copy `Vividus.lha` to `RAM:` ([how](#how-to-copy-files-to-the-amiga)).

4. **Install it.**

   In an AmigaOS Shell:

       cd RAM:
       lha x Vividus.lha

   Open the `Vividus` drawer in `RAM:`, double-click `Install` and choose "Install". Say **yes** when it offers to
   install the Vividus monitor. Then shut AmigaOS down and close QEMU.

### On the computer again

5. **Add its two drivers to the Kickstart.**

       cd ~/amiga
       python3 archives/Vividus/Host/mkkick.py Kickstart-new.zip Kickstart-new.zip \
           vividus.library=archives/Vividus/Kickstart/vividus.library \
           vividus.chip=archives/Vividus/Kickstart/vividus.chip

   This needs Vividus 1.3.1 or newer, which step 2 downloads. Do not use the `mkkick.py` of an older
   version here: it destroys the file.

### Start and check

6. **Start AmigaOS with Vividus.**

   Use the command that fits.

   **With Celeritas (Part 1):**

       cd ~/amiga
       ~/Celeritas/build/qemu-system-ppc -machine amigaone -L ~/Celeritas/pc-bios \
         -rtc base=localtime -cpu g3 -m 2048 \
         -display sdl,gl=on -vga none \
         -device virtio-gpu-gl-pci,addr=0x0F,blob=true,hostmem=256M \
         -device es1370,addr=0x0A \
         -drive id=hd0,media=disk,format=raw,file=system.img \
         -device celeritas-fs,drive=hd0,unit=0 \
         -kernel bboot -initrd Kickstart-new.zip \
         -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
         -nic none -device celeritas-net \
         -audio pa \
         -device celeritas-accel

   **With another QEMU:**

       cd ~/amiga
       ~/qemu-11.2.0/build/qemu-system-ppc -machine amigaone \
         -rtc base=localtime -cpu g3 -m 2048 \
         -display sdl,gl=on -vga none \
         -device virtio-gpu-gl-pci,addr=0x0F,blob=true,hostmem=256M \
         -device es1370,addr=0x0A \
         -drive id=hd0,media=disk,format=raw,file=system.img \
         -kernel bboot -initrd Kickstart-new.zip \
         -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
         -netdev user,id=net0 -device rtl8139,netdev=net0 \
         -audio pa

   If you use the QEMU you already had, type `qemu-system-ppc` in place of the long name.

   The `-netdev` line is QEMU's simple network card; if you have network lines of your own today, use
   those.

   **Linux older than 6.13** (`uname -r` shows your version): leave out `,blob=true,hostmem=256M`. With
   it, your graphics card also does the large drawing work.

7. **Choose a screen mode.**

   Open the `Prefs` drawer on your System disk, then `ScreenMode`, and choose a Vividus mode:
   RGB16PC is the fastest for OpenGL, ARGB32 gives the best colours.

8. **Turn on shadows and see-through windows, if you like.**

   Open `GUI` in the `Prefs` drawer, click "Effects" in the list, tick "Enable" under "Compositing
   effects" and click "Save". ([More about it](https://github.com/orgin/vividus-virtualis#turning-on-compositing).)

9. **Check it.**

   In an AmigaOS Shell, type `vividusprobe`. It lists what Vividus uses and, where something is off,
   why.

**Done.** You can stop here, or go on with Part 3.

More: [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide) (settings, screen modes, known limits, problems, removing it),
[Vividus README](https://github.com/orgin/vividus-virtualis/blob/main/README.md).

---

## Part 3: Vividus-Mesa

*Optional. Needs Vividus: do Part 2 first, and start AmigaOS with its command.*

### On the computer

1. **Download Vividus-Mesa, and clib4, which it needs.**

       cd ~/amiga/archives
       curl -LO https://github.com/orgin/vividus-mesa/releases/latest/download/Vividus-Mesa.lha
       curl -LO https://github.com/AmigaLabs/clib4/releases/download/v2.6/clib4-v2.6.lha

### In AmigaOS

2. **Copy both archives to `RAM:`.**

   Start AmigaOS with the command from Part 2, then copy them
   ([how](#how-to-copy-files-to-the-amiga)).

3. **Install clib4 first.**

   Skip this step if you already have clib4 2.5 or newer: `Version LIBS:clib4.library` in an AmigaOS Shell
   shows it. Not sure? Just do it. In the Shell:

       cd RAM:
       lha x clib4-v2.6.lha

   Open the `clib4` drawer in `RAM:` and double-click `Install`.

4. **Install Vividus-Mesa.**

   In the Shell:

       cd RAM:
       lha x Vividus-Mesa.lha

   Open the `Vividus-Mesa` drawer in `RAM:`, double-click `Install` and choose "Install". It keeps
   your old `mesa.library`, so you can go back.

5. **Check it.**

   In the Shell:

       RAM:Vividus-Mesa/Tests/vgltri

   It draws a triangle with OpenGL and ends with `PASSED`.

**Done.**

More: [Vividus-Mesa.guide](https://github.com/orgin/vividus-mesa/blob/main/mesa/release/Vividus-Mesa.guide) (settings, known limits, problems, going back),
[Vividus-Mesa README](https://github.com/orgin/vividus-mesa/blob/main/README.md).

---

## Good to know

- **Keys:** Ctrl+Alt+G releases the mouse, Ctrl+Alt+F switches full screen.
- **Save typing:** put your start command in a text file `start.sh` in the `amiga` folder and start it
  with `sh ~/amiga/start.sh`.
- **No sound?** Try `-audio alsa` instead of `-audio pa`.
- **OpenGL with ordinary QEMU:** your system's virglrenderer may lack a security fix that Celeritas's
  has. It matters if you run Amiga programs you do not trust
  ([setup.md, section 2](setup.md#2-build-celeritas)).
- **G3 or G4?** The commands use a G3 processor (`-cpu g3`), which suits most programs. For programs
  made for AltiVec, the G4's vector unit, use `-cpu 7457_v1.2` instead. Celeritas speeds up AltiVec
  too. You can switch back at any time.
- **A second disk** (for example `work.img`): after the lines of the first disk, add
  `-drive id=hd1,media=disk,format=raw,file=work.img`. With Celeritas, also add
  `-device celeritas-fs,drive=hd1,unit=1`.
- **Order matters:** if you add a `-device` line of your own, put it after the ones shown here.
- **Never start two emulators with the same disk image.** It damages the disk.
- **If AmigaOS does not start,** go back to the last command that worked. `Kickstart.zip` is still
  your original. Then add one `-device` line at a time and tell us which one stops it.
- **Every option explained:** [setup.md, section 6](setup.md#6-the-qemu-command-line) and
  "QEMU's options" in [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide).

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

- Making a report: [probes.md](probes.md) shows which programs to run and what to send.
- Problems: [setup.md, section 8](setup.md#8-troubleshooting), "When something is off" in
  [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide) and in
  [Vividus-Mesa.guide](https://github.com/orgin/vividus-mesa/blob/main/mesa/release/Vividus-Mesa.guide).
- Questions and bugs:
  - Celeritas: [Celeritas issues](https://github.com/orgin/Celeritas/issues)
  - Vividus: [Vividus issues](https://github.com/orgin/vividus-virtualis/issues)
  - Vividus-Mesa: [Vividus-Mesa issues](https://github.com/orgin/vividus-mesa/issues)
