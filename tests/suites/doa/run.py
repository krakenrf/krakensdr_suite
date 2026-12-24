# SPDX-License-Identifier: MIT
"""Bearings end to end: signals from known directions on the fake dongles (each with its own phase and
lag), the real heimdall aligns them, the real kraken_doa measures. Three stacks side by side with 5, 4 and
3 elements; a fourth on the page-test kit's fake heimdall for what a real one only does for a moment.
run.py <group> runs one group."""
import math
import os
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'rig'))
import rig  # noqa: E402
import receiver  # noqa: E402

C = 299792458.0
F0 = 446000000
OFFSETS = (50000, -250000, 300000)      # the three signals and the VFOs on them
TOL = 1.5                               # degrees, of the median of ten frames


def median_angle(a, near):
    return near + float(np.median([rig.angdiff(x, near) for x in a]))


def positions(topology, n, size):
    """(x, y) in metres. UCA: radius, clockwise from element 0 on +x; ULA: spacing, element 0 leftmost, the
    front along +x (azimuths are counter-clockwise from +x, so 'to the right' is -y)"""
    if topology == 'ULA':
        return [(0.0, -m * size) for m in range(n)]
    return [(size * math.cos(-2 * math.pi * m / n), size * math.sin(-2 * math.pi * m / n)) for m in range(n)]


def scene(topology, n, size, azimuths, f0=F0):
    """a plane wave from each azimuth: every element's phase against the array's centre"""
    sigs = []
    for (off, az, kind) in zip(OFFSETS, azimuths, ('fm', 'cw', 'band')):
        hz, t = f0 + off, math.radians(az)
        ph = [math.degrees(2 * math.pi * hz / C * (x * math.cos(t) + y * math.sin(t))) for x, y in positions(topology, n, size)]
        sigs.append({'type': kind, 'hz': hz, 'dbfs': -26, 'dev_hz': 2500, 'tone_hz': 1000, 'bw_hz': 25000, 'phase_deg': ph})
    return {'noise_dbfs': -45, 'signals': sigs}


def settings(**kv):
    vfos = ';'.join('%.2f,0,NBFM,0,15.00,0,0,OFF,,0,0,12500' % o for o in OFFSETS)
    return dict({'frequency_mhz': F0 / 1e6, 'gain_db': 49.6, 'topology': 'UCA', 'operating_mode': 'coherent', 'doa_enabled': True,
                 'decimators': '-1|' + vfos}, **kv)


def bearings_right(check, what, c, azimuths, tol=TOL, half=None):
    """each VFO's ten next bearings around its signal's azimuth"""
    bad, said = [], []
    for v, az in enumerate(azimuths):
        got, _ = c.bearings(v, 10)
        m = median_angle(got, az)
        said.append('%.1f' % (m % 360))
        if abs(rig.angdiff(m, az)) > tol:
            bad.append(v)
    check(what, not bad, 'azimuths %s, measured %s' % (list(azimuths), said))


def settle(c, h, what):
    """after a change of the scene or the frequency: calibrated, and frames made of nothing older"""
    h.wait_calibrated()
    c.wait(lambda: c.status().get('phase_state') == 4 and not c.status().get('noise_source'), 60, what)
    c.bearings(0, 6)


def start(exe, check, port, n, topology, size, azimuths):
    run = '%s/%d' % (OUT, n)
    h = rig.Heimdall(exe, run + '/heimdall', port=port, args=['-n', str(n)], scene=scene(topology, n, size, azimuths),
                     lag=','.join(['0', '0.3', '-0.4', '0.2', '-0.1'][:n]), devices=n).start()
    h.do('set_stability_delay', delay_ms=200)
    r = receiver.Receiver(run, 'kt_doa%d' % n, port + 10, heimdall=h,
                          settings=settings(topology=topology, array_radius_mm=round(size * 1000), element_spacing_mm=round(size * 1000)))
    r.start()
    c = r.client()
    c.send('DOA:1')
    settle(c, h, 'the calibrated state')
    check('%d elements: the receiver follows heimdall\'s channel count' % n, c.status().get('active_elements') == n,
          c.status().get('active_elements'))
    return h, r, c


