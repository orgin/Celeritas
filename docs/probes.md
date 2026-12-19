# Probe tools: see what is active, and send us a report

Celeritas, Vividus and Vividus-Mesa each come with small Shell programs that show what is
switched on and what is not, and why. Run them when something doesn't work, when it is
slower than you expected, or just to see what your setup uses. Their output is what we need
to find a problem, so please include it in every report.

## 1. The tools

| Program | Comes from | What it shows |
|---|---|---|
| `celeritasprobe` | Celeritas.lha (installed to `C:`) | every Celeritas part and whether it is active: the devices, the CPU speed-ups, which partitions the PC serves (celfs), whether the network library is the Celeritas one, the AmigaOS libraries, and the screen's measured refresh rate |
| `celeritasprobe BENCHMARK` | the same | also times memory, system calls, 2D drawing, files, encryption and the network (about 20 seconds) |
| `vividusprobe` | Vividus.lha (installed to `C:`) | what the graphics drivers use, one line per part, with the reason where something is off: versions of vividus.library, vividus.chip and mesa.library, 3D and host memory (blob), the PC's graphics card, the screen, and the 2D and OpenGL paths |
| `vividustest tri` | the same | draws a triangle on the PC's graphics card and checks it pixel by pixel; ends with `PASSED` |
| `vividustest status` | the same | the graphics device, its sessions and objects, and errors reported by the PC |
| `Tests/vgltri` | Vividus-Mesa.lha (the `Tests` drawer) | an OpenGL triangle, checked pixel by pixel, then frames in a window; ends with `PASSED` |
| `Tests/vgltex` | the same | textures, vertex formats and a desktop OpenGL context; ends with `PASSED` |

All of them run on any AmigaOS 4.1 system. A part that isn't installed is reported as
missing; that by itself tells us something.

## 2. Make a report

Open a Shell and type these lines. Each one adds its output to the file `RAM:report.txt`.

1. **Always**, what is active:

       celeritasprobe >RAM:report.txt
       vividusprobe >>RAM:report.txt

2. **For graphics or OpenGL problems**, also add the two triangle tests. Replace
   `RAM:Vividus-Mesa` with the place where you unpacked Vividus-Mesa.lha:

       vividustest tri >>RAM:report.txt
       vividustest status >>RAM:report.txt
       RAM:Vividus-Mesa/Tests/vgltri >>RAM:report.txt

3. **For a program that fails or draws wrongly**, turn on the drivers' log, run the program
   until the problem shows, then add the log:

       SetEnv Vividus/Debug 1
       (start the program and let the problem happen)
       DumpDebugBuffer >>RAM:report.txt
       UnSetEnv Vividus/Debug

4. **For speed problems**, add the benchmark:

       celeritasprobe BENCHMARK >>RAM:report.txt

   For an OpenGL program that is slow, also switch on Vividus-Mesa's frame counters before
   you start it. They write a line every 2 seconds to the log (frame rate, draws, waits):

       SetEnv MESA_RIG_STATS 1
       (start the program and let it run for 20 seconds or so)
       DumpDebugBuffer >>RAM:report.txt
       UnSetEnv MESA_RIG_STATS

   If you can, also run `celeritasprobe BENCHMARK` on standard QEMU with the same disk image
   and send both results: the comparison shows where the time goes.

## 3. Get the report off the Amiga

- **With Celeritas running**, the clipboard is shared with the PC (celclip, started at boot).
  Open the file with `SYS:Utilities/NotePad RAM:report.txt`, choose Select all and then Copy
  in its Edit menu, and paste it on the PC. This works with the SDL window, and with VNC viewers
  that share the clipboard.
- **Otherwise**, copy `RAM:report.txt` to a disk or network share that the PC can read, or take
  screenshots of the Shell window.

## 4. Add a few lines from the PC

In a terminal on the PC:

    ~/Celeritas/build/qemu-system-ppc --version
    git -C ~/Celeritas log -1 --oneline
    lsb_release -d; uname -mr
    glxinfo -B

(`glxinfo` comes from the `mesa-utils` package: `sudo apt install mesa-utils`.)

Also send:
- the full QEMU command line you start it with;
- anything QEMU printed in the terminal, especially just before a crash or a black screen;
- what you did, what you expected, and what happened instead.

## 5. Where to send it

- Celeritas (the emulator, the devices, celfs, the network, speed): [Celeritas issues](https://github.com/orgin/Celeritas/issues)
- Vividus (the screen, 2D, the graphics drivers): [Vividus issues](https://github.com/orgin/vividus-virtualis/issues)
- Vividus-Mesa (OpenGL programs): [Vividus-Mesa issues](https://github.com/orgin/vividus-mesa/issues)

Not sure which one? Send it to Celeritas; we move it where it belongs.

## More about each tool

- `celeritasprobe`: [setup.md, section 7](setup.md#7-check-that-it-works), and
  [setup.md, section 8](setup.md#8-troubleshooting) for the usual fixes.
- `vividusprobe` and `vividustest`: "Checking it" and "When something is off" in
  [Vividus.guide](https://github.com/orgin/vividus-virtualis/blob/main/release/Vividus.guide), and the
  [vividusprobe README](https://github.com/orgin/vividus-virtualis/blob/main/tools/vividusprobe/README.md).
- The Vividus-Mesa tests and settings: "Checking it", "Settings" and "When something is off" in
  [Vividus-Mesa.guide](https://github.com/orgin/vividus-mesa/blob/main/mesa/release/Vividus-Mesa.guide).
