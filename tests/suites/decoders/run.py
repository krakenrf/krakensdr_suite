#!/usr/bin/env python3
"""Every test transmission of the decoders (plugins/*/tools/testsignals.json) played through a real
kraken_doa - its debug playback: spectrum, VFO, decoder process, DoA per talker - and judged as the
page's Check does (pbCheckRows in kraken_doa.html).

    run.py                 all of them
    run.py --smoke         one short one per kind of plugin
    run.py ID ...          these (add --to-end to play each to the end of its time)

KT_OUT/table.txt: seconds, result and bearing errors of each; missed-ID.json: talkers, events
and facts of one that failed."""
import argparse
import json
import os
import queue
import re
import signal
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
os.environ.setdefault('KT_PYTHON', sys.executable)
from receiver import DECODER_SET, LIVE, Receiver, ang_diff
import signals

ROOT = os.environ.get('KT_ROOT') or os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
OUT = os.environ.get('KT_OUT') or os.path.join(ROOT, 'tests', 'out', 'decoders-by-hand')
PORT = int(os.environ.get('KT_PORT', '35000'))
JOBS = int(os.environ.get('KT_JOBS', '4'))

# one per kind: narrow FM voice, AM, wide pulses, wide OFDM (FFT-heavy), WBFM subcarrier, the
# GPL program of its own, fixed frequency (lock_vfo), a VFO's own DoA behind the digital squelch
SMOKE = ['ysf-three-radios', 'acars-three-aircraft', 'dme-two-beacons', 'cells-two-lte', 'rds-two-stations',
         'ism-six-devices', 'ais-four-ships', 'pocsag-three-rates']

mu = threading.Lock()


def say(*a):
    with mu:
        print(*a, flush=True)


def check_rows(rx, e):
    """pbCheckRows() of the page: [(label, ok, bearing error or None, tolerance or None, what came)]"""
    out = []
    with rx.mu:
        for x in e['expect']:
            tol = x.get('tol') or e.get('tol_deg') or 5
            if 'event' in x:
                ev = rx.events.get(x.get('vfo', 0), [])
                k = len(ev)
                while k and (ev[k - 1].get('src') or not re.match(DECODER_SET, ev[k - 1].get('m') or '')):
                    k -= 1
                hit = [v for v in ev[k:] if v.get('src') == e['decoder'] and x['event'] in (v.get('m') or '')]
                out.append(('event "%s"' % x['event'], bool(hit), None, None, 'no such event'))
            elif 'vfo' in x:
                a = rx.vfo_doa.get(x['vfo'])
                d = None if a is None else ang_diff(a, x['bearing'])
                out.append(('VFO %d @ %g' % (x['vfo'], x['bearing']), d is not None and abs(d) <= tol, d, tol,
                            'no bearing' if d is None else '%.1f deg' % a))
            else:
                near = [(ang_diff(t['doa'], x['bearing']), t) for t in rx.talkers
                        if (not x.get('tid') or t.get('tid') == x['tid']) and t.get('doa') is not None and t['doa'] >= 0]
                d, t = min(near, key=lambda n: abs(n[0])) if near else (None, None)
                out.append(('%s @ %g' % (x.get('tid') or 'any talker', x['bearing']), d is not None and abs(d) <= tol, d, tol,
                            'not heard' if d is None else '%.1f deg' % t['doa']))
    return out


