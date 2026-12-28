#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""heimdall on 5 fake dongles (tests/rig): calibration, retune, gain, element count, the 8092 commands."""
import math
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'rig'))
import rig  # noqa: E402

OUT, PORT, check = rig.suite()
QUICK_LAGS = '0,0.3,-0.4,0.6,-0.2'      # (below 0.75 samples no servo run is needed)
MHZ = 1000000


def near(got, want, tol):
    return all(abs(rig.angdiff(g, w)) <= tol for g, w in zip(got, want))


def calibration(exe):
    """from the start with every channel off by samples and by a random phase, to an aligned stream"""
    h = rig.Heimdall(exe, OUT + '/calibration', PORT, lag='0,0.4,-1.3,2.2,-3.6').start()
    with h.data() as d:
        p = d.find(lambda p: p.noise == 1, 60, 'the noise source on')
        check('start: the packets say noise source on, not calibrated', p.state != 4 and p.flags == 0, hex(p.word))
        check('start: 5 channels of 16384 samples', (p.channels, p.samples) == (5, 16384), (p.channels, p.samples))
    s = h.wait_calibrated(5)
    check('start: every channel CONVERGED', s['channel_lag_state'] == ['ref'] + ['converged'] * 4, s['channel_lag_state'])
    p = rig.aligned(h, 'start: the 8091 stream is in phase and in step', check, 5)
    f = s['settings']['center_freq']
    check('8091 header: frequency and gain of every channel, no flags, nothing missing',
          all(abs(x - f) < 9 for x in p.freq) and all(abs(x - s['settings']['gain']) < 0.05 for x in p.gain) and
          p.flags == 0 and p.missing == 0 and p.retuning == 0, (p.freq, p.gain, hex(p.word)))
    g = h.gpio()
    pins = {pin for _, pin, _ in g}
    check('the noise source is switched on pin 0, and off at the end', pins == {0} and any(v for _, _, v in g) and g[-1][2] == 0,
          (pins, g[-3:]))

    def check_cal():
        h.do('check_calibration')
        return h.wait(lambda s: not s['cal_check']['running'], 60, 'the calibration check to end')['cal_check']
    c = check_cal()
    check('Check Calibration: ok, small lag and phase', c['result'] == 'ok' and c['lag'] < 0.1 and c['phase'] < 1, c)

    # phases that move behind heimdall's back: they reach the stream, the check notices, a calibration removes them
    want = [0, 90, -45, 20, 170]
    h.ctl(phase_deg=want)
    with h.data() as d:
        for _ in range(4):
            d.packet()
        got = [deg for _, deg in rig.against_ref(d.packet().iq)]
    check('phases that drift are in the stream', near(got, want, 2), got)
    c = check_cal()
    check('Check Calibration: finds the drift', c['result'] == 'drifted' and 160 < c['phase'] < 180, c)
    h.wait(lambda s: s['recovering'], 60, 'the recalibration to begin')
    rig.aligned(h, 'drift: compensated', check, 5)

    # a retune: every tuner's phase is another one
    with h.data() as d:
        r = h.do('set_frequency', frequency=446 * MHZ)
        check('retune: the reply', r.get('frequency') == 446 * MHZ, r)
        p = d.find(lambda p: abs(p.freq[0] - 446e6) < 20, 60, '446 MHz')
        q = d.find(lambda p: p.state == 5 and p.freq[0] > 445e6, 60, 'the cooldown (state 5) at 446 MHz')
        d.packet()
        raw = [deg for _, deg in rig.against_ref(d.packet().iq)]
        check('retune: uncalibrated during the cooldown, and said so', q.noise == 0 and not near(raw, [0] * 5, 5), raw)
    p = rig.aligned(h, 'retune: calibrated again', check, 5)
    check('retune: 446 MHz on every channel', all(abs(x - 446e6) < 20 for x in p.freq), p.freq)
    loud = float(abs(p.iq).mean())
    h.do('set_frequency', frequency=446 * MHZ)
    s = h.status()
    check('the same frequency again: no recalibration', rig.calibrated(s), (s['phase_state'], s['cooldown_active']))

    r = h.do('set_gain', gain=38.6)
    check('gain: the reply', r.get('gain') == 38.6, r)
    h.wait(lambda s: not rig.calibrated(s), 30, 'the recalibration to begin')
    p = rig.aligned(h, 'gain: calibrated again', check, 5)
    drop = 20 * math.log10(loud / float(abs(p.iq).mean()))
    check('gain: 38.6 dB in the header, and 11 dB less signal', all(abs(x - 38.6) < 0.01 for x in p.gain) and 10 < drop < 12,
          (p.gain, drop))
    s = h.status()
    print('     coherence events %d, sets dropped %d' % (s['coherence_events'], s['raw_sets_dropped']))
    check('stops on SIGTERM', h.stop() == 0, 'see ' + h.log)