def elements(check, exe, port, n, uca, ula, extra):
    radius, spacing = 0.12, 0.25
    h, r, c = start(exe, check, port, n, 'UCA', radius, uca)
    bearings_right(check, '%d elements, UCA: three bearings at once' % n, c, uca)

    # what the Android app reads: compass degrees, clockwise
    rows = c.wait(lambda: (lambda x: x if len(x) == 3 else None)(r.doa_csv()), 30, 'DOA_value.html with three rows')
    # (its frequency is a float's: 16 Hz off here)
    got = {round(float(x[4]) / 100) * 100: (int(x[1]), x[5], len(x)) for x in rows}
    want = {F0 + o: round(360 - a) % 360 for o, a in zip(OFFSETS, uca)}
    check('%d elements: DOA_value.html has the same bearings, clockwise' % n, set(got) == set(want) and all(
        abs(rig.angdiff(got[f][0], want[f])) <= 2 and got[f][1] == 'UCA' and got[f][2] == 377 for f in got), (got, want))

    extra(check, h, r, c, n, radius, uca)

    # a linear array: the mirror image behind it is always there, the half-plane setting picks one
    c.send('TOPOLOGY:ULA', 'SPACING:%d' % (spacing * 1000), 'ULA_MODE:FORWARD')
    c.wait(lambda: c.settings.get('TOPOLOGY') == 'ULA' and c.settings.get('ULA_MODE') == 'FORWARD', 20, 'the ULA setting back')
    h.scene(scene('ULA', n, spacing, ula))
    settle(c, h, 'the calibrated state')
    bearings_right(check, '%d elements, ULA: three bearings at once' % n, c, ula, tol=2)
    c.send('ULA_MODE:BACKWARD')
    c.wait(lambda: c.settings.get('ULA_MODE') == 'BACKWARD', 20, 'ULA_MODE back')
    c.bearings(0, 6)
    bearings_right(check, '%d elements, ULA backward: the mirror images' % n, c, [(180 - a) % 360 for a in ula], tol=2)
    check('%d elements: no command refused' % n, not r.refused(), r.refused()[:3])
    r.check()
    c.close()


def retune(check, h, r, c, n, radius, uca):
    f1 = 433000000
    moved = [(a + 77) % 360 for a in uca]
    h.scene(scene('UCA', n, radius, moved, f0=f1))
    c.send('FREQ:%.6f' % (f1 / 1e6))
    h.wait(lambda s: s['settings']['center_freq'] == f1, 30, 'the retune')
    with h.data() as d:
        d.find(lambda p: p.freq[0] == f1 and p.state == 4 and not p.noise, 60, 'calibrated at 433 MHz')
    settle(c, h, 'the calibrated state')
    bearings_right(check, '%d elements: retuned to 433 MHz, the bearings of the signals there' % n, c, moved)
    h.drift([0, 60, -90, 140, 25][:n])
    settle(c, h, 'the calibrated state')
    bearings_right(check, '%d elements: the dongles\' phases drifted, Check Calibration: the same bearings' % n, c, moved)
    h.scene(scene('UCA', n, radius, uca))
    c.send('FREQ:%.6f' % (F0 / 1e6))
    h.wait(lambda s: s['settings']['center_freq'] == F0, 30, 'the retune back')


def offset(check, h, r, c, n, radius, uca):
    c.send('ARRAY_OFFSET:30')
    c.wait(lambda: c.settings.get('ARRAY_OFFSET', '').startswith('30'), 20, 'ARRAY_OFFSET back')
    c.bearings(0, 6)
    bearings_right(check, '%d elements: the array turned by 30 degrees clockwise turns the bearings' % n, c, [(a - 30) % 360 for a in uca])
    c.send('ARRAY_OFFSET:0')
    c.wait(lambda: c.settings.get('ARRAY_OFFSET', '').startswith('0'), 20, 'ARRAY_OFFSET back')