def play(rx, e, folder, to_end=False):
    """Plays one until its check is all green, as a user watching the box would; (seconds, rows, problem)"""
    ident = e['id']
    cache = os.path.join(rx.dir, 'cwd', 'testsignal_cache')
    for x in ('.dat', '.json'):
        p = os.path.join(cache, ident + x)
        if folder and not os.path.lexists(p):
            os.symlink(os.path.join(folder, ident + x), p)
    loop_s = e.get('seconds', 10)
    # two whole loops of the signal and what the decoder needs to lock; a short loop more often (gnss
    # finds some of the satellites in each, and loses them all where it starts over)
    limit_s = max(2 * loop_s + 25, 90)
    t0 = time.time()
    del rx.notices[:]
    rx.send('PLAYBACK_START:' + ident)
    if not rx.wait(lambda: rx.pb.get('active') and rx.pb.get('id') == ident, 20):
        return time.time() - t0, [], 'did not start: %s' % (rx.notices or rx.tail(300))
    played, last, green = 0.0, None, None
    since, found = {}, {}   # rows right since; rows that were right for a second
    while True:
        time.sleep(0.1)
        if not rx.alive():
            return time.time() - t0, check_rows(rx, e), 'the receiver ended (%s): %s' % (rx.p.poll(), rx.tail())
        # the signal's own time: a busy machine plays slower than real time
        with rx.mu:
            pos, loop = rx.pb.get('pos_s') or 0, rx.pb.get('loop_s') or loop_s
        if last is not None:
            played += (pos - last) % loop
        last = pos
        now = time.time()
        rows = check_rows(rx, e)
        for i, r in enumerate(rows):
            if not r[1]:
                since.pop(i, None)
                # a talker leaves the table with its VFO (trunk following gives a call's VFO to the
                # next one): it was found. One that is there and wrong stays wrong
                if r[2] is None and i in found:
                    rows[i] = found[i]
            elif now - since.setdefault(i, now) >= 1.0:
                found[i] = r
        if all(r[1] for r in rows):
            green = green or now
            if now - green >= 1.0 and not to_end:
                return now - t0, rows, ''
        else:
            green = None
        if played > limit_s or now - t0 > 60 + 4 * limit_s:
            return now - t0, rows, ''


def session(cat, ports):
    """What a user does with the box itself: Generate, Play, a refused control, Stop."""
    e = next(x for x in cat if x['id'] == 'aprs-three-stations')
    ident, wrong = e['id'], []
    rx = Receiver(ROOT, OUT, 'rx_session', ports)
    try:
        rx.start()
        rx.send('AVG:0.25')                  # a setting of the user's
        rx.send('PLAYBACK_GEN:' + ident)
        rx.wait(lambda: ident in (rx.pb.get('cache') or {}) or (rx.pb.get('gen') or {}).get('error'), 400)
        if ident not in (rx.pb.get('cache') or {}):
            say('FAIL Generate: %s' % (rx.pb.get('gen'), ))
            return False
        say('PASS Generate makes a signal')
        _secs, rows, why = play(rx, e, None)
        with open(rx.settings) as f:
            before = f.read()
        if why or not all(r[1] for r in rows):
            wrong.append('its check: %s %s' % (why, [r for r in rows if not r[1]]))
        if '"averaging_alpha": 0.250' not in before:
            wrong.append('the settings were not saved when the playback began')
        del rx.notices[:]
        for c in ('FREQ:433.000', 'GAIN:20', 'OPERATING_MODE:independent'):
            rx.send(c)
        if not rx.wait(lambda: len(rx.notices) >= 3, 10):
            wrong.append('FREQ, GAIN and OPERATING_MODE gave %d refusals instead of 3' % len(rx.notices))
        rx.send('AVG:0.5')                   # applies, but isn't kept
        rx.send('PLAYBACK_STOP')
        if not rx.wait(lambda: rx.pb.get('active') is False and not rx.talkers, 15):
            wrong.append('after Stop: active %s, %d talkers left' % (rx.pb.get('active'), len(rx.talkers)))
    finally:
        why = rx.stop()
    with open(rx.settings) as f:
        after = f.read()
    if after != before:
        a, b = before.split('\n'), after.split('\n')
        wrong.append('doa_settings.json changed by a playback: %s' % [y for x, y in zip(a, b) if x != y][:5])
    if why:
        wrong.append(why)
    say('FAIL Play and Stop: ' + '; '.join(wrong) if wrong else 'PASS Play and Stop: controls refused, settings kept')
    return not wrong


