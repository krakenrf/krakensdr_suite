#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""heimdall on fake dongles (tests/rig): the operating modes, the hardware variants, dongles that lose
packets or stop, failed retunes, settings over a restart, manual calibration, the discrete scanner."""
import os
import sys
import time

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'rig'))
import rig  # noqa: E402

OUT, PORT, check = rig.suite()
QUICK_LAGS = '0,0.3,-0.4,0.6,-0.2'      # (below 0.75 samples no servo run is needed)
MHZ = 1000000
KERBEROS, STALE, SCAN, INDEPENDENT, GENERIC, SWEEP, MANUAL = 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000
EXE = None


def heimdall(name, slot, **kw):
    kw.setdefault('lag', QUICK_LAGS)
    return rig.Heimdall(EXE, os.path.join(OUT, name), PORT + 4 * slot, **kw)


def off(p, want, tol=20):
    """the channels whose header frequency is not the wanted one (float32: up to 64 Hz at 1 GHz)"""
    return [(c, a, b) for c, (a, b) in enumerate(zip(p.freq, want)) if abs(a - b) > tol]


def strongest(x):
    """the offset (Hz) of the strongest line in one channel's samples"""
    f = np.abs(np.fft.fft(x[:16384] * np.hanning(16384)))
    k = int(np.argmax(f))
    return (k - 16384 if k > 8192 else k) * rig.FS / 16384


# the sweep's hops: a carrier in each, hop h's 60 + 40 h kHz above the hop's centre
F0, STEP, HOPS = 200 * MHZ, 2 * MHZ, 11
SWEEP_SCENE = {'noise_dbfs': -45, 'signals': [dict(rig.EVERYWHERE, dbfs=-14)] + [
    {'type': 'cw', 'hz': F0 + h * STEP + 60000 + 40000 * h, 'dbfs': -15} for h in range(HOPS)]}


