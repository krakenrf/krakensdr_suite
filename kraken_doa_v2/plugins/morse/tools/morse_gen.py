#!/usr/bin/env python3
"""Morse code (CW / MCW) test transmissions for the morse plugin: ARDF fox
transmitters, beacons, hand-keyed text. One transmitter per file, as on the
air.

Emissions (ITU designations):
  cw        A1A: the carrier keyed on and off (ARDF 80 m; CW beacons)
  am        A2A: a continuous carrier, the AF tone keyed (AM, --depth)
  am-keyed  A2A: the carrier keyed, modulated by the AF tone while on
            (IARU ARDF rules T2.8: "keyed carrier modulated by AF tone or
            continuous carrier modulated by keyed AF tone", depth 70 - 80 %)
  fm        F2A: an FM carrier, the AF tone keyed (--dev peak deviation) -
            the "MCW" ID of FM transmitters
  fm-keyed  F2A with the carrier keyed as well

Timing (PARIS): dot 1 unit, dash 3, gap inside a letter 1, between letters
3, between words 7; unit = 1.2 / WPM s. --farnsworth WPM stretches the
letter and word gaps for that overall speed. --jitter keys like a hand (each
element's length * (1 + N(0, jitter))). --rise shapes the key edges (raised
cosine, ms).

The text is sent repeatedly, words --word-gap units apart, throughout each
on-air period - or --once, after --lead s of bare carrier (a repeater's ID at
the end of an over: the carrier stays up around it). On-air periods: --at / --dur (one), or a cycle --slot S
--period P --phase F (on from F to F + S in every P s, the IARU ARDF cycles).
--ardf classic|sprint --fox N fills in the IARU code and cycle:
  classic: MOE MOI MOS MOH MO5 (fox 1 - 5) one minute each of a 5-minute
           cycle; fox 0 = the finish beacon "MO", continuous
  sprint:  the same codes 12 s each of a 1-minute cycle; fox 0 = "MO",
           fox 6 = the spectator control "S", both continuous
(IARU Region 1 ARDF Rules Part B 2025, 28.2, S6.3, S6.4, T2.6, T2.8.)
--slot / --period override the cycle (a short test loop).

  morse_gen.py OUT.cf32 [--rate 32000] [--seconds S] [--offset HZ] [--rf HZ]
       [--text "MOE"] [--wpm 10] [--farnsworth WPM] [--word-gap 7]
       [--mode cw|am|am-keyed|fm|fm-keyed] [--tone 1000] [--depth 0.75]
       [--dev 3000] [--rise 5] [--jitter 0] [--drift HZ_PER_MIN] [--once] [--lead S]
       [--at S] [--dur S] [--slot S --period P --phase F]
       [--ardf classic|sprint --fox N] [--level DB] [--cn0 DBHZ] [--seed N]

--offset: the carrier in Hz from the file's 0 Hz. --level: carrier amplitude
in dB (0 = 1.0). --cn0: adds white noise for this carrier-to-noise density
(dBHz) - leave it out for uca_scene.py, which adds its own.

Output: OUT.cf32 (complex float32) + OUT.json (rate, rf_hz, the parameters
and the on-air periods). Several transmitters at their own bearings:
plugins/sdk/tools/uca_scene.py.
"""
import argparse
import json

import numpy as np

MORSE = {'A': '.-', 'B': '-...', 'C': '-.-.', 'D': '-..', 'E': '.', 'F': '..-.', 'G': '--.', 'H': '....',
         'I': '..', 'J': '.---', 'K': '-.-', 'L': '.-..', 'M': '--', 'N': '-.', 'O': '---', 'P': '.--.',
         'Q': '--.-', 'R': '.-.', 'S': '...', 'T': '-', 'U': '..-', 'V': '...-', 'W': '.--', 'X': '-..-',
         'Y': '-.--', 'Z': '--..', '0': '-----', '1': '.----', '2': '..---', '3': '...--', '4': '....-',
         '5': '.....', '6': '-....', '7': '--...', '8': '---..', '9': '----.', '/': '-..-.', '?': '..--..',
         '.': '.-.-.-', ',': '--..--', '=': '-...-', '+': '.-.-.'}

ARDF_CODES = {0: 'MO', 1: 'MOE', 2: 'MOI', 3: 'MOS', 4: 'MOH', 5: 'MO5', 6: 'S'}