def lora_search(cat, sig):
    """The plan-free LoRa search from other starts of its scene (offline, a second each): every link at its
    frequency. Which probe finds a link first depends on the start; one more than a quarter of the
    bandwidth beside it learned it half a bandwidth off (445.137 for 445.200 MHz)."""
    e = next(x for x in cat if x['id'] == 'lora-private-search')
    folder, held, _took = sig.get(e)
    with open(os.path.join(folder, e['id'] + '.dat'), 'rb') as f:
        data = f.read()
    held.close()
    links, wrong = [445.2, 445.5, 445.8, 446.1, 446.5], []
    path = os.path.join(OUT, 'lora-start.cu8')
    for k in (8, 16, 35, 38):
        cut = len(data) * k // 40 // 10 * 10
        with open(path, 'wb') as f:
            f.write(data[cut:] + data[:cut])
        text = subprocess.run([os.path.join(ROOT, 'kraken_doa_v2', 'plugins', 'lora', 'build', 'decoder'), '--file', path, '--format', 'cu8',
                               '--channels', '5', '--rf', '446e6', '--rate', '2400000'], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=300).stdout.decode(errors='replace')
        found = sorted(float(x) for x in re.findall(r'found by the search: ([\d.]+) MHz', text))
        if len(found) != 5 or any(abs(a - b) > 0.004 for a, b in zip(found, links)):
            wrong.append('from %.1f s: %s' % (k / 40 * 8, found))
    os.remove(path)
    say('FAIL LoRa search, four starts: links %s, found %s' % (links, '; '.join(wrong)) if wrong else 'PASS LoRa search, four starts (each link within 4 kHz)')
    return not wrong


def stopped(_sig, _frame):
    for p in list(LIVE.values()):
        if p.poll() is None:
            p.terminate()
    os._exit(1)


