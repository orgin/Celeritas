# Quick start

Run AmigaOS 4.1 on your PC or Mac: faster, with a better picture, and with 3D graphics.

There are three free projects for this. Each one does its own job:

| Project | In short | Do you need it? |
|---|---|---|
| **Celeritas** | A faster emulator: the program that runs AmigaOS | Optional. The Windows and Mac guides use it for Vividus |
| **Vividus** | The graphics card driver: a better picture | Optional. Works with Celeritas, and on Linux also with ordinary QEMU |
| **Vividus-Mesa** | OpenGL: 3D games and programs | Optional. Needs Vividus |

This page explains what each one gives you. Then you choose the guide for your computer.

## First: what is QEMU?

AmigaOS 4.1 needs an Amiga with a PowerPC processor. **QEMU** is a free program that imitates
such a computer in a window on your PC or Mac. That is called an *emulator*.

All three projects are made for AmigaOS 4.1 running in QEMU.

---

## Celeritas: the faster emulator

**What is it?** A version of QEMU made for AmigaOS 4. You use it in place of the ordinary QEMU.

**What does it give you?**
- AmigaOS and its programs run faster.
- Your disks are faster, because your PC or Mac does the file work.
- The Amiga uses your computer's internet connection directly.
- Copy and paste text between AmigaOS and your computer.
- Pictures, archives and secure web pages open faster.

**Do you need it?** No, it is optional. On Linux you can use ordinary **QEMU 11.2** instead, and
Vividus and Vividus-Mesa work there too. For Windows and Macs, see
[Can I use ordinary QEMU?](#can-i-use-ordinary-qemu)

**Can you go back?** Yes. The same Amiga disk still starts in ordinary QEMU, and the installer
can also remove Celeritas.

**Home page:** [github.com/orgin/Celeritas](https://github.com/orgin/Celeritas)

---

## Vividus: the graphics card driver

**What is it?** A driver is the software that lets AmigaOS use a graphics card. Vividus lets it use
QEMU's modern graphics card, which is connected to the real graphics card in your computer.

**What does it give you?**
- Big screens, up to 3840 x 2160 (4K), in full colour.
- Soft shadows under windows, and see-through windows.
- The base that 3D graphics need.

**Do you need it?** Only if you want the better picture or 3D. You can install Vividus on its own,
without Vividus-Mesa. It works with Celeritas, and on Linux also with ordinary QEMU 11.2
(Windows and Mac: [it depends](#can-i-use-ordinary-qemu)). With Celeritas, drawing on the screen is faster too.

**Can you go back?** Yes. Your original `Kickstart.zip` (the files AmigaOS starts from) is never changed, and the
installer can also remove Vividus.

**Home page:** [github.com/orgin/vividus-virtualis](https://github.com/orgin/vividus-virtualis)

---

## Vividus-Mesa: 3D graphics

**What is it?** OpenGL for AmigaOS. OpenGL is what many 3D games and programs use to draw.

**What does it give you?**
- 3D games and programs that use AmigaOS's `mesa.library` (its OpenGL) run on your computer's
  graphics card.
- On a Mac, some newer 3D programs do not run, because Apple's OpenGL is an older version.

**Do you need it?** Only for such programs. AmigaOS itself does not need it.

**What must be there first?** **Vividus.** Vividus-Mesa does not work without it. It also needs
*clib4*, a free add-on for AmigaOS; the guides show how to install it.

**Can you go back?** Yes. The installer keeps your old OpenGL (`mesa.library`) and can put it back.

**Home page:** [github.com/orgin/vividus-mesa](https://github.com/orgin/vividus-mesa)

---

## Which ones should I install?

| I want... | Install |
|---|---|
| a faster AmigaOS | Celeritas |
| a better picture | Vividus |
| a better picture and 3D | Vividus, then Vividus-Mesa |
| everything | Celeritas, then Vividus, then Vividus-Mesa |

On Windows and Macs, the Celeritas program comes first in every case: the guides build on it.

Not sure? Start with Celeritas alone. You can add the others later, one at a time.

## Can I use ordinary QEMU?

It depends on your computer:

| Your computer | Ordinary QEMU 11.2 with Vividus |
|---|---|
| **Linux** | Yes, if your QEMU was built with OpenGL. The guide shows how to check, and how to build one |
| **Windows** | Perhaps. It depends on the build, and we have not tested it. Some builds stop when OpenGL is turned on. The guide uses Celeritas, which does not have that fault |
| **Mac** | Not with the usual packages: QEMU from Homebrew and MacPorts normally comes without OpenGL. The guide uses Celeritas, which has it |

In the Windows and Mac guides you use the Celeritas program, but you can still leave out the rest
of Celeritas (the part that is installed inside AmigaOS).

## What you need first

- **AmigaOS 4.1 Final Edition, already running in QEMU** (the *AmigaOne* machine). These guides do
  not show how to install AmigaOS, and AmigaOS is not part of these projects.
- **The three files you start it with:** the disk image (your Amiga's hard disk, as one big file),
  `Kickstart.zip` and `bboot`. Not sure where they are? Look in the command you start AmigaOS with:
  the disk image comes after `file=`, `bboot` after `-kernel`, and the Kickstart after `-initrd`.
- **Some patience, and about 10 GB of free disk space.** There is no ready-made Celeritas program to
  download yet: your computer builds it. (On Linux without Celeritas, it may have to build QEMU
  instead.) You copy and paste the commands from the guide, and the computer does the work.

## Now choose your computer

- **[Linux on a PC](quickstart-linux-x86-64.md)** (Intel or AMD processor)
- **[Linux on an Arm computer](quickstart-linux-arm64.md)** (for example a Snapdragon laptop)
- **[Windows 10 or 11](quickstart-windows.md)**
- **[Mac with Apple silicon](quickstart-macos-arm64.md)** (M1 or newer)
- **[Mac with an Intel processor](quickstart-macos-x86-64.md)** (nobody has told us yet if it works)

Not sure which Mac you have? Choose Apple menu > About This Mac. It says "Chip: Apple M..." or
"Processor: ... Intel ...".

Each guide keeps Celeritas, Vividus and Vividus-Mesa apart. A table at the top shows which parts you
need. Do only those.

## Words in the guides

| Word | What it means |
|---|---|
| **Terminal** | The window on your PC or Mac where you type or paste commands |
| **Shell** | The same thing inside AmigaOS |
| **Disk image** | One big file that holds a whole Amiga hard disk |
| **Kickstart** | The files AmigaOS starts from, packed in `Kickstart.zip` |
| **bboot** | The small program that loads the Kickstart |
| **.lha** | A packed file, like `.zip`, common on the Amiga |

## Something does not work?

Ask on the page of the project it is about:
- [Celeritas](https://github.com/orgin/Celeritas/issues)
- [Vividus](https://github.com/orgin/vividus-virtualis/issues)
- [Vividus-Mesa](https://github.com/orgin/vividus-mesa/issues)

[probes.md](probes.md) shows what to send along.