def key_runs(text, unit, cunit, word_gap, rng, jitter):
    """[(on, seconds)] of the text, ending with the word gap before the next repeat.
    unit: element length; cunit: the letter / word gap unit (Farnsworth)"""
    def j(x):
        return x * max(0.3, 1 + rng.normal(0, jitter)) if jitter else x
    out = []
    for wi, word in enumerate(text.upper().split()):
        if wi:
            out.append((False, j(word_gap * cunit)))
        for li, ch in enumerate(word):
            if li:
                out.append((False, j(3 * cunit)))
            for si, sym in enumerate(MORSE.get(ch, '')):
                if si:
                    out.append((False, j(unit)))
                out.append((True, j((1 if sym == '.' else 3) * unit)))
    out.append((False, j(word_gap * cunit)))
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('out')
    p.add_argument('--rate', type=float, default=32000)
    p.add_argument('--seconds', type=float, default=20)
    p.add_argument('--offset', type=float, default=0)
    p.add_argument('--rf', type=float, default=144.7e6)
    p.add_argument('--text', default='')
    p.add_argument('--wpm', type=float, default=10)
    p.add_argument('--farnsworth', type=float, default=0)
    p.add_argument('--word-gap', type=float, default=7)
    p.add_argument('--mode', default='am', choices=['cw', 'am', 'am-keyed', 'fm', 'fm-keyed'])
    p.add_argument('--tone', type=float, default=1000)
    p.add_argument('--depth', type=float, default=0.75)
    p.add_argument('--dev', type=float, default=3000)
    p.add_argument('--rise', type=float, default=5, help='key edge, ms (raised cosine)')
    p.add_argument('--jitter', type=float, default=0)
    p.add_argument('--once', action='store_true', help='the text once per on-air period (a repeater ID)')
    p.add_argument('--lead', type=float, default=0, help='s of carrier before the text in each on-air period')
    p.add_argument('--drift', type=float, default=0, help='carrier drift, Hz per minute')
    p.add_argument('--at', type=float, default=0)
    p.add_argument('--dur', type=float, default=0)
    p.add_argument('--slot', type=float, default=0)
    p.add_argument('--period', type=float, default=0)
    p.add_argument('--phase', type=float, default=0)
    p.add_argument('--ardf', default='', choices=['', 'classic', 'sprint'])
    p.add_argument('--fox', type=int, default=1)
    p.add_argument('--level', type=float, default=0)
    p.add_argument('--cn0', type=float, default=None)
    p.add_argument('--seed', type=int, default=1)
    a = p.parse_args()

    rng = np.random.default_rng(a.seed)
    rate = a.rate
    n = int(round(a.seconds * rate))
    t = np.arange(n) / rate

    text = a.text
    if a.ardf:
        text = text or ARDF_CODES[a.fox]
        if 1 <= a.fox <= 5 and not a.slot:
            a.slot, a.period = (60.0, 300.0) if a.ardf == 'classic' else (12.0, 60.0)
            a.phase = (a.fox - 1) * a.slot
        elif 1 <= a.fox <= 5:
            a.phase = (a.fox - 1) * a.slot
    if not text:
        text = 'MOE'

    # on-air periods
    periods = []
    if a.slot > 0 and a.period > 0:
        s = a.phase
        while s < a.seconds:
            periods.append((s, min(s + a.slot, a.seconds)))
            s += a.period
    else:
        end = a.at + a.dur if a.dur > 0 else a.seconds
        periods.append((a.at, min(end, a.seconds)))

    unit = 1.2 / a.wpm
    cunit = unit
    if a.farnsworth and a.farnsworth < a.wpm:
        # ARRL Farnsworth: the letters at --wpm, the gaps stretched for the overall speed
        ta = (60 * a.wpm - 37.2 * a.farnsworth) / (a.farnsworth * a.wpm)
        cunit = ta / 19
    key = np.zeros(n)
    for (s, e) in periods:
        pos = s + a.lead
        sent = False
        while pos < e and not (a.once and sent):
            sent = True
            for on, ln in key_runs(text, unit, cunit, a.word_gap, rng, a.jitter):
                i0, i1 = int(round(pos * rate)), int(round(min(pos + ln, e) * rate))
                if on and i1 > i0:
                    key[i0:i1] = 1
                pos += ln
                if pos >= e:
                    break
    # the key's edges shaped (raised cosine of --rise ms)
    if a.rise > 0:
        m = max(1, int(a.rise * 1e-3 * rate))
        w = np.hanning(2 * m + 1)
        w /= w.sum()
        key = np.convolve(key, w, mode='same')
    on_air = np.zeros(n)
    for (s, e) in periods:
        on_air[int(s * rate):int(e * rate)] = 1
    if a.rise > 0:
        on_air = np.convolve(on_air, w, mode='same')

    tone = np.cos(2 * np.pi * a.tone * t + rng.uniform(0, 2 * np.pi))
    if a.mode == 'cw':
        env, fm = key, None
    elif a.mode == 'am':
        env, fm = on_air * (1 + a.depth * key * tone), None
    elif a.mode == 'am-keyed':
        env, fm = key * (1 + a.depth * tone), None
    elif a.mode == 'fm':
        env, fm = on_air, key * tone
    else:
        env, fm = key, key * tone
    f_c = a.offset + a.drift / 60.0 * t
    ph = 2 * np.pi * np.cumsum(f_c) / rate + rng.uniform(0, 2 * np.pi)
    if fm is not None:
        ph = ph + 2 * np.pi * a.dev * np.cumsum(fm) / rate
    x = (10 ** (a.level / 20)) * env * np.exp(1j * ph)
    if a.cn0 is not None:
        n0 = 10 ** (-a.cn0 / 10) * rate
        x = x + np.sqrt(n0 / 2) * (rng.normal(size=n) + 1j * rng.normal(size=n))
    x.astype(np.complex64).tofile(a.out)
    side = a.out.rsplit('.', 1)[0] + '.json'
    info = {'text': text, 'wpm': a.wpm, 'farnsworth': a.farnsworth, 'mode': a.mode, 'tone_hz': a.tone,
            'depth': a.depth, 'dev_hz': a.dev, 'offset_hz': a.offset, 'jitter': a.jitter,
            'on_air': [[round(s, 3), round(e, 3)] for (s, e) in periods]}
    with open(side, 'w') as fp:
        json.dump({'rate': rate, 'rf_hz': a.rf, 'seconds': a.seconds, 'signal': info}, fp, indent=1)


if __name__ == '__main__':
    main()
