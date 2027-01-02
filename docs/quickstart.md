# Quick start

Run AmigaOS 4.1 on your PC or Mac: faster, with a better picture, and with 3D graphics.

There are three free projects for this. Each one does its own job:

| Project | In short | Do you need it? |
|---|---|---|
| **Celeritas** | A faster emulator: the program that runs AmigaOS | Optional. AmigaOS and the other two work without it |
| **Vividus** | The graphics card driver: a better picture | Optional. Needs a QEMU with [certain features](#what-vividus-needs-from-qemu) |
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

**Do you need it?** No, it is optional. AmigaOS also runs in ordinary **QEMU 11.2**, and so do
Vividus and Vividus-Mesa if that QEMU has [the features they need](#what-vividus-needs-from-qemu).

**Can you go back?** Yes. The same Amiga disk still starts in ordinary QEMU, and the installer
can also remove Celeritas.

**Home page:** [github.com/orgin/Celeritas](https://github.com/orgin/Celeritas)

---

## Which Amiga does it emulate?

These guides use the **AmigaOne**. It is the machine we test on, and the best choice if you are
starting out.

Celeritas can also emulate the **Pegasos II** and the **Sam460ex**, and AmigaOS 4.1 has an edition for
each. If you already use one of them, you can use it with Celeritas too. Some steps are different
there, and we have tested much less on them, so please tell us how it goes.

---

## Vividus: the graphics card driver

**What is it?** A driver is the software that lets AmigaOS use a graphics card. Vividus lets it use
QEMU's modern graphics card, which is connected to the real graphics card in your computer.

**What does it give you?**
- Big screens, up to 3840 x 2160 (4K), in full colour.
- Soft shadows under windows, and see-through windows.
- The base that 3D graphics need.

**Do you need it?** Only if you want the better picture or 3D. You can install Vividus on its own,
without Vividus-Mesa and without Celeritas.

**What must be there first?** A QEMU with [certain features](#what-vividus-needs-from-qemu).
Celeritas has them, and so do some builds of ordinary QEMU.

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

Not sure? Start with one. You can add the others later, in any order, as long as Vividus comes
before Vividus-Mesa.

## What Vividus needs from QEMU

QEMU is built by many people, and not every build has the same features. For Vividus and
Vividus-Mesa, yours must have:

- **Version 11.2 or newer.** We test with 11.2. Some older versions may work too.
- **The graphics card `virtio-gpu-gl-pci`.** This is the modern graphics card Vividus is made for.
- **A window with OpenGL.** It connects that card to the real one in your computer.

It does not matter who built it. The guides show how to check the QEMU you have. If yours lacks
something, this is where to get one that has it:

| Your computer | Ordinary QEMU with these features | Celeritas |
|---|---|---|
| **Linux** | Yes, if your Linux has QEMU 11.2 or newer; many have an older one. Otherwise the guide shows how to build it | has them |
| **Windows** | Yes, ready-made: the one from MSYS2, a free collection of programs. The guide shows how | has them |
| **Mac** | We do not know of a ready-made one: those from Homebrew and MacPorts lack the OpenGL part | has them |

## What you need first

- **AmigaOS 4.1 Final Edition, with the latest updates from Hyperion installed, already running in
  QEMU.** The guides use the AmigaOne; for the others, see
  [Which Amiga does it emulate?](#which-amiga-does-it-emulate) These guides do not show how to install
  AmigaOS, and AmigaOS is not part of these projects.
- **The three files you start it with:** the disk image (your Amiga's hard disk, as one big file),
  `Kickstart.zip` and `bboot`. Not sure where they are? Look in the command you start AmigaOS with:
  the disk image comes after `file=`, `bboot` after `-kernel`, and the Kickstart after `-initrd`.
- **If something has to be built: some patience, and about 10 GB of free disk space.** Celeritas
  always has to be: there is no ready-made program of it to download yet. For Vividus alone, it is
  often needed on Linux, and on a Mac. You copy and paste the commands from the guide, and the
  computer does the work.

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
