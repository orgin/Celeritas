#!/usr/bin/env python3
"""make_mp3.py OUT.mp3: the cpubench MP3, made from a synthetic signal (so it
can be passed to anyone): 251 s of stereo 44.1 kHz chords, a bass line,
noise drums and a little hiss (fixed seed), encoded with LAME as 256 kbit/s
CBR joint stereo, the format of a typical music file.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import array, math, os, random, subprocess, sys, tempfile, wave

RATE = 44100
SECS = 251
BPM = 124


def main(out):
    rnd = random.Random(1985)
    n = RATE * SECS
    left = array.array("h", bytes(2 * n))
    right = array.array("h", bytes(2 * n))
    beat = 60.0 / BPM
    roots = [57, 53, 60, 55, 57, 50, 52, 55]  # MIDI notes, one chord per bar
    two_pi = 2 * math.pi
    hiss = 0.0
    for i in range(n):
        t = i / RATE
        bar = int(t / (4 * beat))
        root = roots[bar % len(roots)]
        f0 = 440.0 * 2 ** ((root - 69) / 12)
        # chord: root, third, fifth with a few harmonics, slow stereo drift
        s_l = s_r = 0.0
        for k, iv in enumerate((0, 4 if bar % 3 else 3, 7)):
            f = f0 * 2 ** (iv / 12)
            ph = two_pi * f * t
            v = math.sin(ph) + 0.35 * math.sin(2 * ph) + 0.15 * math.sin(3 * ph)
            pan = 0.5 + 0.4 * math.sin(0.11 * t + k * 2.1)
            s_l += v * (1 - pan)
            s_r += v * pan
        # bass on the beat
        bt = t % beat
        bass = math.sin(two_pi * f0 / 2 * t) * math.exp(-3 * bt)
        # drums: noise bursts on beats 2 and 4, a kick on every beat
        drum = 0.0
        if int(t / beat) % 2 == 1 and bt < 0.12:
            drum = (rnd.random() * 2 - 1) * math.exp(-30 * bt)
        kick = math.sin(two_pi * (60 + 80 * math.exp(-40 * bt)) * bt) * math.exp(-12 * bt)
        hiss = 0.97 * hiss + 0.03 * (rnd.random() * 2 - 1)
        l = 0.12 * s_l + 0.25 * bass + 0.3 * drum + 0.35 * kick + 0.2 * hiss
        r = 0.12 * s_r + 0.25 * bass + 0.3 * drum + 0.35 * kick - 0.2 * hiss
        left[i] = max(-32767, min(32767, int(l * 22000)))
        right[i] = max(-32767, min(32767, int(r * 22000)))
    inter = array.array("h", bytes(4 * n))
    inter[0::2] = left
    inter[1::2] = right
    if sys.byteorder == "big":
        inter.byteswap()
    with tempfile.TemporaryDirectory() as d:
        wav = os.path.join(d, "cpubench.wav")
        with wave.open(wav, "wb") as w:
            w.setnchannels(2)
            w.setsampwidth(2)
            w.setframerate(RATE)
            w.writeframes(inter.tobytes())
        subprocess.run(["lame", "--quiet", "-b", "256", "--cbr", "-m", "j", "--noreplaygain",
                        wav, out], check=True)


if __name__ == "__main__":
    main(sys.argv[1])
