#!/usr/bin/env python3
"""The suite's regression tests, one command:

    tests/run.py                 quick tier: what every change should pass
    tests/run.py full            + every decoder signal, whole-system and page tests
    tests/run.py final           + the Windows, macOS and other Linux builds (run this last)
    tests/run.py -k NAME ...     only the suites whose name contains NAME (any tier)
    tests/run.py --list          what there is

Each suite is a folder tests/suites/<name>/ with a suite.json; tests/README.md
says how to write one. Python standard library only.
"""
import argparse
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUITES = os.path.join(ROOT, 'tests', 'suites')
TIERS = ['quick', 'full', 'final']
SKIP = 77
TTY = sys.stdout.isatty()


def paint(code, s):
    return '\033[%sm%s\033[0m' % (code, s) if TTY else s


def load():
    out = []
    for name in sorted(os.listdir(SUITES)):
        p = os.path.join(SUITES, name, 'suite.json')
        if not os.path.isfile(p):
            continue
        with open(p) as f:
            s = json.load(f)
        unknown = set(s) - {'title', 'tier', 'cmd', 'timeout_s', 'cores', 'after', 'python', 'tools', 'build'}
        if unknown or s.get('tier') not in TIERS or not s.get('cmd'):
            sys.exit('%s: bad suite.json %s' % (name, sorted(unknown)))
        s['name'] = name
        out.append(s)
    return out


def missing(s):
    """What this machine lacks for the suite, or ''."""
    for t in s.get('tools', []):
        if not shutil.which(t):
            return 'needs %s' % t
    for m in s.get('python', []):
        if subprocess.call([PY, '-c', 'import ' + m], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL):
            return 'needs python3 module %s' % m
    return ''