def modes():
    h = heimdall('modes', 0, scene=SWEEP_SCENE, garbage_ms=1).start()
    h.do('set_stability_delay', delay_ms=200)
    h.wait_calibrated(5)
    f = 210 * MHZ
    h.do('set_frequency', frequency=f)
    h.wait_calibrated(5)

    def enter(mode, flags):
        r = h.do('set_operating_mode', mode=mode)
        s = h.status()
        check('%s mode: the reply and the status' % mode, r['operating_mode'] == mode == s['operating_mode'], (r, s['operating_mode']))
        with h.data() as d:
            p = d.find(lambda p: p.flags == flags and p.noise == 0, 30, 'the flags %04x of %s mode' % (flags, mode))
        check('%s mode: 5 channels, the flags %04x' % (mode, flags), p.channels == 5, p.channels)

    def back(mode):
        h.do('set_operating_mode', mode='coherent')
        p = rig.aligned(h, 'coherent mode after %s: calibrated' % mode, check, 5, coherent=0.8)
        check('coherent mode after %s: every tuner back on one frequency' % mode, not off(p, [f] * 5), p.freq)

    # wideband scan: the tuners side by side
    enter('wideband', SCAN)
    h.do('set_wideband_edge_clip', edge_clip=0.8)
    r = h.do('set_wideband_frequencies', base_frequency=300 * MHZ)
    r = h.do('get_wideband_status')
    want = r['tuner_frequencies']
    gaps = {b - a for a, b in zip(want, want[1:])}
    check('wideband: the tuners stand 0.8 x 2.4 MHz apart around the frequency',
          all(abs(g - 1920000) < 3 for g in gaps) and abs(sum(want) / 5 - 300e6) < 3 and r['wideband_enabled'], r)
    with h.data() as d:
        p = d.find(lambda p: not off(p, want, 40), 30, 'the scan frequencies %s' % want)
    r = h.ask('set_num_elements', num_elements=4)
    check('wideband: no element-count change', r['status'] == 'error', r)
    h.do('set_frequency', frequency=f)
    back('wideband')

    # independent: each tuner its own frequency and gain
    enter('independent', INDEPENDENT)
    h.do('set_independent_tuner', channel=2, frequency=F0, gain=20.7)
    r = h.do('set_independent_tuner', channel=4, frequency=F0 + 3 * STEP)
    check('independent: the reply says what the tuner has', (r['channel'], r['frequency']) == (4, F0 + 3 * STEP), r)
    want = [f, f, F0, f, F0 + 3 * STEP]
    with h.data() as d:
        p = d.find(lambda p: not off(p, want), 30, 'the frequencies %s' % want)
        # (the other tuners go on: the packets around the retune hold samples from before it)
        p = d.find(lambda p: abs(strongest(p.iq[4]) - 180000) < 300, 5, 'the signal of the new frequency')
    check('independent: one tuner\'s gain is its own', [round(g, 1) for g in p.gain] == [49.6, 49.6, 20.7, 49.6, 49.6], p.gain)
    check('independent: the tuner really receives there', True)
    r = h.ask('set_independent_tuner', channel=5, frequency=F0)
    check('independent: tuner 5 of 5 refused', r['status'] == 'error', r)
    r = h.ask('set_independent_tuner', channel=1, frequency=10)
    check('independent: 10 Hz refused', r['status'] == 'error', r)
    h.do('set_gain', gain=49.6)
    h.do('set_frequency', frequency=f)
    with h.data() as d:
        d.find(lambda p: not off(p, [f] * 5) and abs(p.gain[2] - 49.6) < 0.05, 30, 'every tuner at 210 MHz')
    back('independent')

    # sweep: the tuners hop a range; a packet not flagged as retuning holds only what its header says
    h.do('set_sweep', first_center_hz=F0, step_hz=STEP, steps=HOPS, tuners=[0, 1, 3, 4], dwell_ms=10, settle_ms=5)
    enter('sweep', INDEPENDENT | SWEEP)
    seen, wrong, rounds = {}, [], set()
    with h.data() as d:
        first = d.packet().counter
        for _ in range(4000):
            p = d.packet()
            if p.counter < first + 3 and p.counter >= first and p.retuning:
                continue
            if p.retuning:
                continue
            rounds.add(p.group)
            for ch in (0, 1, 3, 4):
                hop = round((p.freq[ch] - F0) / STEP)
                if not 0 <= hop < HOPS or abs(p.freq[ch] - F0 - hop * STEP) > 40:
                    wrong.append((ch, p.freq[ch], 'no hop of the plan'))
                    continue
                if ch not in seen.setdefault(hop, set()) or len(wrong) < 3:
                    got = strongest(p.iq[ch])
                    if abs(got - 60000 - 40000 * hop) > 300:
                        wrong.append((ch, hop, got))
                seen[hop].add(ch)
            if abs(p.freq[2] - f) > 20:
                wrong.append((2, p.freq[2], 'a tuner that takes no part moved'))
            if len(seen) == HOPS and p.counter > first + 6:
                break
    check('sweep: every hop seen, in 3 rounds', len(seen) == HOPS and rounds == {0, 1, 2}, (sorted(seen), rounds))
    check('sweep: no unflagged packet holds another hop\'s or a settling tuner\'s samples', not wrong, wrong[:4])
    r = h.ask('set_frequency', frequency=f)
    check('sweep: set_frequency refused, with the frequency in effect', r['status'] == 'error' and r['frequency'] == f, r)
    r = h.ask('start_scanner')
    check('sweep: the scanner refused', r['status'] == 'error', r)
    n = best = 0
    with h.data() as d:             # (listening before it is asked for: a look is taken once)
        d.packet()
        r = h.do('set_sweep_look', round=1, packets=60)
        check('sweep: a look is taken', r['look'] == {'round': 1, 'packets': 60}, r)
        for _ in range(4000):
            p = d.packet()
            n = n + 1 if p.group == 1 and not p.retuning else 0
            best = max(best, n)
            if best >= 60:
                break
    check('sweep: the look holds its round for 60 packets', best >= 60, best)
    h.do('set_sweep', run=False)
    s = h.wait(lambda s: not s['sweep']['run'] and not s['sweep']['retuning'], 20, 'the sweep to pause')
    h.do('set_sweep', run=True)
    s0 = h.status()['sweep']['sweeps']
    h.wait(lambda s: s['sweep']['sweeps'] > s0 + 1, 30, 'the sweep to go on')
    back('sweep')

    # straight from one mode into the next
    for m, flags in (('wideband', SCAN), ('sweep', INDEPENDENT | SWEEP), ('independent', INDEPENDENT), ('wideband', SCAN)):
        enter(m, flags)
    back('a round through all of them')

    # the RTL-TCP tap: rtl_tcp's greeting, then one channel's samples
    h.do('set_rtl_tcp_channel', channel=1)
    import socket
    with socket.create_connection(('127.0.0.1', h.rtl_tcp), timeout=30) as t:
        fl = t.makefile('rb')
        head, body = fl.read(12), fl.read(65536)
    check('RTL-TCP: the greeting and samples', head[:4] == b'RTL0' and len(body) == 65536 and len(set(body)) > 8, head)
    h.stop()


