# SPDX-License-Identifier: MIT
"""The beamformer in the real kraken_doa, on the page-test kit's fake heimdall: a signal from a known direction,
measured in the beam's own spectrum. (Its mathematics alone: kraken_doa_v2/tools/beamformer_test.cpp.)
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
R = 0.3                 # m: a beam narrow enough to miss a signal (0.45 wavelengths)
UCA = [(R * math.cos(-2 * math.pi * m / 5), R * math.sin(-2 * math.pi * m / 5), 0) for m in range(5)]
SOLID = [(0, 0, 0), (.2, .05, .15), (-.1, .22, -.1), (.13, -.2, .25), (-.2, -.12, .05)]


def response(pos, az, el=0):
    a, e = math.radians(az), math.radians(el)
    return np.array([np.exp(2j * math.pi * F0 / C * ((x * math.cos(a) + y * math.sin(a)) * math.cos(e) + z * math.sin(e))) for x, y, z in pos])


def blind(az):
    """the direction a beam to az hears the least from"""
    w = response(UCA, az)
    return min(range(360), key=lambda b: abs(np.vdot(w, response(UCA, b))))


def scene(az, el=0, amp=8, positions=None):
    s = {'channels': 5, 'topology': 'uca', 'radius_m': R, 'center_hz': F0, 'noise': 20.0, 'seed': 5, 'signals': []}
    if positions:
        s.update(topology='custom', positions=[list(p) for p in positions])
    if az is not None:
        s['signals'] = [{'f': 100000, 'az': az, 'el': el, 'amp': amp, 'type': 'band', 'bw': 20000}]
    return s


def start(name, port, sc, vfo='100000.00,0,NBFM,0,15.00,0,0,OFF,,0,0,100000', **kv):
    r = receiver.Receiver(OUT + '/' + name, 'kt_bf_' + name, port, scene=sc, settings=dict({
        'frequency_mhz': F0 / 1e6, 'topology': 'UCA', 'array_radius_mm': round(R * 1000), 'operating_mode': 'coherent',
        'doa_enabled': True, 'beamforming': True, 'decimators': '-1|' + vfo}, **kv)).start()
    c = r.client()
    c.wait(lambda: c.status().get('phase_state') == 4, 30, 'the state')
    return r, c


def beam(c):
    return c.json.get('beamforming_status', {})


def snr(c, frames=40):
    """the signal over the noise beside it in the beam's spectrum, dB, a mean of the next frames"""
    out = []
    for _ in range(frames):
        n = c.beams.get(0, {}).get('n', 0)
        c.wait(lambda: c.beams.get(0, {}).get('n', 0) > n, 20, 'a spectrum of the beam')
        db = c.beams[0]['db']
        k = len(db)
        out.append(np.mean(db[int(.45 * k):int(.55 * k)]) - np.mean(np.r_[db[int(.1 * k):int(.35 * k)], db[int(.65 * k):int(.9 * k)]]))
    return float(np.mean(out[frames // 2:]))    # (the averaged spectrum's old frames gone)


def mode(c, m):
    c.send('BEAMFORMING_MODE:' + m)
    c.wait(lambda: beam(c).get('mode') == m, 20, m)
    return snr(c)


def points_at(c, az, sec=30):
    """waits until the beam is steered to az (as the bearings are shown); the angle it ends with"""
    try:
        c.wait(lambda: abs(rig.angdiff(c.beams.get(0, {}).get('deg', 1e3), az)) < 4, sec, 'the beam')
    except AssertionError:
        pass
    return c.beams.get(0, {}).get('deg')


def on(deg, az):
    return deg is not None and abs(rig.angdiff(deg, az)) < 4


def finish(what, r, c):
    check(what + ': no command refused', not r.refused(), r.refused()[:3])
    r.check()
    c.close()


def gain(port):
    r, c = start('gain', port, scene(60))
    check('the beam follows the bearing', on(points_at(c, 60), 60), c.beams.get(0, {}).get('deg'))
    one = mode(c, 'DIVERSITY')
    for m in ('DAS', 'FREQ_DAS', 'MVDR'):
        got = mode(c, m)
        check('%s: about 7 dB over one antenna' % m, 5.7 < got - one < 8, '%.1f dB, one antenna %.1f dB' % (got, one))
    c.send('MVDR_SNAPSHOTS:-5')
    c.wait(lambda: 'snapshot_length' in c.json.get('mvdr_config', {}), 20, 'the answer')
    check('MVDR_SNAPSHOTS answers what it uses', 64 <= c.json['mvdr_config'].get('snapshot_length', 0) <= 4096, c.json['mvdr_config'])
    finish('gain', r, c)


def is_open(c):
    return any(d.get('id') == 0 and d.get('open') for d in c.status().get('decimator_squelch', []))


def waits(c, fn, sec):
    try:
        c.wait(fn, sec, '')
        return True
    except AssertionError:
        return False


def squelch(port):
    """the squelch closed after one station, the next one from where the beam hears the least"""
    a, b = 60, blind(60)
    r, c = start('squelch', port, scene(a, amp=12))
    points_at(c, a)
    c.send('DEC_SQUELCH_LEVEL:0:14', 'DEC_SQUELCH_ENABLE:0:1')
    for m in ('DAS', 'MVDR'):
        c.send('BEAMFORMING_MODE:' + m)
        r.scene(scene(a, amp=12))
        c.wait(lambda: is_open(c), 30, 'an open squelch with %s, %s' % (m, points_at(c, a, 10)))
        r.scene(scene(None))
        c.wait(lambda: not is_open(c), 30, 'a closed squelch')
        before = c.beams[0]['deg']
        r.scene(scene(b, amp=12))
        deg = points_at(c, b, 15)
        ok = waits(c, lambda: is_open(c), 5)
        check('%s, squelch closed: a station from another direction gets the beam and opens it' % m, ok and on(deg, b),
              'from %d to %d degrees: beam %.0f, then %.0f, %s' % (a, b, before, deg, 'open' if ok else 'closed'))
    finish('squelch', r, c)


def full(port):
    """a signal that fills its VFO leaves no noise beside it: the squelch at its default level opens all the same"""
    sc = scene(60, amp=12)
    sc['signals'][0]['bw'] = 48000
    r, c = start('full', port, sc, vfo='100000.00,0,NBFM,1,15.00,0,0,OFF,,0,0,50000')
    for m in ('DAS', 'MVDR', 'DIVERSITY'):
        r.scene(sc)
        c.send('BEAMFORMING_MODE:' + m)
        c.wait(lambda: beam(c).get('mode') == m, 20, m)
        check('%s: a signal that fills the VFO opens the squelch' % m, waits(c, lambda: is_open(c), 10), 'level 15 dB')
        if m == 'DIVERSITY':        # (equally good antennas: it changes between them)
            seen = {}
            for _ in range(100):
                n = c.n
                c.wait(lambda: c.n > n + 2, 20, 'a status')
                k = beam(c).get('selected_channel')
                seen.setdefault(k, []).append(is_open(c))
            check('DIVERSITY: open on whichever antenna it is', len(seen) > 1 and all(all(v[3:]) for v in seen.values()),
                  {k: '%d of %d' % (sum(v), len(v)) for k, v in seen.items()})
        r.scene(scene(None))
        check('%s: noise closes it' % m, waits(c, lambda: not is_open(c), 10))
    finish('a full VFO', r, c)


def digital(port):
    """the Digital squelch and nothing decoded yet: the decoder can only hear what the beam lets through"""
    az = blind(0)
    r, c = start('digital', port, scene(az, amp=12), vfo='100000.00,0,DIGITAL,1,15.00,0,0,PLUGIN:pagers,,0,0,25000')
    c.send('DEC_SQUELCH_METHOD:0:DIGITAL')
    deg = points_at(c, az, 20)
    check('Digital squelch, nothing decoded yet: the beam goes to the signal', on(deg, az), 'the signal at %d, the beam at %s' % (az, deg))
    finish('digital', r, c)


def offset(port):
    """an array turned on its mount: the beam's angle is the bearing the DoA shows, by hand too"""
    r, c = start('offset', port, scene(60), array_offset_deg=90)
    az = 330                                    # = 60 - 90
    got, _ = c.bearings(0, 10)
    check('array offset: the bearing', on(float(np.median([rig.angdiff(x, az) for x in got])) + az, az), got[-3:])
    deg = points_at(c, az)
    c.wait(lambda: 'steering_angle' in beam(c), 20, 'the status')
    check('array offset: the beam says the same direction', on(deg, az) and on(beam(c)['steering_angle'], az), (deg, beam(c)['steering_angle']))
    auto = snr(c)
    c.send('STEERING_ANGLE:%d' % az, 'MANUAL_STEERING:1')
    c.wait(lambda: c.json.get('manual_steering', {}).get('enabled'), 20, 'manual steering')
    hand = snr(c)
    check('steered by hand to that bearing: the same gain', abs(hand - auto) < 1, '%.1f and %.1f dB' % (hand, auto))
    c.send('STEERING_ANGLE:%d' % ((blind(60) - 90) % 360))
    away = snr(c)
    check('steered away: the signal goes', away < auto - 8, '%.1f dB' % away)
    finish('offset', r, c)


def solid(port):
    """antennas at different heights, a signal from above"""
    r, c = start('solid', port, scene(130, 45, positions=SOLID), topology='CUSTOM',
                 custom_positions=';'.join('%d,%d,%d' % tuple(round(v * 1000) for v in p) for p in SOLID))
    check('3D array: the beam follows the bearing', on(points_at(c, 130), 130), c.beams.get(0, {}).get('deg'))
    one = mode(c, 'DIVERSITY')
    for m in ('DAS', 'FREQ_DAS', 'MVDR'):
        got = mode(c, m)
        check('3D array, a signal 45 degrees up, %s: about 7 dB over one antenna' % m, 5.5 < got - one < 8, '%.1f dB, one antenna %.1f dB' % (got, one))
    finish('3D array', r, c)


OUT, PORT, check = rig.suite()
want = sys.argv[1:]
groups = [(f.__name__, f, PORT + 10 * i) for i, f in enumerate((gain, squelch, full, digital, offset, solid))]
check.side_by_side([g for g in groups if not want or g[0] in want])
check.exit()