def main():
    signal.signal(signal.SIGTERM, stopped)
    ap = argparse.ArgumentParser()
    ap.add_argument('ids', nargs='*')
    ap.add_argument('--smoke', action='store_true')
    ap.add_argument('--to-end', action='store_true', help='play for the whole time, not until the check is green')
    ap.add_argument('--receivers', type=int, default=0)
    a = ap.parse_args()
    plugins = os.path.join(ROOT, 'kraken_doa_v2', 'plugins')
    cat = signals.catalogue(plugins)
    want = a.ids or (SMOKE if a.smoke else [e['id'] for e in cat])
    todo = [e for e in cat if e['id'] in want]
    for i in sorted(set(want) - {e['id'] for e in cat}):
        print('FAIL %s: not in any catalogue' % i)
        return 1
    os.makedirs(OUT, exist_ok=True)
    sig = signals.Signals(plugins)
    n = min(a.receivers or JOBS, len(todo), 11)
    todo.sort(key=lambda e: -e.get('seconds', 10))
    make, ready, table = queue.Queue(), queue.Queue(), {}
    for e in todo:
        make.put(e)
    bad = []
    # not far ahead of the players: the cache may be too small for all of them
    ahead = threading.Semaphore(n + 2)
    left = [len(todo)]

    def maker():
        while True:
            ahead.acquire()
            try:
                e = make.get_nowait()
            except queue.Empty:
                ahead.release()
                return
            try:
                ready.put((e,) + sig.get(e))
            except Exception as x:
                ready.put((e, None, x, 0.0))

    again = []

    def player(k, jobs):
        rx, starts = None, 0
        for e, folder, held, gen, first in jobs():
            if folder is None:
                bad.append(e['id'])
                say('FAIL %s: %s' % (e['id'], held))
                table[e['id']] = (gen, 0, [], str(held))
                continue
            try:
                if rx is None or not rx.alive():
                    if rx:
                        rx.stop()
                    starts += 1
                    rx = Receiver(ROOT, OUT, 'rx%d_%d' % (k, starts), range(PORT + 8 * k, PORT + 8 * k + 8)).start()
                secs, rows, why = play(rx, e, folder, a.to_end)
            except Exception as x:
                secs, rows, why = 0, [], '%s: %s' % (type(x).__name__, x)
            lost = rx.lost.get(0, 0) if rx else 0
            miss = ['%s: %s' % (r[0], r[4]) for r in rows if not r[1]]
            text = '; '.join([why] * bool(why) + miss) or ('' if rows else 'nothing expected')
            if lost:
                text += ' (%d samples dropped: the decoder was too slow)' % lost
            table[e['id']] = (gen, secs, rows, why + (' (1st try: %s)' % first if first else ''))
            if rx and (why or miss):          # what the decoder said, for whoever looks into it
                with rx.mu, open(os.path.join(OUT, 'missed-%s.json' % e['id']), 'w') as f:
                    json.dump({'talkers': rx.talkers, 'events': rx.events, 'status': rx.status}, f, indent=1)
            if not (why or miss or not rows):
                held.close()
                say('PASS %s (%d of %d, %.0f s%s)' % (e['id'], len(rows), len(rows), secs,
                                                    '; only on the 2nd try, alone - before: ' + first if first else ''))
            elif first is None:
                again.append((e, folder, held, gen, text))
            else:
                held.close()
                bad.append(e['id'])
                say('FAIL %s: %s%s' % (e['id'], text, '; the 1st try: ' + first if first and first != text else ''))
        if rx:
            if rx.alive():
                rx.send('PLAYBACK_STOP')
                rx.wait(lambda: rx.pb.get('active') is False, 10)
            why = rx.stop()
            if why:
                bad.append(rx.name)
                say('FAIL %s: %s' % (rx.name, why))

    def all_of_them():
        while True:
            with mu:
                if not left[0]:
                    return
                left[0] -= 1
            job = ready.get()
            ahead.release()
            yield job + (None,)

    def misses():
        # some decoders do less when the machine is short of CPU time (gnss, lora: a budget): what
        # was missed gets a second try with nothing else of this suite running
        many = len(again) > 8
        for e, folder, held, gen, text in again:
            if many:
                held.close()
                bad.append(e['id'])
                say('FAIL %s: %s' % (e['id'], text))
            else:
                yield e, folder, held, gen, text

    t0 = time.time()
    ts = [threading.Thread(target=maker) for _ in range(max(1, n - 1))] + [threading.Thread(target=player, args=(k, all_of_them)) for k in range(n)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    if again:
        player(n, misses)
    if a.smoke and not session(cat, range(PORT + 8 * (n + 1), PORT + 8 * (n + 1) + 8)):
        bad.append('session')
    if not a.ids and not a.smoke and not lora_search(cat, sig):
        bad.append('lora_search')
    sig.close()
    if bad and os.getloadavg()[1] > os.cpu_count():
        print('This machine was overloaded (load %.0f on %d cores): decoders run in real time' % (os.getloadavg()[1], os.cpu_count()))
    with open(os.path.join(OUT, 'table.txt'), 'w') as f:
        f.write('%-30s %6s %6s %-5s %8s %8s  %s\n' % ('signal', 'made_s', 'play_s', '', 'max_err', 'margin', 'rows'))
        for e in sorted(todo, key=lambda e: e['id']):
            gen, secs, rows, why = table[e['id']]
            err = [(abs(r[2]), r[3] - abs(r[2])) for r in rows if r[2] is not None]
            f.write('%-30s %6.0f %6.1f %-5s %8s %8s  %s\n' % (
                e['id'], gen, secs, 'FAIL' if e['id'] in bad else 'pass', '%.1f' % max(x[0] for x in err) if err else '-',
                '%.1f' % min(x[1] for x in err) if err else '-',
                '; '.join('%s%s%s' % ('' if r[1] else 'MISSED ', r[0], '' if r[2] is None else ' %+.1f' % r[2]) for r in rows) + why))
    with open(os.path.join(OUT, 'table.json'), 'w') as f:
        json.dump(table, f, default=str)
    print('%d signals on %d receivers, %.0f s' % (len(todo), n, time.time() - t0))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
