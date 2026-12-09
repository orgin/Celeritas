# Plan: guest audio played by the host (an AHI driver for Celeritas)

Status: **shelved (2026-12-09).** Phase 1, the upper bound, was measured.
It is too small to justify the work for CPU alone (below). Nothing was
built except one thing that shipped on its own: QEMU's macOS audio
backend (`audio/coreaudio.m`), which the trim had dropped, is restored.

When to pick it up again:
- as part of the long-term goal that Celeritas replaces all
  hardware-specific emulation with host-backed devices (the ES1370 would
  be one of them);
- or when low, steady audio latency becomes a goal of its own. Latency
  has not been measured yet; measure it first (step 0 below).

## 1. What was measured (phase 1)

Setup:
- Celeritas main 1299e0a in a Linux VM, with virtio-gpu-gl and
  celeritas-accel/fs.
- `-device ES1370` fed to `-audiodev pa`.
- AmigaOS 4.1 FE with AHI 6.6 and sb128.audio, mode "HiFi 16 bit
  stereo++" at 44.1 kHz on every unit.

Method:
- CPU time per QEMU thread, from /proc, over each run.
- A perf profile of the whole QEMU process. The guest's translated code
  was mapped to AmigaOS modules through the guest's own debug symbol
  lookup.

% = percent of one guest CPU (the vCPU thread's wall time):

| Workload | Guest CPU, sound via AHI | Same without AHI | Whole AHI path | (a) ahi.device mixing | (b) sb128.audio + emulated card | (c) host: QEMU audio + sound server |
|---|---|---|---|---|---|---|
| idle | 4.7-5.3% | - | - | - | - | - |
| mpg123 (SDL to AHI), 42 s of MP3 | 12.9 / 13.5% | 12.1% (SDL "dummy" driver) | ~1.1 points | 0.55% | 0.11% + ~0 | +0.5% of a host core |
| SoundPlayer, 42 s WAV 44.1 kHz stereo | 6.6% | 5.3% (idle) | 1.3 points (includes the player and datatype) | 0.42% | 0.10% + ~0 | +0.8% of a host core |
| a game (SDL, own mixer) playing music and effects (49% busy) | 48.8% | 50.2% (frame-bound: spends the time on drawing) | ~0.8 points (profile) | 0.36% | 0.09% + ~0; kernel ~0.3% | +0.5% of a host core |

- The emulated card's MMIO, interrupt and DMA cost is close to zero on
  the vCPU. On the host it is a few samples.
- Programs that mix in their own code keep that cost whatever the driver
  does. In the game that mixing is about 2% of a guest CPU (its mixer and
  SDL's audio streams).
- On stock QEMU every Disable/Enable pair taken by the audio interrupt
  code was a slow system call. Celeritas' fast system calls already
  removed that cost, which is likely where earlier, larger estimates came
  from.

Bounds:
- **Basic driver** (guest mixes, host plays; removes (b)): 0.1-0.2% of
  guest CPU, below the measurement noise.
- **Host mixing** (also removes (a)): 0.5-0.8% of guest CPU.
- **All audio after the program** (AHI + driver + card): at most 1.3%.
- (c) runs on the host in either case: the driver would use the same
  QEMU audio backend.

**Conclusion:** not worth building for CPU. It belongs to the
hardware-replacement goal, or to latency.

## 2. Basic driver design (guest mixes, host plays)

### Device: celeritas-accel, next version, `CA_CAP_AUDIO`

- **Request register** (served under the big lock, like the clipboard):
  `CA_REG_AUDIO` W takes the guest address of a request with these ops:
  - OPEN: ring buffer address and size, rate, channels, format (s16 or
    s32, big-endian), period bytes.
  - START and STOP.
  - CLOSE.

  At OPEN the device translates the ring once to guest physical memory.
  The ring must be one physically contiguous, locked block (AVT_Contiguous
  + AVT_Lock), as for the 2D regions.
- **Positions:**
  - `CA_REG_AUWPOS` W: bytes written, a running counter.
  - `CA_REG_AURPOS` R: bytes the host has taken.
  - `CA_REG_AUSTAT` R: pending bits (period done, underrun); reading it
    clears them.
- **Interrupt:** the device gets a PCI INTx pin. It raises the interrupt
  whenever the host has taken at least one period since the last one.
  The guest's handler is a shared interrupt server: AUSTAT 0 means "not
  mine".
- **Host side:**
  - one `SWVoiceOut` (`audio_be_open_out`) on the device's `audiodev`
    property, with `big_endian = true`, so QEMU's mixing engine does the
    byte order on every host;
  - the voice callback copies what the ring has (`pci_dma_read`), up to
    the free space it is offered;
  - an empty ring counts as an underrun; the backend plays silence and
    the read position stops, so the guest can never be overtaken.
- **Rates:** AHI mixes at the rate the user chose. The backend takes it
  as is (`out.fixed-settings=off`) or QEMU resamples.
- **Backends:** QEMU's own, nothing new: PipeWire, PulseAudio or ALSA on
  Linux; dsound on Windows; CoreAudio on macOS (restored, see Status).
  Plain C only, the same on x86-64 and ARM64.
- **Switch:** `CELERITAS_AUDIO=0` turns it off, as `CELERITAS_CLIPBOARD`
  does. CAPS then lacks the bit and the driver does not start.
- **Snapshots:** after a load the voice is closed and the guest's next
  START opens it again.

### Guest: `DEVS:AHI/celeritas.audio` + `DEVS:AudioModes/CELERITAS`

- **Library:** an AmigaOS 4 library with the `main` interface
  (`AHIsubIFace`).
- **Modes:** "Celeritas: 16 bit stereo++" and "Celeritas: HiFi 16 bit
  stereo++". Mode ID high word: one not taken in AHI's registry
  (`Drivers/MODE_ID.md`), e.g. 0x00CE. Rates: the common ones from
  5512 Hz to 96 kHz.
- **AllocAudio:** returns AHISF_MIXING | AHISF_TIMING | AHISF_KNOWSTEREO
  | AHISF_KNOWHIFI. It fails cleanly (AHISF_ERROR) when the device or
  `CA_CAP_AUDIO` is missing.
- **Playback:** a slave process, woken by the interrupt's signal, loops
  while the ring has room for a period:
  1. PreTimer;
  2. PlayerFunc;
  3. MixerFunc into the ring (HiFi: the upper 16 bits, as sb128.audio
     does);
  4. PostTimer;
  5. write the new position.

  At start the ring is filled with three to four periods (~60-80 ms). It
  is sized from ahiac_MaxBuffSamples, so Update() can change the period.
- **Stock QEMU:** AllocAudio fails cleanly, as above. Better: when the
  device is missing, the driver forwards every AHIsub call to a fallback
  driver (default `sb128.audio`, set in an ENV variable). A user who chose
  a Celeritas mode then still hears sound on stock QEMU with the ES1370.
  Check first that sb128.audio ignores the foreign mode ID (it reads only
  the card number from AHIDB_AudioID).
- **Package:** ships in Celeritas.lha through CelInstall. Every binary
  carries a legal $VER.
- **Reference:** AHI's open-source "Void" driver (slave loop) and "SB128"
  driver (pre/post timer, HiFi handling), in the AROS tree under
  `workbench/devs/AHI/Drivers`. AHI drivers may use any licence
  (COPYING.DRIVERS).

### Tests (when built)

- Bit-exact output: capture with `-audiodev wav` and compare with the
  samples AHI mixed (a test tone and a file), at every offered rate and
  format.
- Two programs at once (AHI's own mixing).
- Sound correct in a game with its own mixer.
- Stock-QEMU fallback.
- Underrun/latency soak (night only).
- Guest CPU on the phase-1 workloads.

### Effort

About 4-6 days:
- device block + interrupt: 1-1.5 days;
- AHI driver + mode file: 1.5-2 days;
- fallback forwarding: 0.5-1 day;
- tests, docs, package: 1-1.5 days.

## 3. Host mixing (follow-up of the basic driver)

AHI lets a driver do the mixing itself ("hardware mixing": no
AHISF_MIXING, the driver implements SetVol/SetFreq/SetSound/LoadSound).
Sounds would be loaded into host memory, and the host would mix each
channel's position, volume, pan and rate, and call back for sound
changes (SoundFunc) and player ticks.

- **Bound:** 0.5-0.8% of guest CPU (removes ahi.device's mixing too).
- **Risks:**
  - AHI's exact mixing (volume tables, HiFi rounding, anti-click, echo
    and other DSP effects) must be matched, or output differs;
  - SoundFunc/PlayerFunc timing must stay per buffer;
  - the guest still runs PlayerFunc and SoundFunc.
- **Effort:** about 6-9 days on top of the basic driver; bit-exact
  matching against ahi.device's mixer is most of it.
- Programs that mix in their own code (SDL-based ones such as the game above or
  mpg123) gain nothing from it: they hand AHI one already-mixed stream.

## 4. Step 0 when picked up

Measure what the CPU table does not show:
- the ES1370 path's latency and jitter (a click recorded on the host
  side through the wav backend, against the time it was triggered in the
  guest);
- underruns under load (a game + a busy guest).

If those are fine too, keep the work tied to the hardware-replacement
goal.