def faults():
    """a dongle that loses packets, one that stops, one that doesn't take a retune or a gain"""
    h = heimdall('faults', 1).start()
    h.do('set_stability_delay', delay_ms=200)
    h.wait_calibrated(5)
    f = h.status()['settings']['center_freq']

    def pair(ch):
        with h.data() as d:
            for _ in range(8):
                p = d.packet()
        return rig.against_ref(p.iq)[ch][0]
    # one lost packet: that channel is 16384 samples off from now on. Nothing in the stream says so -
    # the check finds it (and the periodic one would)
    h.once(3, lose=1)
    h.until(lambda: pair(3) < 0.3, 30, 'the lost packet to show in the stream')
    h.do('check_calibration')
    h.wait(lambda s: s['recovering'], 60, 'heimdall to notice the lost packet')
    rig.aligned(h, 'a lost packet: found by Check Calibration, and recovered', check, 5)

    # lost packets, then a retune: its recalibration finds no peak on that channel and starts over
    h.once(2, lose=3)
    h.until(lambda: pair(2) < 0.3, 30, 'the lost packets to show in the stream')
    h.do('set_frequency', frequency=433920000)
    h.wait(lambda s: not rig.calibrated(s), 30, 'the recalibration to begin')
    rig.aligned(h, 'lost packets: a retune finds them too', check, 5)
    h.do('set_frequency', frequency=f)
    h.wait(lambda s: not rig.calibrated(s), 30, 'the recalibration to begin')
    h.wait_calibrated(5)

    # one tuner doesn't take a retune: every tuner stays where it was, and the reply says so
    h.once(4, fail_tunes=1)
    r = h.ask('set_frequency', frequency=500 * MHZ)
    check('a failed retune: an error with the frequency in effect', r['status'] == 'error' and r.get('frequency') == f, r)
    p = rig.aligned(h, 'a failed retune: calibrated again', check, 5)
    check('a failed retune: every channel on the old frequency', not off(p, [f] * 5) and h.status()['settings']['center_freq'] == f, p.freq)
    h.once(4, fail_gains=1)
    r = h.ask('set_gain', gain=20.7)
    check('a failed gain change: an error with the gain in effect', r['status'] == 'error' and r.get('gain') == 49.6, r)
    rig.aligned(h, 'a failed gain change: calibrated again', check, 5)

    # a dongle that delivers nothing for a moment. It comes back whole packets out of step, and heimdall may
    # need over two minutes (its recovery's limit) to pair the streams again: checked is that it notices, and
    # that nothing out of step goes out as calibrated meanwhile (but the few packets until its watchdog acts)
    before = h.status()['coherence_events']
    h.ctl(stall=[1])
    h.wait(lambda s: s['coherence_events'] > before, 60, 'heimdall to notice the silent dongle')
    h.ctl(stall=[])
    bad, end = [], time.time() + 10
    with h.data() as d:
        while time.time() < end:
            p = d.packet()
            got = rig.against_ref(p.iq)
            if p.state == 4 and not p.noise and any(c < 0.9 or abs(deg) > 5 for c, deg in got):
                bad.append(['%.2f / %.0f deg' % x for x in got])
    check('a dongle that stopped for a moment: noticed, and nothing out of step is called calibrated', len(bad) < 100, (len(bad), bad[:2]))
    check('after the silent dongle: 5 channels', p.channels == 5, p.channels)
    h.stop()


