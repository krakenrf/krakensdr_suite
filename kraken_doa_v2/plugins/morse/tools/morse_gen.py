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

PicCon-style FM fox controllers (a controller keying a handheld FM radio):
--piccon ORDER, ORDER = comma-separated parts "id" and "tune", e.g.
"tune,id" (the controllers' default: a tune, then the ID once), "id,tune,id",
"id,tune", "id". Each transmission: carrier up, --lead s of bare carrier
(default here 0.36), the parts - the ID once (--text at --wpm, the tone
--tone at --tone-dev Hz deviation, default --dev), 0.75 s pause after an ID
that is followed by another part, the tune (30 notes of 0.5 s, 680 - 3080
Hz at 350 - 1840 Hz deviation, some notes a weak two-tone buzz) then
--tune-gap s (default 0.45) -, 0.7 s of carrier after the last part, carrier down. --ctcss HZ adds a
continuous sub-tone at --ctcss-dev Hz deviation under every on-air period
(also for --mode fm / fm-keyed). --wpm-each 20,9,3 gives each transmission
its own speed (the list repeated). Transmissions: --cycles N of them, --off s
apart (carrier down), the first at --at (default 0.6 s); or one every
--period s from --phase. --seconds defaults to the end of the last
transmission + --off. The sidecar lists each transmission ("bursts") and
each ID's span ("ids").

  morse_gen.py fox.cf32 --piccon tune,id --text K1ABC --wpm 21 --tone 800
       --tone-dev 850 --ctcss 162.2 --ctcss-dev 300 --cycles 4 --off 12
       --rate 24000 --offset -70 --cn0 50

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

# a PicCon-style tune as measured on the air: (Hz, deviation Hz) per 0.5 s
# note; 0 = a rest; a negative Hz = a weak two-tone buzz (f and 5/3 f)
TUNE = [(-1360, 350), (-1320, 350), (1020, 970), (-960, 380), (0, 0), (740, 665), (-960, 380), (680, 700),
        (0, 0), (-1000, 370), (3080, 1260), (2140, 1840), (-900, 360), (1140, 460), (1140, 460), (2320, 1740),
        (0, 0), (800, 770), (1460, 560), (1340, 510), (920, 920), (-640, 600), (1460, 1540), (0, 0),
        (-900, 350), (900, 930), (1140, 460), (-1260, 350), (3080, 1260), (-960, 390)]
TUNE_NOTE_S = 0.5


def piccon(a, rng):
    """PicCon-style FM fox transmissions (see the docstring): writes the file"""
    rate = a.rate
    parts = [p.strip() for p in a.piccon.split(',') if p.strip()]
    for p in parts:
        if p not in ('id', 'tune'):
            raise SystemExit('--piccon: parts are "id" and "tune"')
    text = a.text or 'K1ABC'
    # --wpm-each: each transmission its own speed (a controller set anew
    # between transmissions), the list repeated
    speeds = [float(w) for w in a.wpm_each.split(',') if w.strip()] if a.wpm_each else [a.wpm]
    def units(wpm):
        cu = 1.2 / wpm
        if a.farnsworth and a.farnsworth < wpm:
            cu = (60 * wpm - 37.2 * a.farnsworth) / (a.farnsworth * wpm) / 19
        return 1.2 / wpm, cu
    tdev = a.tone_dev if a.tone_dev is not None else a.dev
    lead = a.lead if a.lead_set else 0.36
    # one transmission: [(seconds, kind, f, dev)] kind: 'c' carrier, 'k' ID key on, 'n' note
    def burst(wpm):
        unit, cunit = units(wpm)
        s = [(lead, 'c', 0, 0)]
        ids = []
        for i, p in enumerate(parts):
            last = i == len(parts) - 1
            if p == 'id':
                t0 = sum(x[0] for x in s)
                runs = key_runs(text, unit, cunit, a.word_gap, rng, a.jitter)[:-1]   # no trailing word gap
                for on, ln in runs:
                    s.append((ln, 'k' if on else 'c', a.tone, tdev))
                ids.append((t0, sum(x[0] for x in s)))
                if not last:
                    s.append((0.75, 'c', 0, 0))
            else:
                for f, d in TUNE:
                    s.append((TUNE_NOTE_S, 'n', f, d))
                s.append((a.tune_gap, 'c', 0, 0))
        s.append((0.7, 'c', 0, 0))
        return s, ids
    # the transmissions' start times
    # every --period s from --phase (until --seconds, at most --cycles), else
    # --cycles of them back to back, --off s apart, from --at
    starts = []
    if a.period > 0:
        if not a.seconds and not a.cycles_set:
            raise SystemExit('--piccon --period needs --seconds or --cycles')
        t = a.phase
        while t < (a.seconds or 1e9) and len(starts) < (a.cycles if a.cycles_set else 10 ** 6):
            starts.append(t)
            t += a.period
    else:
        starts.append(a.at if a.at_set else 0.6)
    bursts, idspans, plans = [], [], []
    t = starts[0]
    k = 0
    while True:
        s, ids = burst(speeds[k % len(speeds)])
        dur = sum(x[0] for x in s)
        plans.append((t, s))
        bursts.append((t, t + dur))
        idspans += [(t + i0, t + i1) for i0, i1 in ids]
        k += 1
        if a.period > 0:
            if k >= len(starts):
                break
            t = starts[k]
        else:
            if k >= max(1, a.cycles):
                break
            t = t + dur + a.off
    seconds = a.seconds if a.seconds else bursts[-1][1] + a.off
    n = int(round(seconds * rate))
    tt = np.arange(n) / rate
    dev = np.zeros(n)       # instantaneous frequency deviation, Hz
    key = np.zeros(n)
    on_air = np.zeros(n)
    for (t0, s) in plans:
        pos = t0
        for ln, kind, f, d in s:
            i0, i1 = int(round(pos * rate)), min(n, int(round((pos + ln) * rate)))
            pos += ln
            if i1 <= i0:
                continue
            on_air[i0:i1] = 1
            if kind == 'k':
                key[i0:i1] = 1
            elif kind == 'n' and f > 0:
                dev[i0:i1] += d * np.sin(2 * np.pi * f * tt[i0:i1])
            elif kind == 'n' and f < 0:
                g = -f
                dev[i0:i1] += d * (0.6 * np.sin(2 * np.pi * g * tt[i0:i1]) + 0.4 * np.sin(2 * np.pi * g * 5 / 3 * tt[i0:i1]))
    if a.rise > 0:
        m = max(1, int(a.rise * 1e-3 * rate))
        w = np.hanning(2 * m + 1)
        w /= w.sum()
        key = np.convolve(key, w, mode='same')
        on_air = np.convolve(on_air, w, mode='same')
    dev += tdev * key * np.sin(2 * np.pi * a.tone * tt + rng.uniform(0, 2 * np.pi))
    if a.ctcss > 0:
        dev += a.ctcss_dev * np.sin(2 * np.pi * a.ctcss * tt + rng.uniform(0, 2 * np.pi)) * (on_air > 0)
    f_c = a.offset + a.drift / 60.0 * tt
    ph = 2 * np.pi * np.cumsum(f_c + dev) / rate + rng.uniform(0, 2 * np.pi)
    x = (10 ** (a.level / 20)) * on_air * np.exp(1j * ph)
    if a.cn0 is not None:
        n0 = 10 ** (-a.cn0 / 10) * rate
        x = x + np.sqrt(n0 / 2) * (rng.normal(size=n) + 1j * rng.normal(size=n))
    x.astype(np.complex64).tofile(a.out)
    side = a.out.rsplit('.', 1)[0] + '.json'
    info = {'text': text, 'wpm': a.wpm, 'farnsworth': a.farnsworth, 'mode': 'fm', 'piccon': ','.join(parts),
            'wpm_each': [speeds[i % len(speeds)] for i in range(len(bursts))],
            'tone_hz': a.tone, 'tone_dev_hz': tdev, 'ctcss_hz': a.ctcss, 'ctcss_dev_hz': a.ctcss_dev,
            'offset_hz': a.offset, 'jitter': a.jitter,
            'bursts': [[round(s, 3), round(e, 3)] for (s, e) in bursts],
            'ids': [[round(s, 3), round(e, 3)] for (s, e) in idspans],
            'on_air': [[round(s, 3), round(e, 3)] for (s, e) in bursts]}
    with open(side, 'w') as fp:
        json.dump({'rate': rate, 'rf_hz': a.rf, 'seconds': seconds, 'signal': info}, fp, indent=1)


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
    p.add_argument('--seconds', type=float, default=None)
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
    p.add_argument('--piccon', default='', help='PicCon-style FM fox: parts "id" / "tune", e.g. tune,id')
    p.add_argument('--tone-dev', type=float, default=None, help='the ID tone\'s deviation, Hz (default --dev)')
    p.add_argument('--ctcss', type=float, default=0, help='CTCSS sub-tone, Hz (FM)')
    p.add_argument('--ctcss-dev', type=float, default=300, help='its deviation, Hz')
    p.add_argument('--cycles', type=int, default=1, help='--piccon: transmissions')
    p.add_argument('--wpm-each', default='', help='--piccon: each transmission its speed, e.g. 20,9,3 (repeated)')
    p.add_argument('--off', type=float, default=6.0, help='--piccon: carrier down between them, s')
    p.add_argument('--tune-gap', type=float, default=0.45, help='--piccon: carrier after the tune, s')
    a = p.parse_args()
    argv = ' '.join(__import__('sys').argv[1:])
    a.lead_set = '--lead' in argv
    a.at_set = '--at' in argv.split()
    a.cycles_set = '--cycles' in argv

    rng = np.random.default_rng(a.seed)
    if a.piccon:
        piccon(a, rng)
        return
    if a.seconds is None:
        a.seconds = 20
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
        if a.ctcss > 0:
            ph = ph + 2 * np.pi * a.ctcss_dev * np.cumsum(np.sin(2 * np.pi * a.ctcss * t) * (on_air > 0.5)) / rate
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
