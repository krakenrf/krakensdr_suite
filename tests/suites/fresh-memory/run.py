# SPDX-License-Identifier: MIT
"""kraken_doa's big blocks come from a pool (kraken_doa_v2/docs/dev/reference.md, "Sample blocks"): a fresh
one of 128 KB or more costs page faults for every packet. And a full-band recording, whose blocks are used
again too, is compared with the same stream taken by another client."""
import glob
import hashlib
import json
import os
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'rig'))
import rig  # noqa: E402
import receiver  # noqa: E402

LIMIT = 600   # page faults a second (one fresh 128 KB block a packet: over 4000)
WIDE = 'DECIMATORS:0|0.00,0,NBFM,0,0.00,0,0,OFF,,0,0,2400000'


def faults(r, sec=4):
    def count():
        return int(open('/proc/%d/stat' % r.st.state['pids']['receiver']).read().rsplit(')', 1)[1].split()[7])
    a, t = count(), time.time()
    time.sleep(sec)
    return (count() - a) / (time.time() - t)


def settled(r):
    """the lowest of a few looks: a new setup's first blocks are fresh"""
    low = 1e9
    for _ in range(4):
        low = min(low, faults(r, 2))
        if low < LIMIT:
            break
    return low


OUT, PORT, check = rig.suite()
if not sys.platform.startswith('linux'):
    print('SKIP page faults: /proc is Linux only')
    sys.exit(77)
h = rig.Heimdall(rig.build(OUT), OUT + '/heim', port=PORT, lag='0,0.3,-0.4,0.2,-0.1').start()
h.wait_calibrated(5)   # (five antennas: with three a packet is only 96 KB)
r = receiver.Receiver(OUT + '/kd', 'kt_fresh', PORT + 10, heimdall=h, settings={
    'frequency_mhz': 446.0, 'operating_mode': 'coherent', 'doa_enabled': True, 'load_save': False,
    'decimators': '-1|0.00,0,NBFM,0,0.00,0,0,OFF,,0,0,12500'}).start()
c = r.client()
c.wait(lambda: c.status().get('phase_state') == 4, 30, 'calibrated')

# a recording against the same stream taken over TCP
taken, run = [], [True]
d = h.data()


def take():
    while run[0]:
        try:
            taken.append([x.tobytes() for x in d.packet().u8])
        except (OSError, ValueError):
            break


t = threading.Thread(target=take, daemon=True)
t.start()
rec = OUT + '/rec'
os.makedirs(rec)
for m in ('RECORDER_DIR:' + rec, 'RECORDER_MODE:iq', 'RECORDER_IQ:full', 'RECORDER_DURATION:0', 'RECORDER_START'):
    c.send(m)
files = []


def recorded():
    files[:] = sorted(glob.glob(rec + '/**/*.sigmf-data', recursive=True))
    return len(files) == 5 and os.path.getsize(files[0]) > 12e6


c.wait(recorded, 30, 'a recording')
n = settled(r)
check('recording IQ makes no fresh block for every packet', n < LIMIT, '%d page faults/s' % n)
c.send('RECORDER_STOP')


def metas():
    try:
        return [json.load(open(f[:-4] + 'meta'))['global'].get('core:sha512') for f in files]
    except (OSError, ValueError, KeyError):
        return [None]


c.wait(lambda: all(metas()), 20, 'the finished recording')
time.sleep(1)
run[0] = False
t.join(5)
for k, f in enumerate(files):
    b = open(f, 'rb').read()
    s = b''.join(p[k] for p in taken)
    at = s.find(b[:65536])
    check('antenna %d recorded byte for byte' % k, at >= 0 and s[at:at + len(b)] == b and hashlib.sha512(b).hexdigest() == metas()[k],
          '%d bytes, found at %d' % (len(b), at))
    os.remove(f)

c.send(WIDE)
n = settled(r)
check('a full-rate VFO makes no fresh block for every packet', n < LIMIT, '%d page faults/s' % n)
c.send('BEAMFORMING:1')
for m in ('DAS', 'MVDR', 'FREQ_DAS', 'DIVERSITY'):
    c.send('BEAMFORMING_MODE:' + m)
    time.sleep(1)
    n = settled(r)
    check('nor beamforming it: ' + m, n < LIMIT, '%d page faults/s' % n)
check('no command refused', not r.refused(), r.refused()[:3])
r.check()
c.close()
h.stop()
check.exit()