def elements(exe):
    h = rig.Heimdall(exe, OUT + '/elements', PORT + 10, lag=QUICK_LAGS).start()
    h.do('set_stability_delay', delay_ms=200)
    h.wait_calibrated(5)
    for bad in (1, 9, 0, -3, 'x'):
        r = h.ask('set_num_elements', num_elements=bad)
        check('%s elements: refused' % bad, r['status'] == 'error', r)
    r = h.ask('set_num_elements')
    check('no element count: refused', r['status'] == 'error', r)
    r = h.do('set_num_elements', num_elements=5)
    check('5 elements when there are 5: nothing to do', r.get('message') == 'already active', r)
    for n in (3, 5, 2, 4):
        h.do('set_num_elements', num_elements=n)
        p = rig.aligned(h, '%d elements: calibrated' % n, check, n)
        check('%d elements: %d channels on 8091' % (n, n), p.channels == n, p.channels)
    # more than are attached: heimdall goes back to what it had
    h.wait(lambda s: not s['recovering'], 30, 'the recalibration to be over')
    h.do('set_num_elements', num_elements=7)
    # (one piece of its line: other threads print between the pieces)
    h.until(lambda: 'failed to open 7 devices (rolled back to 4)' in h.log_text(), 60, 'the change to 7 elements to fail')
    p = rig.aligned(h, '7 elements with 5 attached: back to 4, calibrated', check, 4)
    check('7 elements with 5 attached: 4 channels go on', p.channels == 4, p.channels)
    h.stop()


OK, ERR = 'success', 'error'
# (command, its fields, the reply's status, what the reply must hold - an error: words of its message)
COMMANDS = [
    ('nonsense', {}, ERR, 'Unknown command'),
    ('set_frequency', {'frequency': 1.7e8}, OK, {'frequency': 170000000}),
    ('set_frequency', {'frequency': 23 * MHZ}, ERR, 'Frequency out of range (24-1766 MHz)'),
    ('set_frequency', {'frequency': 1767 * MHZ}, ERR, 'Frequency out of range (24-1766 MHz)'),
    ('set_frequency', {'frequency': -5}, ERR, 'Frequency out of range (24-1766 MHz)'),
    ('set_frequency', {}, ERR, 'Invalid frequency format'),
    ('set_frequency', {'frequency': 'abc'}, ERR, ''),
    ('set_gain', {'gain': 20.7}, OK, {'gain': 20.7}),
    ('set_gain', {'gain': -1}, OK, {'gain': -1}),
    ('set_gain', {'gain': 50.1}, ERR, 'Gain out of range (0-50 dB or auto)'),
    ('set_gain', {}, ERR, 'Invalid gain format'),
    ('set_stability_delay', {'delay_ms': 300}, OK, {'stability_delay_ms': 300}),
    ('set_stability_delay', {'delay_ms': 99}, ERR, 'Delay out of range (100-10000 ms)'),
    ('set_stability_delay', {'delay_ms': 10001}, ERR, 'Delay out of range (100-10000 ms)'),
    ('hold_calibration', {'hold_ms': 1000}, OK, {'hold_ms': 1000}),
    ('hold_calibration', {'hold_ms': 0}, OK, {'hold_ms': 0}),
    ('hold_calibration', {'hold_ms': 30001}, ERR, 'hold_ms out of range (0-30000)'),
    ('set_rtl_tcp_channel', {'channel': 4}, OK, {'rtl_tcp_channel': 4}),
    ('set_rtl_tcp_channel', {'channel': 5}, ERR, 'Channel out of range (0-4)'),
    ('set_mixer_side', {'side': 'high'}, ERR, 'Not in wideband variant mode (start with --wideband)'),
    ('set_array', {'array': 0}, ERR, 'Not in wideband variant mode (start with --wideband)'),
    ('set_lo_current', {'current': 3}, ERR, 'Not in wideband variant mode (start with --wideband)'),
    ('set_if_vga', {'index': 8}, OK, {'if_vga_index': 8}),
    ('set_if_vga', {'index': 16}, ERR, 'index must be 0-15'),
    ('set_antenna_bias_tees', {'mask': 5}, OK, {'antenna_bias_tee_mask': 5}),
    ('set_antenna_bias_tees', {'mask': 256}, ERR, 'mask must be a whole number 0-255'),
    ('set_antenna_bias_tees', {'mask': 0}, OK, {'antenna_bias_tee_mask': 0}),
    ('set_station_identity', {'callsign': 'restart "\u00e9', 'color': 'red'}, OK,
     {'station': {'callsign': 'restart "\u00e9', 'color': 'red'}}),
    ('set_station_identity', {'callsign': 7}, ERR, ''),
    ('restart', {}, ERR, 'not started by a supervisor'),
    # scan, independent and sweep commands while coherent
    ('get_wideband_status', {}, OK, {'operating_mode': 'coherent', 'wideband_enabled': False}),
    ('set_wideband_frequencies', {'base_frequency': 100 * MHZ}, ERR, 'Not in wideband scan mode'),
    ('set_wideband_edge_clip', {'edge_clip': 0.5}, OK, {'edge_clip': 0.5}),
    ('set_wideband_edge_clip', {'edge_clip': 7}, OK, {'edge_clip': 1.0}),
    ('set_independent_tuner', {'channel': 1, 'frequency': 100 * MHZ}, ERR, ''),
    ('set_operating_mode', {'mode': 'sideways'}, ERR, 'mode must be coherent, wideband, independent or sweep'),
    ('set_sweep_look', {'round': 0, 'packets': 5}, ERR, 'set_sweep_look: '),
    ('set_sweep', {'first_center_hz': 100 * MHZ, 'step_hz': 2 * MHZ, 'steps': 5, 'tuners': [0, 2], 'dwell_ms': 10}, OK,
     lambda r: (r['sweep']['steps'], r['sweep']['tuners'], r['sweep']['rounds'], r['sweep']['hop_packets']) == (5, [0, 2], 3, 2)),
    ('set_sweep', {'steps': 5}, ERR, 'first_center_hz, step_hz and steps go together'),
    ('set_sweep', {'tuners': [0, 5]}, ERR, ''),
    ('set_sweep', {'tuners': [1, 1]}, ERR, ''),
    ('set_sweep', {'dwell_ms': 4}, ERR, ''),
    ('set_sweep', {'run': 'maybe'}, ERR, 'run must be true or false'),
    ('set_sweep_gains', {'points_hz': [102 * MHZ], 'gains_db': [10, 49.6]}, OK, {'points_hz': [102 * MHZ], 'gains_db': [8.7, 49.6]}),
    ('set_sweep_gains', {'points_hz': [2, 1], 'gains_db': [1, 2, 3]}, ERR, ''),
    ('set_sweep_gains', {'points_hz': [], 'gains_db': []}, OK, {'points_hz': [], 'gains_db': []}),
    # the discrete scanner
    ('start_scanner', {}, ERR, 'Scanner not configured'),
    ('configure_scanner', {'frequency_groups': [], 'dwell_time_ms': 1000}, ERR, 'No valid frequencies provided'),
    ('configure_scanner', {'frequency_groups': [100 * MHZ, 3000 * MHZ], 'dwell_time_ms': 1000}, ERR, 'out of range'),
    ('configure_scanner', {'frequency_groups': [100 * MHZ, 433 * MHZ], 'dwell_time_ms': 1}, OK, {'num_groups': 2, 'dwell_time_ms': 500}),
    ('get_scanner_status', {}, OK, {'enabled': False, 'num_groups': 2}),
    # manual calibration's commands belong to its mode
    ('set_noise_source', {'enable': True}, ERR, ''),
    ('calibration_step', {'step': 'lag'}, ERR, ''),
    ('calibration_step', {'step': 'dance'}, ERR, 'step must be'),
    ('apply_calibration', {}, ERR, ''),
    ('clear_calibration', {}, ERR, ''),
    ('shift_lags', {'samples': [0, 1, 2, 3, 4]}, ERR, ''),
    ('scramble_lags', {}, ERR, ''),
    ('set_calibration_mode', {'mode': 'odd'}, ERR, 'mode must be'),
]