def heimdall_restarts(check, h, r, c, n, radius, uca):
    frames = c.counts.get(3, 0)
    h.stop()
    h.start()
    h.do('set_stability_delay', delay_ms=200)
    settle(c, h, 'the state of the new heimdall')
    check('%d elements: heimdall restarted: the receiver is back by itself' % n, c.counts.get(3, 0) > frames)
    bearings_right(check, '%d elements: and measures again' % n, c, uca)


def edges(check, port):
    """the fake heimdall: the noise source on, another channel count, then gone and back"""
    az = [60, 210, 300]
    sc = {'channels': 5, 'topology': 'uca', 'radius_m': 0.12, 'center_hz': F0, 'noise': 4.0, 'seed': 5,
          'signals': [{'f': f, 'az': a, 'amp': 30, 'type': 'band', 'bw': 10000} for f, a in zip(OFFSETS, az)]}
    r = receiver.Receiver(OUT + '/edges', 'kt_doa_edges', port, scene=sc, settings=settings(array_radius_mm=120)).start()
    c = r.client()
    c.send('DOA:1')
    c.wait(lambda: c.status().get('phase_state') == 4, 30, 'the state')
    c.bearings(0, 6)
    bearings_right(check, 'fake heimdall: three bearings', c, az)
    before = {x[4]: x[1] for x in r.doa_csv()}

    # the noise source comes on (a recalibration): the signals moved meanwhile. Nothing measured on the noise gets out
    moved = [(a + 100) % 360 for a in az]
    sc['signals'] = [dict(s, az=a) for s, a in zip(sc['signals'], moved)]
    r.scene(dict(sc, noise_source=True))
    c.wait(lambda: c.status().get('noise_source'), 60, 'the noise source flag')
    held, n = [], c.n
    for _ in range(12):
        c.wait(lambda: c.n >= n + 5, 30, 'more messages')
        n = c.n
        held.append({x[4]: x[1] for x in r.doa_csv()})
    still = c.status().get('noise_source')
    check('noise source on: DOA_value.html keeps the bearings from before', still and all(x == before for x in held), (still, before, held[:2]))
    r.scene(sc)
    c.wait(lambda: not c.status().get('noise_source'), 60, 'the noise source flag to go')
    c.wait(lambda: abs(rig.angdiff(c.bearings(0, 1)[0][0], moved[0])) < 5, 60, 'bearings after the noise')
    bearings_right(check, 'noise source off: the new bearings', c, moved)

    for m in (4, 5):
        r.scene(dict(sc, channels=m))
        c.wait(lambda: c.status().get('active_elements') == m, 60, '%d elements' % m)
        c.wait(lambda: abs(rig.angdiff(c.bearings(0, 1)[0][0], moved[0])) < 5, 60, 'bearings with %d elements' % m)
        bearings_right(check, 'the stream goes to %d channels: the bearings stay right' % m, c, moved)
    check('fake heimdall: no command refused', not r.refused(), r.refused()[:3])
    r.check()
    c.close()


OUT, PORT, check = rig.suite()
want = sys.argv[1:]
exe = rig.build(OUT) if want != ['edges'] else None
groups = [('5', elements, check, exe, PORT, 5, [75, 200, 310], [20, -35, 5], retune),
          ('4', elements, check, exe, PORT + 20, 4, [20, 140, 265], [-20, 35, 50], offset),
          ('3', elements, check, exe, PORT + 40, 3, [100, 215, 340], [10, -25, 30], heimdall_restarts),
          ('edges', edges, check, PORT + 60)]
check.side_by_side([g for g in groups if not want or g[0] in want])
check.exit()