def silent():
    """a dongle that delivers nothing for a while, still silent while heimdall's recovery pairs the streams again"""
    h = heimdall('silent', 9).start()
    h.wait_calibrated(5)
    for dev, hold in ((1, 0.3), (3, 2), (4, 5)):
        before = h.status()['coherence_events']
        h.ctl(stall=[dev])
        h.wait(lambda s: s['coherence_events'] > before, 60, 'heimdall to notice the silent dongle')
        time.sleep(hold)
        h.ctl(stall=[])
        t0, why = time.time(), ''
        try:
            time.sleep(1)
            h.wait_calibrated(5, sec=45)
        except (AssertionError, rig.Died) as e:
            why = str(e)[:300]
        check('dongle %d silent for %.1f s after heimdall noticed: calibrated again within 45 s' % (dev, hold), not why, why)
        if why:
            break
        print('     dongle %d, %.1f s: calibrated after %.0f s' % (dev, hold, time.time() - t0), flush=True)
        rig.aligned(h, 'after dongle %d was silent' % dev, check, 5)
    h.stop()


def again(h, what):
    """calibrated within 45 s, and in step"""
    try:
        time.sleep(1)
        h.wait_calibrated(5, sec=45)
    except (AssertionError, rig.Died) as e:
        check(what + ': calibrated again within 45 s', False, str(e)[:300])
        return False
    rig.aligned(h, what, check, 5)
    return True


def left():
    """coherent mode left as the recovery starts, the silent dongle back in the other mode, coherent mode again"""
    h = heimdall('left', 10).start()
    h.do('set_stability_delay', delay_ms=200)
    h.wait_calibrated(5)
    for mode, dev, away in (('independent', 4, 1.5), ('wideband', 2, 1.5)):
        h.ctl(stall=[dev])
        h.wait(lambda s: s['recovering'], 60, 'heimdall to notice the silent dongle')
        h.do('set_operating_mode', mode=mode)
        time.sleep(away)
        h.ctl(stall=[])
        time.sleep(1.5)
        h.do('set_operating_mode', mode='coherent')
        if not again(h, 'dongle %d silent as coherent mode is left for %s' % (dev, mode)):
            break
    h.stop()


def slip():
    """a packet lost that nothing counts, right after a recalibration has paired the streams (a flush on a
    busy computer does the same): no correlation peak, and no servo pulls a whole packet in"""
    h = heimdall('slip', 11).start()
    h.wait_calibrated(5)
    for dev in (2, 0):
        n = h.log_text().count('servo engaged')
        h.do('reset_lag_compensation')
        h.until(lambda: h.log_text().count('servo engaged') >= n + 4, 20, 'the servos to start')
        h.once(dev, lose=1)
        if not again(h, 'a packet of dongle %d lost during the recalibration' % dev):
            break
    h.stop()


def generic():
    """dongles without a KrakenSDR's serials: independent receivers, and no GPIO is ever written"""
    h = heimdall('generic', 2, args=(), devices=2, serials='00000001,77771111').start()
    s = h.status()
    check('generic RTL-SDRs: 2 independent receivers', (s['generic_rtlsdr'], s['num_channels'], s['operating_mode']) ==
          (True, 2, 'independent'), (s['generic_rtlsdr'], s['num_channels'], s['operating_mode']))
    with h.data() as d:
        p = d.packet()
        check('generic: the flags 1800, 2 channels', (p.flags, p.channels) == (GENERIC | INDEPENDENT, 2), (hex(p.word), p.channels))
        h.do('set_independent_tuner', channel=1, frequency=200 * MHZ, gain=20.7)
        d.find(lambda p: abs(p.freq[1] - 200e6) < 20 and abs(p.gain[1] - 20.7) < 0.05 and abs(p.freq[0] - 200e6) > 1e6, 30, 'tuner 1 alone at 200 MHz')
    for name, kv in (('set_operating_mode', {'mode': 'coherent'}), ('check_calibration', {}), ('reset_lag_compensation', {}),
                     ('set_num_elements', {'num_elements': 3}), ('set_calibration_mode', {'mode': 'manual'}),
                     ('set_antenna_bias_tees', {'mask': 1})):
        r = h.ask(name, **kv)
        check('generic: %s refused' % name, r['status'] == 'error' and r.get('message'), r)
    for mode, flags in (('wideband', GENERIC | SCAN), ('sweep', GENERIC | INDEPENDENT | SWEEP), ('independent', GENERIC | INDEPENDENT)):
        h.do('set_operating_mode', mode=mode)
        with h.data() as d:
            d.find(lambda p: p.flags == flags, 30, 'the flags %04x of %s mode' % (flags, mode))
    h.do('set_wideband_mode', enable=True)
    h.do('set_wideband_mode', enable=False)
    check('generic: leaving the scan leads to independent mode', h.status()['operating_mode'] == 'independent', h.status()['operating_mode'])
    h.stop()
    check('generic: no GPIO write, ever', h.gpio() == [], h.gpio()[:5])

    h = heimdall('generic1', 3, args=(), devices=1, serials='00000001').start()
    with h.data() as d:
        p = d.packet()
    check('one generic RTL-SDR: one channel', (p.channels, p.flags) == (1, GENERIC | INDEPENDENT), (p.channels, hex(p.word)))
    r = h.ask('set_operating_mode', mode='wideband')
    check('one generic RTL-SDR: no wideband scan', r['status'] == 'error', r)
    h.do('set_operating_mode', mode='sweep')
    h.stop()
    check('one generic RTL-SDR: no GPIO write', h.gpio() == [], h.gpio()[:5])


