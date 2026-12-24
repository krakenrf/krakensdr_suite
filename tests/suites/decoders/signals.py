"""The test transmissions (plugins/*/tools/testsignals.json), generated once and kept between
runs in ~/.cache/kraken_tests/signals/<id>-<hash of what they are made from>/.

KT_SIGNAL_CACHE: another folder; KT_SIGNAL_CACHE_GB: its size limit (40; all of them take ~33)."""
import fcntl
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

from receiver import LAT, LON

CACHE = os.environ.get('KT_SIGNAL_CACHE') or os.path.expanduser('~/.cache/kraken_tests/signals')
LIMIT_GB = float(os.environ.get('KT_SIGNAL_CACHE_GB', '40'))
SPARE_GB = 10            # disk space always left free
PY = os.environ.get('KT_PYTHON', sys.executable)


def catalogue(plugins):
    out = []
    for f in sorted(glob.glob(os.path.join(plugins, '*', 'tools', 'testsignals.json'))):
        with open(f, encoding='utf-8') as fh:
            for e in json.load(fh):
                e['plugin'] = f.split(os.sep)[-3]
                e.setdefault('decoder', e['plugin'])
                out.append(e)
    return out


class Signals:
    def __init__(self, plugins):
        self.plugins = os.path.abspath(plugins)
        os.makedirs(CACHE, exist_ok=True)
        self.files, self.locks, self.wanted = {}, {}, {}
        self.mu = threading.Lock()
        self.run = os.path.join(CACHE, '.run-%d' % os.getpid())
        for d in glob.glob(os.path.join(CACHE, '.run-*')):   # left by a run that was killed
            if d == self.run or not os.path.exists('/proc/' + d.rsplit('-', 1)[1]):
                shutil.rmtree(d, ignore_errors=True)

    # --- what a transmission is made from ---
    def digest(self, path):
        if path not in self.files:
            with open(path, 'rb') as f:
                self.files[path] = hashlib.sha256(f.read()).hexdigest()
        return self.files[path]

    def inputs(self, e):
        """Every file its generator may read: the plugin's tools/, the SDK's tools, files a script
        names beside them, for a C++ generator what it includes."""
        base = os.path.join(self.plugins, e['plugin'])
        found = set(glob.glob(os.path.join(self.plugins, 'sdk', 'tools', '*.py')))
        for d, _dirs, names in os.walk(os.path.join(base, 'tools')):
            rel = os.path.relpath(d, base).split(os.sep)
            if 'build' not in rel and '__pycache__' not in rel:
                found.update(os.path.join(d, n) for n in names if n != 'testsignals.json')
        for f in [f for f in found if f.endswith('.py')]:
            with open(f, encoding='utf-8') as fh:
                for n in re.findall(r"""['"]([\w-]+\.(?:hpp|h|json|csv|txt))['"]""", fh.read()):
                    found.update(p for p in (os.path.join(base, n), os.path.join(self.plugins, 'lib', n)) if os.path.isfile(p))
        # C++: the generator, what it includes, pffft
        pffft = os.path.join(self.plugins, '..', 'external', 'pffft')
        cpp = [s[0].replace('{tools}', os.path.join(base, 'tools')) for s in e['steps'] if s[0].endswith('.cpp')]
        todo = cpp + (glob.glob(os.path.join(pffft, '*.[ch]')) if cpp else [])
        seen = set()
        while todo:
            f = os.path.normpath(todo.pop())
            if f in seen:
                continue
            seen.add(f)
            with open(f, encoding='utf-8', errors='replace') as fh:
                for n in re.findall(r'^\s*#\s*include\s+"([^"]+)"', fh.read(), re.M):
                    todo += [p for p in (os.path.join(d, n) for d in (os.path.dirname(f), base, os.path.join(self.plugins, 'sdk'), pffft))
                             if os.path.isfile(p)][:1]
        found |= seen
        return sorted(os.path.normpath(f) for f in found if os.path.isfile(f))

    def folder(self, e):
        with self.mu:
            if e['id'] not in self.wanted:
                # what the texts and the check say doesn't change the signal
                made = {k: v for k, v in e.items() if k not in ('title', 'description', 'expect', 'tol_deg')}
                h = hashlib.sha256(json.dumps([made, LAT, LON], sort_keys=True).encode())
                for f in self.inputs(e):
                    h.update(('%s %s\n' % (os.path.relpath(f, self.plugins), self.digest(f))).encode())
                self.wanted[e['id']] = os.path.join(CACHE, '%s-%s' % (e['id'], h.hexdigest()[:12]))
            return self.wanted[e['id']]

    # --- the cache; a folder in use is held by a shared lock on its file "lock" ---
    def hold(self, e):
        try:
            f = open(os.path.join(self.folder(e), 'lock'), 'a')
        except OSError:
            return None
        fcntl.flock(f, fcntl.LOCK_SH)
        if not os.path.exists(os.path.join(self.folder(e), e['id'] + '.json')):   # deleted meanwhile
            f.close()
            return None
        os.utime(self.folder(e))
        return f

    def get(self, e):
        """(its folder, the lock to close after use, seconds it took to generate); RuntimeError if it can't be made"""
        held = self.hold(e)
        if held:
            return self.folder(e), held, 0.0
        cpp = [os.path.splitext(os.path.basename(s[0]))[0] for s in e['steps'] if s[0].endswith('.cpp')]
        exe = os.path.join(self.run, 'bin', cpp[0]) if cpp else ''
        compiling = None
        if cpp:
            # one of the jobs that need a C++ generator compiles it, the others wait for that
            with self.mu:
                compiling = self.locks.setdefault(cpp[0], threading.Lock())
            compiling.acquire()
        try:
            t0 = time.time()
            work = os.path.join(self.run, e['id'])
            os.makedirs(work)
            os.makedirs(os.path.join(self.run, 'bin'), exist_ok=True)
            os.symlink(os.path.join(self.run, 'bin'), os.path.join(work, '.bin'))
            with open(os.path.join(work, 'out.txt'), 'w+b') as out:
                p = subprocess.Popen([PY, '-I', os.path.join(self.plugins, 'sdk', 'tools', 'make_testsignal.py'), e['id'],
                                      '--plugins', self.plugins, '--cache', work, '--lat', str(LAT), '--lon', str(LON)],
                                     stdout=out, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
                while compiling and p.poll() is None and not os.path.exists(exe):
                    time.sleep(0.1)
                if compiling:
                    compiling.release()
                    compiling = None
                p.wait()
                out.seek(0)
                text = out.read().decode(errors='replace')
            if p.returncode or not os.path.exists(os.path.join(work, e['id'] + '.json')):
                log = os.path.join(work, e['id'] + '.log')
                if os.path.exists(log):
                    with open(log, errors='replace') as f:
                        text += f.read()[-1500:]
                raise RuntimeError('can\'t be generated: ' + re.sub(r'\s*\n\s*', ' | ', text)[-700:])
            os.remove(os.path.join(work, '.bin'))
            took = time.time() - t0
            with open(os.path.join(work, 'took'), 'w') as f:
                f.write('%.1f' % took)
            open(os.path.join(work, 'lock'), 'w').close()
            try:
                os.rename(work, self.folder(e))
            except OSError:       # another run was first
                shutil.rmtree(work, ignore_errors=True)
            held = self.hold(e)
            if not held:
                raise RuntimeError('gone from the cache as soon as it was made')
            self.prune()
            return self.folder(e), held, took
        finally:
            if compiling:
                compiling.release()

    def prune(self):
        """Down to the limit: first what an older generator made, then what is made again fastest per byte."""
        with self.mu:
            current = set(self.wanted.values())
        items = []
        for d in glob.glob(os.path.join(CACHE, '*-*')):
            try:
                size = sum(os.path.getsize(os.path.join(d, n)) for n in os.listdir(d))
                with open(os.path.join(d, 'took')) as f:
                    took = float(f.read())
                items.append((d in current, took / max(size, 1), os.path.getmtime(d), d, size))
            except (OSError, ValueError):
                continue
        total = sum(i[4] for i in items)
        limit = min(LIMIT_GB * 1e9, total + shutil.disk_usage(CACHE).free - SPARE_GB * 1e9)
        for _cur, _rate, _t, d, size in sorted(items):
            if total <= limit:
                break
            try:
                with open(os.path.join(d, 'lock'), 'a') as f:
                    fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    shutil.rmtree(d, ignore_errors=True)
                    total -= size
            except OSError:       # in use
                continue

    def close(self):
        shutil.rmtree(self.run, ignore_errors=True)
        self.prune()