def find_python():
    """A python3 with numpy when there is one (a conda python first on PATH often has none)."""
    seen = []
    for p in (os.environ.get('KT_PYTHON'), '/usr/bin/python3', shutil.which('python3'), sys.executable):
        if p and p not in seen and os.path.exists(p):
            seen.append(p)
            if subprocess.call([p, '-c', 'import numpy'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
                return p
    return seen[0]


PY = find_python()


held = []       # one listening-to-nothing socket per block taken, for as long as this runs: another run.py sees it


def port_block(i):
    """100 free ports of the suite's own. Below 32768, where Linux takes the ports of outgoing connections
    from: one of those on a port keeps a server off it, 60 s longer than it lasts."""
    for k in range(47):
        base = 28000 + 100 * ((i + k * 7) % 47)
        mark = socket.socket()
        try:
            mark.bind(('127.0.0.1', base + 99))
            for off in (0, 34, 70, 79, 80, 81, 91, 92):
                with socket.socket() as s:
                    s.bind(('127.0.0.1', base + off))
            held.append(mark)
            return base
        except OSError:
            mark.close()
            continue
    sys.exit('no free block of ports in 28000-32700')


def live_from_here():
    """heimdall / kraken_doa running from this checkout: a build would replace their files."""
    found = []
    try:
        pids = [p for p in os.listdir('/proc') if p.isdigit()]
    except OSError:
        return found
    for p in pids:
        try:
            exe = os.readlink('/proc/%s/exe' % p)
        except OSError:
            continue
        if exe.startswith(ROOT + os.sep) and os.path.basename(exe).split(' ')[0] in ('heimdall', 'kraken_doa'):
            found.append('%s (pid %s)' % (os.path.basename(exe), p))
    return found


class Run:
    def __init__(self, suites, args):
        self.args = args
        self.out = args.out
        self.todo = suites
        self.names = {s['name'] for s in suites}
        self.res = {}
        self.free = args.jobs
        self.cv = threading.Condition()
        self.procs = {}
        self.blocks = {}

    def cores(self, s):
        c = s.get('cores', 1)
        return self.args.jobs if c == 'all' else min(int(c), self.args.jobs)

    def one(self, s):
        name, t0 = s['name'], time.time()
        d = os.path.join(self.out, name)
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        why = missing(s)
        if why:
            return self.done(s, SKIP, [], ['SKIP %s: %s' % (name, why)], t0)
        env = dict(os.environ, KT_ROOT=ROOT, KT_OUT=d, KT_JOBS=str(self.cores(s)), KT_PORT=str(self.blocks[name]),
                   KT_PYTHON=PY, PYTHONDONTWRITEBYTECODE='1', PYTHONUNBUFFERED='1',
                   KRAKEN_DOA_LOAD_LEVEL='0')   # (a machine this busy: kraken_doa would slow down what is tested)
        cmd = [PY if c == 'python3' else c for c in s['cmd']]
        log = os.path.join(d, 'log.txt')
        fails, skips = [], []
        with open(log, 'wb') as f:
            p = subprocess.Popen(cmd, cwd=os.path.join(SUITES, name), env=env, stdout=f, stderr=subprocess.STDOUT,
                                 stdin=subprocess.DEVNULL, start_new_session=True)
            self.procs[name] = p
            try:
                rc = p.wait(timeout=s.get('timeout_s', 300))
            except subprocess.TimeoutExpired:
                self.kill(p)
                rc = -1
                fails.append('FAIL %s: over its time limit of %d s' % (name, s.get('timeout_s', 300)))
            finally:
                self.procs.pop(name, None)
        n = 0
        with open(log, errors='replace') as f:
            for line in f:
                line = line.rstrip('\n')
                if line.startswith('PASS '):
                    n += 1
                elif line.startswith('FAIL '):
                    fails.append(line)
                elif line.startswith('SKIP '):
                    skips.append(line)
        # an exit code and the lines must tell the same story
        if rc == 0 and not fails and n == 0 and not skips:
            fails.append('FAIL %s: ended without a single PASS line' % name)
        if rc not in (0, SKIP) and not fails:
            fails.append('FAIL %s: exit code %d (see %s)' % (name, rc, log))
        self.done(s, 1 if fails else (SKIP if rc == SKIP or n == 0 else 0), fails, skips, t0, n)

    @staticmethod
    def kill(p):
        # its own session: only what this suite started
        for sig in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(p.pid, sig)
            except ProcessLookupError:
                return
            try:
                p.wait(timeout=8)
            except subprocess.TimeoutExpired:
                continue

    def done(self, s, rc, fails, skips, t0, n=0):
        dt = time.time() - t0
        with self.cv:
            self.res[s['name']] = (rc, fails, skips, dt, n)
            word = {0: paint('32', 'ok  '), SKIP: paint('33', 'skip')}.get(rc, paint('31;1', 'FAIL'))
            print('%s  %-22s %5d checks %7.1f s  %s' % (word, s['name'], n, dt, s['title']), flush=True)
            for x in (fails + skips)[:12]:
                print('        ' + x[:300], flush=True)
            if len(fails) + len(skips) > 12:
                print('        ... %d more in the log' % (len(fails) + len(skips) - 12), flush=True)

    def thread(self, s):
        try:
            self.one(s)
        except Exception as e:  # a broken suite must not hang the run
            self.done(s, 1, ['FAIL %s: runner: %r' % (s['name'], e)], [], time.time())
        with self.cv:
            self.free += self.cores(s)
            self.cv.notify_all()

    def go(self):
        for i, s in enumerate(self.todo):
            self.blocks[s['name']] = port_block(i)
        waiting = list(self.todo)
        threads = []
        try:
            while waiting:
                with self.cv:
                    pick = None
                    for s in waiting:
                        ready = all(a in self.res for a in s.get('after', []) if a in self.names)
                        if ready and self.cores(s) <= self.free:
                            pick = s
                            break
                    if pick is None:
                        if self.free == self.args.jobs and not any(t.is_alive() for t in threads):
                            sys.exit('suites wait for each other: %s' % [w['name'] for w in waiting])
                        self.cv.wait(5)
                        continue
                    waiting.remove(pick)
                    self.free -= self.cores(pick)
                t = threading.Thread(target=self.thread, args=(pick,))
                t.start()
                threads.append(t)
            for t in threads:
                t.join()
        except KeyboardInterrupt:
            for p in list(self.procs.values()):
                self.kill(p)
            print('stopped')
            sys.exit(130)
        return self.res


def build(args, suites):
    want = set()
    for s in suites:
        want.update(s.get('build', []))
    if args.no_build or not want:
        return
    live = live_from_here()
    if live:
        sys.exit('This checkout is running: %s. Stop it first, or use --no-build.' % ', '.join(live))
    for app in ('heimdall_v2', 'kraken_doa_v2'):
        if app not in want:
            continue
        t0 = time.time()
        log = os.path.join(args.out, 'build-%s.txt' % app)
        with open(log, 'wb') as f:
            rc = subprocess.call(['make', '-C', os.path.join(ROOT, app), '-j%d' % args.jobs], stdout=f,
                                 stderr=subprocess.STDOUT)
        if rc:
            with open(log, errors='replace') as f:
                lines = f.read().splitlines()
            print('\n'.join([x for x in lines if 'error' in x.lower()][:15] or lines[-15:]))
            sys.exit('%s does not build here (%s)' % (app, log))
        print('%s  %-22s %21.1f s' % (paint('32', 'ok  '), 'build ' + app, time.time() - t0), flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('tier', nargs='?', choices=TIERS, default=None)
    ap.add_argument('-k', metavar='NAME', action='append', default=[], help='only suites whose name contains NAME')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--no-build', action='store_true', help='test the executables as they are')
    ap.add_argument('--out', default=os.path.join(ROOT, 'tests', 'out'), help='logs and scratch files (tests/out)')
    ap.add_argument('-j', '--jobs', type=int, default=max(1, (os.cpu_count() or 2) - 1))
    args = ap.parse_args()
    args.out = os.path.abspath(args.out)
    suites = load()
    if args.k:
        suites = [s for s in suites if any(k in s['name'] for k in args.k)]
    if args.tier or not args.k:
        top = TIERS.index(args.tier or 'quick')
        suites = [s for s in suites if TIERS.index(s['tier']) <= top]
    if args.list:
        for s in suites:
            print('%-7s %-22s %s' % (s['tier'], s['name'], s['title']))
        return 0
    if not suites:
        sys.exit('no such suite')
    os.makedirs(args.out, exist_ok=True)
    t0 = time.time()
    build(args, suites)
    # the final tier's builds run after everything else has had the machine
    suites.sort(key=lambda s: (TIERS.index(s['tier']), s['name']))
    res = Run(suites, args).go()
    bad = [n for n, r in res.items() if r[0] not in (0, SKIP)]
    skipped = [n for n, r in res.items() if r[0] == SKIP]
    print('\n%d suites, %d checks, %d failed%s, %.0f s - logs in %s' % (
        len(res), sum(r[4] for r in res.values()), len(bad),
        ', %d SKIPPED (%s)' % (len(skipped), ', '.join(sorted(skipped))) if skipped else '', time.time() - t0, args.out))
    if bad:
        print(paint('31;1', 'FAILED: ' + ', '.join(sorted(bad))))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