def ext_noise():
    """--ext_noise: the noise source hangs on the CH0 bias tee (pin 1 of dongle 0), pin 0 stays off"""
    h = heimdall('ext_noise', 4, args=('-n', '5', '--ext_noise'), ns_gpio=1).start()
    rig.aligned(h, '--ext_noise: calibrates on the external source', check, 5)
    h.drift([0, 90, -45, 20, 170])      # (the start switches the source another way than every later calibration)
    rig.aligned(h, '--ext_noise: and again later', check, 5)
    r = h.do('set_antenna_bias_tees', mask=7)
    check('--ext_noise: CH0\'s bias tee is not the user\'s', r['antenna_bias_tee_mask'] == 6 and 'CH0' in r.get('message', ''), r)
    g = h.gpio()
    check('--ext_noise: the internal source is never on', not [x for x in g if x[1] == 0 and x[2] > 0], [x for x in g if x[1] == 0 and x[2] > 0])
    check('--ext_noise: dongle 0\'s pin 1 on for the calibration, off after it',
          (0, 1, 1) in g and [x for x in g if x[:2] == (0, 1)][-1][2] == 0 and not [x for x in g if x[0] and x[1] == 1 and x[2] > 0], g)
    h.stop()


def settings():
    """what the user set is there again after a restart"""
    h = heimdall('settings', 5, args=()).start()
    h.do('set_stability_delay', delay_ms=200)
    check('without -n: as many elements as KrakenSDR dongles', h.wait_calibrated()['num_channels'] == 5, h.status()['num_channels'])
    h.do('set_num_elements', num_elements=4)
    h.wait_calibrated(4)
    h.do('set_frequency', frequency=446006250)
    h.do('set_gain', gain=36.4)
    h.do('set_antenna_bias_tees', mask=2)
    h.do('set_station_identity', callsign='KT "1"', color='teal')
    h.do('set_sweep', first_center_hz=300 * MHZ, step_hz=STEP, steps=7, tuners=[1, 2], dwell_ms=20)
    h.do('set_operating_mode', mode='independent')
    h.do('set_independent_tuner', channel=3, frequency=150 * MHZ, gain=8.7)

    def conf():
        with open(h.conf) as f:
            return f.read()
    h.until(lambda: '150000000' in conf() and '446006250' in conf(), 60, 'the settings file to hold the tuning')
    # restart: only for a supervisor that starts it again
    check('stopped', h.stop() == 0, 'see ' + h.log)
    h.env['KRAKEN_RESTART_EXIT'] = '42'

    def same(what):
        s = h.status()
        got = (s['num_channels'], s['operating_mode'], s['settings']['center_freq'], s['settings']['gain'], s['antenna_bias_tee_mask'],
               s['station']['callsign'], s['station']['color'], s['sweep']['steps'], s['sweep']['tuners'], s['sweep']['dwell_ms'])
        want = (4, 'independent', 446006250, 36.4, 2, 'KT "1"', 'teal', 7, [1, 2], 20)
        check('%s: every setting is back' % what, got == want, (got, want))
        with h.data() as d:
            p = d.find(lambda p: p.freq[3] > 0, 30, 'tuner 3')
        check('%s: the tuners\' own frequencies and gains too' % what,
              not off(p, [446006250] * 3 + [150 * MHZ], 40) and abs(p.gain[3] - 8.7) < 0.05 and abs(p.gain[0] - 36.4) < 0.05, (p.freq, p.gain))
    h.start()
    same('after a stop')
    h.do('set_operating_mode', mode='coherent')
    rig.aligned(h, 'after a stop: coherent mode calibrates', check, 4)
    h.do('set_calibration_mode', mode='manual')
    h.do('set_operating_mode', mode='independent')
    h.do('set_independent_tuner', channel=3, frequency=150 * MHZ, gain=8.7)
    h.until(lambda: '150000000' in conf(), 60, 'the settings file to hold the tuning')
    r = h.do('restart')
    code = h.proc.p.wait(60)
    check('restart: ends with the supervisor\'s code', code == 42 and r['message'] == 'restarting', (code, r))
    h.stop()
    h.start()
    same('after a restart')
    check('manual calibration mode is not kept', h.status()['calibration_mode'] == 'auto', h.status()['calibration_mode'])
    h.stop()


