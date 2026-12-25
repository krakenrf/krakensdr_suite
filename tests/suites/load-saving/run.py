# SPDX-License-Identifier: MIT
"""Load saving (kraken_doa_v2/docs/dev/load-saving.md) and heimdall's catch-up priority, on the fake dongles.
run.py <group> runs one group."""
import os
import resource
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'rig'))
import rig  # noqa: E402
import receiver  # noqa: E402

SPECTRUM, AUDIO, DOA = 0, 1, 3      # message types (kraken_doa_v2/src/message_builders.cpp)
for k in ('KRAKEN_DOA_LOAD_LEVEL', 'HEIMDALL_CONVERT_BOOST', 'HEIMDALL_TEST_CONVERT_STALL'):
    os.environ.pop(k, None)


def heimdall(name, port, **env):
    h = rig.Heimdall(exe, OUT + '/' + name, port=port, args=['-n', '3'], devices=3, lag='0,0.3,-0.4')
    h.env.update(env)
    return h.start()


def starved(port):
    """heimdall on one core with 40 busy programs: without the boost it loses hundreds of sets.
    Runs with no other suite ("cores": "all"): programs that fill the memory bus slow the one core
    until the boost's bursts (200 ms, 40 ms rest) are too short - 0 sets lost alone, 130 - 157 beside them"""
    if resource.getrlimit(resource.RLIMIT_RTPRIO)[0] < 5:
        return print('SKIP the catch-up priority: no realtime priority for this user (rtprio in limits.conf)')
    h = heimdall('starved', port)
    h.wait_calibrated(3)
    core, hogs = {max(os.sched_getaffinity(0))}, []
    d = h.data()

    def read():
        try:
            while True:
                d.packet()
        except (OSError, ValueError):
            pass
    threading.Thread(target=read, daemon=True).start()
    pid = h.proc.p.pid
    for t in os.listdir('/proc/%d/task' % pid):
        os.sched_setaffinity(int(t), core)
    try:
        for _ in range(40):
            hogs.append(subprocess.Popen([sys.executable, '-c', 'while 1: pass'], start_new_session=True,
                                         preexec_fn=lambda: os.sched_setaffinity(0, core)))
        for turn in range(3):       # (other realtime programs on that core take their share: one good turn of three)
            a = h.status()
            time.sleep(12)
            b = h.status()
            lost, boosts = b['raw_sets_dropped'] - a['raw_sets_dropped'], b['conversion_boosts'] - a['conversion_boosts']
            print('turn %d: lost %d sets, %d boosts' % (turn + 1, lost, boosts))
            if lost <= 20:
                break
    finally:
        for p in hogs:
            p.kill()
            p.wait()
    check('heimdall on a starved core loses (nearly) no sets', lost <= 20, 'lost %d of ~1750, %d boosts' % (lost, boosts))
    check('it took realtime priority to catch up', boosts > 0, boosts)
    check('no coherence event', b['coherence_events'] == a['coherence_events'])
    h.stop()


def chain(port):
    """the conversion stalls again and again: kraken_doa hears it, slows down, and speeds up after it"""
    h = heimdall('chain', port, HEIMDALL_TEST_CONVERT_STALL='40:150')
    r = receiver.Receiver(OUT + '/chain/kd', 'kt_load', port + 10, heimdall=h, settings={
        'frequency_mhz': 446.0, 'operating_mode': 'coherent', 'doa_enabled': True,
        'decimators': '-1|0.00,0,NBFM,0,15.00,0,0,OFF,,0,0,12500'}).start()
    c = r.client()

    def load():
        return c.status().get('load', {})

    def rates(sec=4):
        a, t = dict(c.counts), time.time()
        time.sleep(sec)
        return {k: (c.counts[k] - a.get(k, 0)) / (time.time() - t) for k in dict(c.counts)}
    with h.data() as d:
        p = d.find(lambda p: p.flags & 0x8000, 20, 'the flag "behind"')
    check('the flag "behind" leaves the state readable', p.state <= 6, '%08x' % p.word)
    c.wait(lambda: load(), 20, 'the load status')
    check('load saving is off by default: nothing is slowed down', load() == {'on': False, 'level': 0, 'why': ''}, load())
    c.send('LOAD_SAVE:1')
    c.wait(lambda: load().get('level') == 3, 60, 'the last level')
    check('heimdall falls behind: kraken_doa saves load, and says why', load() == {'on': True, 'level': 3, 'why': 'behind'}, load())
    slow = rates()
    c.send('LOAD_SAVE:0')
    c.wait(lambda: load().get('on') is False and load().get('level') == 0, 20, 'load saving off')
    full = rates()
    check('the spectrum: a few frames a second, and all of them with load saving off', slow.get(SPECTRUM, 0) < 5 and full.get(SPECTRUM, 0) > 12, (slow, full))
    check('DoA and audio: as many either way', all(slow.get(k, 0) > 0.8 * full.get(k, 0) > 1 for k in (AUDIO, DOA)), (slow, full))
    c.send('LOAD_SAVE:1')
    c.wait(lambda: load().get('level') == 3, 30, 'the last level again')
    log = r.log_text()
    check('one line in the log, not one per change', log.count('Load saving: heimdall') == 1, [x for x in log.splitlines() if 'Load saving' in x][:6])

    # the same heimdall without the stalls
    h.stop()
    del h.env['HEIMDALL_TEST_CONVERT_STALL']
    h.start()
    h.wait_calibrated(3)
    c.wait(lambda: c.status().get('phase_state') == 4, 30, 'the new heimdall')
    t = time.time()
    c.wait(lambda: load().get('level') == 0, 150, 'full rate again')
    back = rates()
    check('heimdall keeps up again: everything at full rate by itself', back.get(SPECTRUM, 0) > 12 and load()['why'] == '', (round(time.time() - t), back, load()))
    check('no command refused', not r.refused(), r.refused()[:3])
    r.check()
    c.close()


OUT, PORT, check = rig.suite()
want = sys.argv[1:]
exe = rig.build(OUT)
groups = [('starved', starved, PORT), ('chain', chain, PORT + 20)]
check.side_by_side([g for g in groups if not want or g[0] in want])
check.exit()
