# Quick start: Windows

How to install Celeritas, Vividus and Vividus-Mesa on a PC with Windows 10 or 11 and an Intel or AMD
processor.

What they are and what they give you: [quickstart.md](quickstart.md).

Other computers: [Linux on a PC](quickstart-linux-x86-64.md), [Linux on an Arm computer](quickstart-linux-arm64.md), [Mac with Apple silicon](quickstart-macos-arm64.md), [Intel Mac](quickstart-macos-x86-64.md).

## Choose your parts

Every part is optional: do only the ones you want. Part 3 needs Part 2.

| Part | What you get | Do it if |
|---|---|---|
| [Get ready](#get-ready) | | always |
| [Part 1: Celeritas](#part-1-celeritas) | a faster AmigaOS | you want it. AmigaOS, Vividus and Vividus-Mesa do not need it |
| [Part 2: Vividus](#part-2-vividus) | a better picture | you want it. Works with Celeritas, and with any QEMU that has [these features](#what-your-qemu-must-have) |
| [Part 3: Vividus-Mesa](#part-3-vividus-mesa) | OpenGL for 3D games and programs | you want it. Needs Part 2 |

## What to expect on Windows

- Celeritas runs about as fast as on Linux with the same PC. Every speed-up works.
- Vividus and Vividus-Mesa also work with the ordinary QEMU 11.2 from MSYS2. We tested that Windows
  program with AmigaOS, but on Linux with Wine, not yet on a real Windows PC.
- On Windows 11, OpenGL can run much slower in ordinary QEMU than it should: Windows may slow down its
  timers. It still works. Celeritas has a fix for this.
- Vividus needs a graphics card with a good OpenGL driver. Current NVIDIA and AMD cards, and Intel
  graphics from about 2015 on, have one. Older Intel graphics may not run every OpenGL program.
- Only Celeritas has to be built. That takes longer than on Linux: Windows is slow at starting many
  small programs.
- The Amiga's `ping` does not work with Celeritas's own network. Web, mail and file transfer do.
- Every change to Celeritas is built on Windows, and its self-tests run there. Releases are tested with AmigaOS on
  Linux. If something differs from this guide, please tell us.

## Get ready

You need:
- AmigaOS 4.1 Final Edition, with the latest updates from Hyperion installed, already running on
  QEMU's AmigaOne: its disk image, its `Kickstart.zip` and the `bboot` you start it with today. Not sure where they are? Look in the
  command you start it with: the disk image comes after `file=`, `bboot` after `-kernel`, and the
  Kickstart after `-initrd`.

  Do you use the Pegasos II or the Sam460ex instead? Read
  [this note](quickstart.md#which-amiga-does-it-emulate) first.
- Windows 10 (version 1809 or newer) or Windows 11, 64-bit, not on an Arm processor.
- Your graphics card's own driver. If Device Manager > Display adapters says "Microsoft Basic Display
  Adapter", install the driver from the maker of the card or laptop first.
- About 10 GB of free disk space if you build Celeritas, or about 5 GB without it.

All commands go in the **MSYS2 UCRT64** window from step 1, unless the guide says "in an AmigaOS
Shell". Paste with Shift+Insert.

1. **Install MSYS2.**

   It is a free set of building tools, from [msys2.org](https://www.msys2.org). Then open **MSYS2 UCRT64**
   from the Start menu (not "MSYS2 MSYS" or "MINGW64") and update it:

       pacman -Syu

   If the window closes itself, open it again and type the same command once more.

   `~` in the commands is your MSYS2 home folder, normally `C:\msys64\home\<your name>`.

   **Only if your Windows user name has a space, an accent or a non-English letter in it** (é, ö, ...):
   type this first in every new window. `~` is then `C:\celeritas`.

       mkdir -p /c/celeritas && export HOME=/c/celeritas && cd

2. **Put your Amiga files in one folder.**

   Make the folder:

       mkdir -p ~/amiga && explorer "$(cygpath -w ~/amiga)"

   Shut AmigaOS down. Then move your three files into that folder, or copy them and keep the
   originals as a backup. Give them the names `system.img` (the disk image), `Kickstart.zip` (do
   not unpack it) and `bboot`. Check them with `ls ~/amiga`:
   Windows hides endings, so a file can really be called `Kickstart.zip.zip`.

   From now on, use only the disk image in this folder.

3. **Install the basic tools.**

       pacman -S --needed 7zip xorriso mingw-w64-ucrt-x86_64-python

   Answer `y` when it asks. `7zip` unpacks the Amiga archives, and `xorriso` makes CD images.

4. **Make a copy of your Kickstart.**

   The parts add their drivers to this copy. Your `Kickstart.zip` stays as it is.

       cd ~/amiga
       mkdir -p archives
       cp Kickstart.zip Kickstart-new.zip

   Do this once only. Doing it again later would take the drivers out again.

### How to copy files to the Amiga

Each part has an archive (`.lha`) to copy from `~/amiga/archives` on the PC to `RAM:` on the Amiga.
Use the way you copy files today. If you have no such way, here are two.

**With a CD image** (needs nothing extra on the Amiga):

1. In the MSYS2 UCRT64 window, put your archives on an Amiga CD:

       cd ~/amiga
       xorriso -as mkisofs -quiet -J -r -V AMIGAFILES -o files.iso archives

2. Put the CD in the Amiga's drive. In your start command, look for `id=cd` and write `,file=files.iso`
   right after it. If there is no `id=cd`, add `-cdrom files.iso` at the end. Type `cd ~/amiga` before
   you start it. If you start AmigaOS from somewhere else than the MSYS2 window, write
   the full name of `files.iso` ([which one?](#in-amigaos)).
3. In an AmigaOS Shell, type:

       copy CD0:#?.lha RAM:

Make the CD again when you have downloaded new archives, and only while AmigaOS is not running.

**With a web browser on the Amiga:**

1. In a second MSYS2 UCRT64 window, type:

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

### On the PC

1. **Install what building needs.**

       pacman -S --needed git base-devel mingw-w64-ucrt-x86_64-toolchain \
           mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-python \
           mingw-w64-ucrt-x86_64-glib2 mingw-w64-ucrt-x86_64-pixman \
           mingw-w64-ucrt-x86_64-libslirp mingw-w64-ucrt-x86_64-SDL2 \
           mingw-w64-ucrt-x86_64-gtk3 mingw-w64-ucrt-x86_64-libepoxy \
           mingw-w64-ucrt-x86_64-openssl mingw-w64-ucrt-x86_64-libjpeg-turbo \
           mingw-w64-ucrt-x86_64-libpng mingw-w64-ucrt-x86_64-meson \
           mingw-w64-ucrt-x86_64-python-yaml

   Press Enter when it asks which packages to install
   ([README.md, Windows](../README.md#windows-msys2-ucrt64)).

2. **Get Celeritas.**

       git clone https://github.com/orgin/Celeritas.git ~/Celeritas

3. **Build the graphics library.**

       cd ~/Celeritas
       tools/virglrenderer/build.sh

   This is virglrenderer with a security fix. Vividus uses it.

4. **Build Celeritas.**

       cd ~/Celeritas
       export PKG_CONFIG_PATH=$HOME/.local/celeritas-virgl/lib/pkgconfig
       ./configure --target-list=ppc-softmmu --enable-opengl --enable-virglrenderer \
           --enable-slirp --enable-sdl --enable-gtk --enable-vnc \
           --disable-docs --disable-rust --disable-tools --disable-guest-agent
       make -C build -j$(nproc) qemu-system-ppc.exe
       cp ~/.local/celeritas-virgl/bin/libvirglrenderer-1.dll build/

   The summary that `configure` prints must show `VirGL support` as `YES 1.3.0`.

5. **Download the AmigaOS part, and add its disk driver to the Kickstart.**

       cd ~/amiga/archives
       curl -LO https://github.com/orgin/Celeritas/releases/latest/download/Celeritas.lha
       7z x Celeritas.lha
       cd ~/amiga
       python3 ~/Celeritas/tools/mkkick.py Kickstart-new.zip Kickstart-new.zip \
           archives/Celeritas/Kickstart/celfs.kmod

   Details: [setup.md, section 4](setup.md#4-kickstart-with-celfs).

### In AmigaOS

6. **Start AmigaOS the way you do today.**

   Use your QEMU and your start command, but change the paths of the disk image, `Kickstart.zip` and `bboot` to
   the ones in `~/amiga`. Otherwise you install on the old disk. Do not use `Kickstart-new.zip` yet.

   Do you start AmigaOS from a `.bat` file or the Command Prompt? `~/amiga` does not work there. Write the
   full name, normally `C:\msys64\home\<your name>\amiga`. To see yours, type `cygpath -w ~/amiga` in the
   MSYS2 UCRT64 window.

   **Already did Part 2?** Then use the start command from Part 2, unchanged.

   Copy `Celeritas.lha` to `RAM:` ([how](#how-to-copy-files-to-the-amiga)).

7. **Install it.**

   In an AmigaOS Shell:

       cd RAM:
       lha x Celeritas.lha

   Open the `Celeritas` drawer in `RAM:`, double-click `Install` and let it install. Then shut AmigaOS down and
   close QEMU.

### Start and check

8. **Start AmigaOS with Celeritas.**

   **Already did Part 2?** Then do not use this command, but the first one in
   [Part 2, "Start AmigaOS with Vividus"](#start-and-check-1).

       cd ~/amiga
       ~/Celeritas/build/qemu-system-ppc.exe -machine amigaone -L ~/Celeritas/pc-bios \
         -rtc base=localtime -cpu g3 -m 2048 \
         -display sdl -vga none \
         -device sm501 \
         -device es1370,addr=0x0A \
         -drive id=hd0,media=disk,format=raw,file=system.img \
         -device celeritas-fs,drive=hd0,unit=0 \
         -kernel bboot -initrd Kickstart-new.zip \
         -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
         -nic none -device celeritas-net \
         -audio dsound \
         -device celeritas-accel

   This uses the graphics card most people have today (`sm501`). If yours is another one, use your
   own `-device` line for it.

9. **Check it.**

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

| Feature | How to check it in the MSYS2 UCRT64 window |
|---|---|
| QEMU 11.2 or newer (older ones are not tested here) | `qemu-system-ppc --version` |
| The graphics card `virtio-gpu-gl-pci` | `qemu-system-ppc -device help` lists it |
| An `sdl` window | `qemu-system-ppc -display help` lists it |

"Command not found"? This window does not know your QEMU. Do step 1, or type its full name, for example
`"/c/Program Files/qemu/qemu-system-ppc.exe" --version`.

Celeritas from Part 1 has all of this. **If you did Part 1, go to step 2.**

### On the PC

1. **Only if you skipped Part 1: get a QEMU with these features.**

   MSYS2 has ordinary QEMU ready-made, with everything Vividus needs. Nothing has to be built:

       pacman -S --needed mingw-w64-ucrt-x86_64-qemu mingw-w64-ucrt-x86_64-ncurses

   Another QEMU for Windows works too if it passes the three checks. Some builds do not, and some close
   at once when OpenGL is turned on. Use the one from MSYS2 then.

2. **Download Vividus.**

       cd ~/amiga/archives
       curl -LO https://github.com/orgin/vividus-virtualis/releases/latest/download/Vividus.lha
       7z x Vividus.lha

### In AmigaOS

3. **Start AmigaOS the way you did until now.**

   Did you do Part 1? Use the start command from there. Otherwise start AmigaOS the way you do today,
   but change the paths of the disk image, `Kickstart.zip` and `bboot` to the ones in `~/amiga`.

   Do you start AmigaOS from a `.bat` file or the Command Prompt? `~/amiga` does not work there. Write the
   full name, normally `C:\msys64\home\<your name>\amiga`. To see yours, type `cygpath -w ~/amiga` in the
   MSYS2 UCRT64 window.

   Copy `Vividus.lha` to `RAM:` ([how](#how-to-copy-files-to-the-amiga)).

4. **Install it.**

   In an AmigaOS Shell:

       cd RAM:
       lha x Vividus.lha

   Open the `Vividus` drawer in `RAM:`, double-click `Install` and choose "Install". Say **yes** when it offers to
   install the Vividus monitor. Then shut AmigaOS down and close QEMU.

### On the PC again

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
       ~/Celeritas/build/qemu-system-ppc.exe -machine amigaone -L ~/Celeritas/pc-bios \
         -rtc base=localtime -cpu g3 -m 2048 \
         -display sdl,gl=on -vga none \
         -device virtio-gpu-gl-pci,addr=0x0F \
         -device es1370,addr=0x0A \
         -drive id=hd0,media=disk,format=raw,file=system.img \
         -device celeritas-fs,drive=hd0,unit=0 \
         -kernel bboot -initrd Kickstart-new.zip \
         -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
         -nic none -device celeritas-net \
         -audio dsound \
         -device celeritas-accel

   **With another QEMU:**

       cd ~/amiga
       qemu-system-ppc -machine amigaone \
         -rtc base=localtime -cpu g3 -m 2048 \
         -display sdl,gl=on -vga none \
         -device virtio-gpu-gl-pci,addr=0x0F \
         -device es1370,addr=0x0A \
         -drive id=hd0,media=disk,format=raw,file=system.img \
         -kernel bboot -initrd Kickstart-new.zip \
         -drive if=none,id=cd -device ide-cd,drive=cd,bus=ide.1 \
         -netdev user,id=net0 -device rtl8139,netdev=net0 \
         -audio dsound

   Type it in the MSYS2 UCRT64 window. `qemu-system-ppc` is MSYS2's QEMU from step 1.
   For another one, type its full name instead.

   The `-netdev` line is QEMU's simple network card; if you have network lines of your own today, use
   those.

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

### On the PC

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
- **Start with a double-click:** make a `.bat` file in your `amiga` folder. Its first line is
  `set PATH=C:\msys64\ucrt64\bin;%PATH%`. Its second line is the whole start command on one line,
  without `cd ~/amiga` and without the `\` at the line ends, with
  `..\Celeritas\build\qemu-system-ppc.exe` and `-L ..\Celeritas\pc-bios` in place of the `~` names.
  MSYS2's own QEMU is just `qemu-system-ppc.exe`, without `-L`.
- **Firewall:** when a program on the Amiga starts a server, Windows may ask whether to let QEMU
  through. Allow it if other computers should reach that server (this needs administrator rights).
  If it was refused, tick QEMU under "Allow an app through Windows Firewall". Web browsers and mail
  on the Amiga work either way.
- **Two graphics chips** (many laptops): in Settings > System > Display > Graphics (Windows 10:
  "Graphics settings"), add `qemu-system-ppc.exe` from `Celeritas\build` (MSYS2's own QEMU: from
  `C:\msys64\ucrt64\bin`) and choose "High performance" under Options.
- **Blurred picture:** right-click `qemu-system-ppc.exe`, Properties > Compatibility > Change high DPI
  settings, tick the override and choose "Application".
- **Remote Desktop** may give QEMU no usable OpenGL: sit at the PC itself.
- **Faster large drawing with Vividus on Celeritas:** once all works, try `,blob=true,hostmem=256M` after
  `addr=0x0F`. It needs OpenGL 4.4, which most Intel graphics from before about 2015 do not have.
  Leave it out if the picture gets slower or wrong.
- **OpenGL with another QEMU:** its virglrenderer may lack a security fix that Celeritas's has. It
  matters if you run Amiga programs you do not trust ([setup.md, section 2](setup.md#2-build-celeritas)).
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
  On Windows, send these instead of the Linux details: the Windows version, the processor, the
  graphics card and its driver version, and everything QEMU printed in the MSYS2 window.
- Problems: [setup.md, section 8](setup.md#8-troubleshooting), "When something is off" in
  [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide) and in
  [Vividus-Mesa.guide](https://github.com/orgin/vividus-mesa/blob/main/mesa/release/Vividus-Mesa.guide).
- Questions and bugs:
  - Celeritas: [Celeritas issues](https://github.com/orgin/Celeritas/issues)
  - Vividus: [Vividus issues](https://github.com/orgin/vividus-virtualis/issues)
  - Vividus-Mesa: [Vividus-Mesa issues](https://github.com/orgin/vividus-mesa/issues)