def manual():
    """manual calibration mode: nothing by itself, each step on request (kraken_doa's Calibration lab)"""
    want = [0, 90, -45, 20, 170]
    h = heimdall('manual', 6, phase_spread=0).start()
    h.ctl(phase_deg=want)
    h.do('set_stability_delay', delay_ms=200)
    h.wait_calibrated(5)
    h.do('set_calibration_mode', mode='manual')

    def packet(flags, noise=0):
        with h.data() as d:
            d.find(lambda p: p.flags == flags and p.noise == noise, 60, 'flags %04x, noise %d' % (flags, noise))
            for _ in range(8):      # (past the packets of before)
                p = d.packet()
        return p

    def phases(p):
        return [deg for _, deg in rig.against_ref(p.iq)]

    def run_step(name):
        h.do('calibration_step', step=name)
        # (the step ends a moment before its noise source is off)
        return h.wait(lambda s: s['manual_calibration']['step'] == 'none' and s['noise_source'] is False, 120, 'the %s step' % name)

    def step(name):
        s = run_step(name)
        if 'more than a packet apart' in s['manual_calibration']['last']['message'] and 'a channel may slip by a packet' in h.log_text():
            # a PC too busy for heimdall to flush between two USB packets, which it said: it asks for the full step then
            run_step('full')
            s = run_step(name)
        check('manual: the %s step' % name, s['manual_calibration']['last']['result'] == 'done', s['manual_calibration'])
        return s
    got = phases(packet(MANUAL))
    check('manual mode keeps the calibration it finds', all(abs(x) < 1 for x in got), got)
    h.do('clear_calibration')
    got = phases(packet(MANUAL))
    check('Clear: the raw phases of the dongles', all(abs(rig.angdiff(a, b)) < 2 for a, b in zip(got, want)), got)
    s = h.do('get_status')
    check('Clear: not calibrated', s['calibration_state'] == 'uncalibrated' and not s['manual_calibration']['stages']['phase'],
          (s['calibration_state'], s['manual_calibration']))
    h.do('apply_calibration')
    got = phases(packet(MANUAL))
    check('Apply: in phase again, without measuring', all(abs(x) < 1 for x in got), got)
    h.do('set_noise_source', enable=True)
    p = packet(MANUAL, 1)
    check('the noise source by hand', p.noise == 1, p.noise)
    r = h.do('shift_lags', samples=[0, 12.25, -7.5, 30, -3.3], ppm=200)
    s = h.wait(lambda s: not s['lag_shift']['active'], 60, 'the lag shift to end')
    check('shift_lags: done', s['lag_shift']['state'] == 'done', s['lag_shift'])
    s = h.wait(lambda s: s['channel_lag'] and None not in s['channel_lag'] and abs(s['channel_lag'][3] - 30) < 1, 60, 'the measured lags')
    check('shift_lags: heimdall measures the lags it made', all(abs(a - b) < 0.7 for a, b in zip(s['channel_lag'], [0, 12.25, -7.5, 30, -3.3])),
          s['channel_lag'])
    c = [c for c, _ in rig.against_ref(packet(MANUAL | STALE, 1).iq)]
    check('shift_lags: the stream really is out of step, and marked stale', all(x < 0.3 for x in c[1:]), c)
    h.do('set_noise_source', enable=False)
    step('lag')
    step('phase')
    h.wait(lambda s: s['calibration_state'] == 'calibrated', 30, 'calibrated')
    p = packet(MANUAL)
    got = rig.against_ref(p.iq)
    check('sample sync + phase: aligned', all(c > 0.95 and abs(d) < 1 for c, d in got), got)
    h.do('set_frequency', frequency=446 * MHZ)
    p = packet(MANUAL | STALE)
    s = h.status()
    check('a retune: stale, and no recalibration by itself', s['calibration_state'] == 'stale' and s['noise_source'] is False and not s['cooldown_active'],
          (s['calibration_state'], s['noise_source']))
    h.do('set_calibration_mode', mode='auto')
    h.wait(lambda s: s['recovering'] or s['noise_source'], 30, 'the automatic calibration')
    rig.aligned(h, 'back to automatic: calibrates by itself', check, 5)
    h.stop()