def commands(exe):
    """every documented command answers what the protocol document says, errors included"""
    h = rig.Heimdall(exe, OUT + '/commands', PORT + 20, lag=QUICK_LAGS).start()
    for name, kv, status, want in COMMANDS:
        r = h.ask(name, **kv)
        ok = r.get('status') == status
        if status == ERR:
            ok = ok and r.get('message') and want in r['message']
        elif callable(want):
            ok = ok and want(r)
        else:
            ok = ok and all(r.get(k) == v for k, v in want.items())
        check('8092 %s %s' % (name, ' '.join('%s=%s' % x for x in kv.items())), ok, r)
    # framing: several objects in one segment, blanks inside, one split over two, garbage before one
    r = h.raw(b'{"command" : "hold_calibration",\n "hold_ms" : 0}{"command":"set_rtl_tcp_channel","channel":2}\n', replies=2)
    check('8092: two commands in one segment, blanks inside', r[0].get('hold_ms') == 0 and r[1].get('rtl_tcp_channel') == 2, r)
    r = h.raw(b'rubbish\n{"command":"nonsense"}\n')
    check('8092: garbage before a command is skipped', r.get('message') == 'Unknown command', r)
    try:
        h.raw(b'GET / HTTP/1.1\r\nHost: x\r\n\r\n', sec=20)
        hung = False
    except OSError as e:
        hung = 'hung up' in str(e) or 'reset' in str(e)
    check('8092: a browser is hung up on', hung, 'it was answered')
    s = h.status()
    check('8092 get_status: what was set', s['settings']['center_freq'] == 170 * MHZ and s['settings']['gain'] == -1 and
          s['settings']['rtl_tcp_channel'] == 2 and s['station']['color'] == 'red' and s['sweep']['tuners'] == [0, 2], s)
    h.stop()


def main():
    try:
        exe = rig.build(OUT)
    except rig.Died as e:
        check('the rig builds', False, e)
        check.exit()
    check.side_by_side([('calibration', calibration, exe), ('elements', elements, exe), ('commands', commands, exe)])
    check.exit()


main()