def scanner():
    """the discrete scanner: hops flagged and counted, and a calibration after it"""
    h = heimdall('scanner', 7).start()
    h.do('set_stability_delay', delay_ms=200)
    h.wait_calibrated(5)
    fs = [100 * MHZ, 150 * MHZ, 433 * MHZ]
    h.do('configure_scanner', frequency_groups=fs, dwell_time_ms=500)
    seen, wrong, counters = set(), [], []
    with h.data() as d:
        d.find(lambda p: not p.noise, 60, 'the calibration\'s last noise packets to pass')
        h.do('start_scanner')
        d.find(lambda p: p.retuning, 30, 'the first hop')
        for _ in range(2000):
            p = d.packet()
            if p.noise:
                wrong.append('noise source on')
            if p.retuning:
                continue
            if off(p, [fs[p.group]] * 5, 40):
                wrong.append((p.group, p.freq))
            if not counters or counters[-1] != p.counter:
                counters.append(p.counter)
            seen.add(p.group)
            if len(counters) > 4:
                break
    check('scanner: every frequency, the group and the frequency agree', seen == {0, 1, 2} and not wrong, (seen, wrong[:3]))
    check('scanner: the counter goes up by one a hop', all(b - a == 1 for a, b in zip(counters, counters[1:])), counters)
    r = h.ask('set_operating_mode', mode='independent')
    check('scanner: no other mode while it runs', r['status'] == 'error', r)
    h.do('stop_scanner')
    h.wait(lambda s: not rig.calibrated(s), 30, 'the calibration of the new frequency to begin')
    rig.aligned(h, 'scanner stopped: calibrated where it stands', check, 5)
    h.stop()


def kerberos():
    """--kerberos: 4 channels, never calibrates by itself"""
    h = heimdall('kerberos', 8, args=('--kerberos',), devices=4).start()
    s = h.status()
    check('--kerberos: 4 channels, uncalibrated', (s['num_channels'], s['calibration_state']) == (4, 'uncalibrated'), (s['num_channels'], s['calibration_state']))
    with h.data() as d:
        p = d.find(lambda p: p.flags == KERBEROS, 30, 'the flag 0100')
        for _ in range(100):
            p = d.packet()
            if p.noise or p.state == 4:
                break
    check('--kerberos: no noise source, no calibration by itself', not p.noise and p.state != 4 and not [x for x in h.gpio() if x[1] == 0 and x[2] > 0],
          (hex(p.word), h.gpio()))
    h.do('reset_lag_compensation')
    h.wait(lambda s: s['noise_source'], 30, 'the noise source')
    p = rig.aligned(h, '--kerberos: the user\'s Full Recalibration calibrates', check, 4)
    h.do('set_frequency', frequency=446 * MHZ)
    with h.data() as d:
        p = d.find(lambda p: p.flags == KERBEROS | STALE, 30, 'the flags 0300')
    s = h.status()
    check('--kerberos: a retune marks it stale and starts nothing', s['calibration_state'] == 'stale' and not s['noise_source'] and p.noise == 0,
          (s['calibration_state'], s['noise_source']))
    for name, kv in (('check_calibration', {}), ('set_calibration_mode', {'mode': 'auto'}), ('calibration_step', {'step': 'full'})):
        r = h.ask(name, **kv)
        check('--kerberos: %s refused' % name, r['status'] == 'error', r)
    h.stop()


def main():
    global EXE
    try:
        EXE = rig.build(OUT)
    except rig.Died as e:
        check('the rig builds', False, e)
        check.exit()
    only = sys.argv[1:]
    todo = [f for f in (modes, faults, silent, left, slip, generic, ext_noise, settings, manual, scanner, kerberos) if not only or f.__name__ in only]
    check.side_by_side([(f.__name__, f) for f in todo])
    check.exit()


main()
