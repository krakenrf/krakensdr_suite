#!/usr/bin/env python3
"""The decoder plugins on input as it comes off the air: every plugin built with ASan + UBSan and
libstdc++'s assertions, then
  cases/...    inputs that once broke a parser (cases/<id>.txt)
  parser/<id>  a plugin's parsers fed seeded, mutated bytes behind the checksum (fuzz/<id>.cpp)
  signal/<signal>/<damage>  test signals damaged (signals.py), over the live pipe (pipe.py)
  file-nan/<id>  a float recording with NaN / inf in it
A check fails on a sanitizer report, a crash, a hang (CPU time, not the clock) and on anything the
plugin says that breaks what the SDK promises.

run.py [WORD...]: only the checks whose name contains one of the words.
KT_ROBUST_ROUNDS=N: N times the parser inputs, KT_ROBUST_SEED=N: other random input."""
import concurrent.futures as cf
import fcntl
import glob
import json
import multiprocessing as mp
import os
import re
import shutil
import subprocess
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import numpy as np    # noqa: E402

import pipe           # noqa: E402
import signals as sg  # noqa: E402

ROOT, OUT = os.environ['KT_ROOT'], os.environ['KT_OUT']
JOBS = int(os.environ.get('KT_JOBS', '4'))
PY = os.environ.get('KT_PYTHON', sys.executable)
ROUNDS = float(os.environ.get('KT_ROBUST_ROUNDS', '1'))
SEED = int(os.environ.get('KT_ROBUST_SEED', '0'))
CACHE = os.environ.get('KT_SIGNAL_CACHE') or os.path.expanduser('~/.cache/kraken_tests/signals')
WORDS = sys.argv[1:]
K = os.path.join(ROOT, 'kraken_doa_v2')
TREE = os.path.join(OUT, 'tree')
P = os.path.join(TREE, 'plugins')
SAN = '-fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS'
# (the Makefile's flags, -O1 and the sanitizers instead of -O3)
FLAGS = ('-std=c++20 -O1 -g1 -fno-omit-frame-pointer -fno-math-errno -fcx-fortran-rules -pthread -w -march=native '
         '-Isdk -Ilib -I../external/pffft -isystem ../liquid-dsp/build-kraken/include ' + SAN)

# parser inputs per target: about 2 - 10 s of CPU each
RUNS = {}
RUNS_DEFAULT = 3000

ALL = ['clean', 'dropouts', 'bursts', 'weak', 'jumps', 'cut', 'overlay', 'rate', 'levels', 'flips', 'blocks', 'ops',
       'reset', 'noise']
SOME = ['clean', 'dropouts', 'jumps', 'levels', 'ops']
# signal: (damages, seconds of it or None, made here when no other suite has it in the cache)
SIGNALS = {
    'acars-three-aircraft': (ALL, None, True),
    'aero-p600-ges': (ALL, None, True),
    'ais-four-ships': (ALL, None, True),
    'aprs-three-stations': (ALL, None, True),
    'beacon121-squelch': (['clean', 'jumps', 'levels', 'ops'], None, True),
    'beacon406-five': (SOME, None, True),
    'flex-four-speeds': (ALL, None, True),
    'ils-two-vors': (ALL, None, True),
    'inmarsat-c-ncs-safetynet': (ALL, None, True),
    'm17-late-encrypted-packet': (ALL, None, True),
    'morse-ardf-sprint': (SOME, 30, True),
    'mpt1327-two-sites': (ALL, None, True),
    'nxdn-two-units': (ALL, None, True),
    'p25p2-site-two-timeslots': (ALL, None, True),
    'pocsag-three-rates': (ALL, None, True),
    'radiosonde-rs41-m20': (ALL, None, True),
    'v23-telemetry-rtu': (ALL, None, True),
    'wildlife-five': (SOME, None, True),
    'ysf-three-radios': (ALL, None, True),
    'aero-c8400-voice': (SOME, None, False),
    'dmr-repeater-and-direct': (ALL, None, False),
    'dstar-two-radios': (ALL, None, False),
    'p25-three-units': (ALL, None, False),
    'tetra-two-cells': (ALL, None, False),
    'vdl2-three-aircraft': (ALL, None, False),
    'aero-band-all-channels': (['levels'], 12, False),
    'analog-ids-six': (SOME, 12, False),
    'analogtv-pal-testcard': (SOME, None, False),
    'adsb-six-aircraft': (SOME, None, False),
    'cells-two-lte': (['dropouts', 'levels'], None, False),
    'dab-sfn-three': (SOME, None, False),
    'dme-two-beacons': (SOME, None, False),
    'dtv-dvbt-paths': (SOME, None, False),
    'flarm-six': (SOME, None, False),
    'gnss-cw-jammer': (['levels'], 4, False),
    'ism-six-devices': (['clean', 'dropouts'], None, False),
    'lora-eu868': (['clean', 'dropouts'], None, False),
    'radar-three': (SOME, None, False),
    'rds-two-stations': (SOME, None, False),
    'ssr1030-four': (SOME, None, False),
    'tempest-1024x768': (['dropouts', 'levels'], None, False),
    'uat-five': (SOME, None, False),
}
# nothing to report in the clean signal's part played here
NO_VALID = {'gnss-cw-jammer', 'tempest-1024x768'}
CPU_LIMIT = 900   # seconds of CPU a signal may take in the sanitizer build (they take up to 30)


def san_report(text):
    """What a sanitizer (or the fuzz host) said, and the first plugin line on the stack."""
    what = re.search(r'BROKEN PROMISE.*|runtime error: .*|.*Assertion .*|terminate called.*|ERROR: \w+Sanitizer: \S+', text)
    what = what.group(0)[:260] if what else ' '.join(text.split())[-260:]
    for fn, where in re.findall(r'^\s*#\d+ \S+ in (.*?) (\S+:\d+)', text, re.M):
        if not re.search(r'/c\+\+/|libsanitizer|/sysdeps/|^nptl|^stdlib|^csu|\.\./', where):
            return '%s at %s, %s' % (what, where, fn[:80])
    return what


# ---- build --------------------------------------------------------------------
def compiler():
    cxx = os.environ.get('CXX', 'g++')
    return 'ccache ' + cxx if shutil.which('ccache') and 'ccache' not in cxx else cxx


def build_plugins():
    """A copy of the plugins with their own Makefile and the sanitizers. {id: why not} of those that don't build."""
    skip = shutil.ignore_patterns('build', '__pycache__', 'testsignals.json')
    for d in ('plugins', 'include', 'src', 'external', 'win', 'mac'):
        if os.path.isdir(os.path.join(K, d)):
            shutil.copytree(os.path.join(K, d), os.path.join(TREE, d), ignore=skip)
    shutil.copy2(os.path.join(K, 'liquid.mk'), TREE)
    if os.path.isdir(os.path.join(K, 'liquid-dsp')):
        shutil.copytree(os.path.join(K, 'liquid-dsp'), os.path.join(TREE, 'liquid-dsp'), symlinks=True)
    log = os.path.join(OUT, 'build.log')
    with open(log, 'wb') as f:
        subprocess.run(['make', '-C', P, '-k', '-j%d' % JOBS, 'CXX=' + compiler(), 'CXXFLAGS=' + FLAGS,
                        'PFFFT_CFLAGS=-O1 -g1 -march=native ' + SAN], stdout=f, stderr=subprocess.STDOUT)
    return {p: 'does not build with the sanitizers, see %s' % log for p in plugin_ids()
            if not os.path.exists(exe(p))}


def plugin_ids():
    return sorted(os.path.basename(os.path.dirname(f)) for f in glob.glob(os.path.join(K, 'plugins', '*', 'decoder.cpp')))


def exe(p):
    return os.path.join(P, p, 'build', 'decoder')


def harnesses():
    """{id: source}. ism and flarm (their own GPL licences) keep theirs in their own folders."""
    h = {os.path.basename(f)[:-4]: f for f in glob.glob(os.path.join(HERE, 'fuzz', '*.cpp'))}
    h.update({os.path.basename(f)[5:-4]: f for f in glob.glob(os.path.join(K, 'plugins', '*', 'tools', 'fuzz_*.cpp'))})
    return dict(sorted(h.items()))


def fuzz_exe(t):
    return os.path.join(OUT, 'kt_fuzz_' + t)


def build_harness(t):
    src = harnesses()[t]
    with open(src) as f:
        inside = set(re.findall(r'^#include "%s/(\w+)\.cpp"' % t, f.read(), re.M)) | {'decoder', 'plugin_host'}
    objs = [o for o in sorted(glob.glob(os.path.join(P, t, 'build', 'obj', '*.o'))) if os.path.basename(o)[:-2] not in inside]
    cmd = compiler().split() + FLAGS.split() + ['-I.', '-I' + t, '-I' + os.path.join(HERE, 'fuzz')]
    r = subprocess.run(cmd + ['-c', src, '-o', fuzz_exe(t) + '.o'], cwd=P, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode == 0:
        r = subprocess.run(compiler().split()[-1:] + SAN.split() + ['-pthread', '-o', fuzz_exe(t), fuzz_exe(t) + '.o'] + objs +
                           ['lib/build/libkrakendig.a', '../liquid-dsp/build-kraken/libliquid.a', '-ldl', '-lm'], cwd=P,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode:
        m = re.search(r'.*(?:error|undefined reference).*', r.stdout.decode(errors='replace'))
        return 'does not build: ' + (m.group(0)[-300:] if m else 'exit %d' % r.returncode)
    return ''


# ---- the parsers ----------------------------------------------------------------
def write_inputs(kind):
    """corpus/<id>.txt (seeds), cases/<id>.txt (once broke something): lines NAME HEX -> {id: [(name, file)]}"""
    out = {}
    for src in glob.glob(os.path.join(HERE, kind, '*.txt')):
        t = os.path.basename(src)[:-4]
        d = os.path.join(OUT, kind, t)
        os.makedirs(d)
        with open(src) as f:
            rows = [l.split() for l in f if l.strip() and l[0] != '#']
        for n, h in rows:
            with open(os.path.join(d, n), 'wb') as f:
                f.write(bytes.fromhex(h))
            out.setdefault(t, []).append((n, os.path.join(d, n)))
    return out


def run_harness(name, t, args):
    last = os.path.join(OUT, re.sub(r'\W', '_', name) + '.last')
    try:
        r = subprocess.run([fuzz_exe(t)] + args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=1200,
                           env=dict(os.environ, **pipe.SAN_ENV, FUZZ_LAST=last))
    except subprocess.TimeoutExpired:
        return name, 'still running after 20 minutes'
    if r.returncode:
        return name, 'exit %d, %s [input: %s]' % (r.returncode, san_report(r.stderr.decode(errors='replace')), last)
    if os.path.exists(last):
        os.unlink(last)
    return name, ''


# ---- signals --------------------------------------------------------------------
def signal(sid, make):
    """The path of a test transmission (without extension) and what holds it, from the cache or made here."""
    for d in sorted(glob.glob(os.path.join(CACHE, sid + '-*'))):
        if re.fullmatch(re.escape(sid) + '-[0-9a-f]{12}', os.path.basename(d)) and os.path.exists(os.path.join(d, sid + '.json')):
            f = open(os.path.join(d, 'lock'), 'a')   # (the decoders suite deletes old ones)
            fcntl.flock(f, fcntl.LOCK_SH)
            if os.path.exists(os.path.join(d, sid + '.json')):
                return os.path.join(d, sid), f
            f.close()
    d = os.path.join(OUT, 'signals')
    if make and not os.path.exists(os.path.join(d, sid + '.json')):
        os.makedirs(d, exist_ok=True)
        pl = os.path.join(K, 'plugins')
        subprocess.run([PY, '-I', os.path.join(pl, 'sdk', 'tools', 'make_testsignal.py'), sid, '--plugins', pl, '--cache', d,
                        '--lat', '-36.85', '--lon', '174.76'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return (os.path.join(d, sid), None) if os.path.exists(os.path.join(d, sid + '.json')) else (None, None)


def random_sizes(r):
    while True:
        u = r.random()
        yield int(r.integers(0, 4)) if u < 0.2 else int(r.integers(1, 3000)) if u < 0.8 else int(r.integers(1, 65536))


def ops(p, r, x, inf, rf):
    """Retunes, resets, options (declared and nonsense values), a moved station, dropped samples in the middle."""
    n, i, declared = x.shape[1], 0, inf.get('options', [])
    odd = ['', '0', '1', '-1', '9' * 20, 'nan', '1e308', 'abc', '%s%n', 'a' * 5000, '\u00ff,;=|', '-0.0001', '2147483648', '1,2,3']
    while i < n:
        w = int(r.integers(1, max(2, n // 25)))
        if not p.feed(x[:, i:i + w]):
            return
        i += w
        u = r.random()
        if u < 0.3:
            p.send(pipe.RESET)
        elif u < 0.8 and declared:
            o = declared[int(r.integers(len(declared)))]
            c = [z.split('=')[0] for z in o.get('choices', '').split('|')] if '=' in o.get('choices', '') else []
            p.option(o['key'], str(r.choice(c)) if c and r.random() < 0.8 else str(r.choice(odd)))
        elif u < 0.87:
            p.send(pipe.RF, [b'', b'1e9', b'%.1f' % rf, b'nan', b'1'][int(r.integers(5))])
        elif u < 0.92:
            p.send(pipe.STATION, [b'', b'-90,180', b'0,0', b'91,3'][int(r.integers(4))])
        elif u < 0.96:
            if inf.get('gaps'):
                p.send(pipe.GAP, int(r.choice([1, 1000, p.rate * 2, p.rate * 600])).to_bytes(8, 'little'))
        else:
            p.send(pipe.CAL, bytes([int(r.integers(2))]))


def reset_twice(p, x):
    """The signal, a retune, the signal again: as much of it is decoded, with times after the retune."""
    end = x.shape[1] / p.rate

    def spans(msgs):
        v = [b.split(b'\0')[:2] for k, b in msgs if k == 18 and b] + [b.split(b'\0')[2:4] for k, b in msgs if k == 30]
        return [(float(a), float(b)) for a, b in v]
    p.feed(x)
    p.sync(CPU_LIMIT)
    k = len(p.msgs)
    p.send(pipe.RESET)
    p.feed(x)
    p.sync(CPU_LIMIT)
    a, b = spans(p.msgs[:k]), spans(p.msgs[k:])
    off = [s for s in b if s[0] < end - 1.5 or s[1] > 2 * end + 1]
    if off:
        p.bad.append(('after a reset', 'a span %.2f .. %.2f s, the signal is at %.2f .. %.2f s' % (*off[0], end, 2 * end)))
    elif abs(len(a) - len(b)) > max(2, 0.2 * len(a)):
        p.bad.append(('after a reset', '%d frames / talkers instead of %d' % (len(b), len(a))))


def one_signal(sid, damage):
    name = 'signal/%s/%s' % (sid, damage)
    path, held = signal(sid, False)
    with open(path + '.json') as f:
        pid = json.load(f)['decoder']
    inf = pipe.info(exe(pid))
    r = np.random.default_rng([zlib.crc32(name.encode()), SEED])
    x, fs, sc = sg.load(path, inf, seconds=SIGNALS[sid][1], seed=1)
    err = os.path.join(OUT, re.sub(r'\W', '_', name) + '.err')
    p = pipe.Pipe(exe(pid), fs, inf, err)
    p.send(pipe.RF, b'%.1f' % sc['rf_hz'])
    p.send(pipe.STATION, b'10.0,20.0')
    p.send(pipe.VOICE_WANTED, b'\1')
    p.option('verbose', '1')
    p.option('log_raw', '1')
    for k, v in sg.options(sc, pid):
        p.option(k, v)
    if damage == 'blocks':
        p.feed(x, random_sizes(r))
    elif damage == 'ops':
        ops(p, r, x, inf, sc['rf_hz'])
    elif damage == 'reset':
        reset_twice(p, x)
    elif damage == 'noise':
        p.feed(sg.noise(r, x.shape[0], x.shape[1], 0.05))
    else:
        p.feed(sg.DAMAGE[damage](r, x, fs))
    rc = p.close(CPU_LIMIT)
    if held:
        held.close()
    if rc == 'hang':
        return name, 'hangs (%.0f s of CPU)' % p.cpu_used
    if rc:
        with open(err, errors='replace') as f:
            return name, 'exit %s, %s' % (rc, san_report(f.read()))
    if damage == 'ops':   # (an option set to "nan" may be shown as it is)
        p.bad = [b for b in p.bad if b[0] != 'nan / inf in text']
    if p.bad:
        return name, '%d broken promises, first: %s: %s' % (len(p.bad), *p.bad[0])
    n = p.count(18) + p.count(30)
    if damage == 'clean' and not n and sid not in NO_VALID:
        return name, 'nothing decoded'
    if damage == 'noise' and n:
        return name, '%d frames / talkers in pure noise: %s' % (n, '; '.join(p.text()[:6])[:400])
    os.unlink(err)
    return name, ''


def file_nan(pid):
    """--file: a float recording with holes of NaN and inf in it."""
    name = 'file-nan/' + pid
    inf = pipe.info(exe(pid))
    fs = float(inf.get('sample_rate') or max(48000, inf.get('min_vfo_rate') or 0))
    r = np.random.default_rng([zlib.crc32(name.encode()), SEED])
    x = sg.noise(r, 1, int(min(fs * 3, 1.5e6)), 0.1)[0]
    for v in (np.nan, np.inf, -np.inf):
        for k in r.integers(0, len(x), 6):
            x[k:k + int(r.integers(1, 400))] = complex(v, v)
    f = os.path.join(OUT, 'holes_%s.cf32' % pid)
    x.tofile(f)
    try:
        p = subprocess.run([exe(pid), '--file', f, '--rate', '%g' % fs, '--format', 'cf32'], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=900, env=dict(os.environ, **pipe.SAN_ENV))
    except subprocess.TimeoutExpired:
        return name, 'still running after 15 minutes'
    os.unlink(f)
    if p.returncode:
        return name, 'exit %d, %s' % (p.returncode, san_report(p.stderr.decode(errors='replace')))
    out = p.stdout.decode(errors='replace')
    m = [l for l in out.split('\n') if pipe.NUMWORD.search(l)]
    return name, 'says ' + m[0][:200] if m else ''


# ---- run -------------------------------------------------------------------------
def wanted(name):
    return not WORDS or any(w in name for w in WORDS)


def main():
    count = {'PASS': 0, 'FAIL': 0, 'SKIP': 0}

    def say(name, why, kind=None):
        kind = kind or ('FAIL' if why else 'PASS')
        count[kind] += 1
        print('%s %s%s' % (kind, name, ': ' + why if why else ''), flush=True)

    broken = build_plugins()
    for p in plugin_ids():
        if p in broken:
            say('build/' + p, broken[p])
    if len(broken) == len(plugin_ids()):
        return 1
    corpus, cases = write_inputs('corpus'), write_inputs('cases')
    targets = [t for t in harnesses() if t not in broken and
               (wanted('parser/' + t) or any(wanted('cases/%s/%s' % (t, n)) for n, _ in cases.get(t, [])))]
    with cf.ThreadPoolExecutor(JOBS) as ex:
        built = {t: why for t, why in zip(targets, ex.map(build_harness, targets))}
        jobs = []
        for t, why in built.items():
            if why:
                say('build/fuzz-' + t, why)
                continue
            for n, f in cases.get(t, []):
                if wanted('cases/%s/%s' % (t, n)):
                    jobs.append(ex.submit(run_harness, 'cases/%s/%s' % (t, n), t, [f]))
            if wanted('parser/' + t):
                jobs.append(ex.submit(run_harness, 'parser/' + t, t, ['--run', str(int(RUNS.get(t, RUNS_DEFAULT) * ROUNDS)), str(SEED + 1)] +
                                      [f for _, f in corpus.get(t, [])]))
        for j in cf.as_completed(jobs):
            say(*j.result())
        # the signals nobody has made yet
        sigs = [s for s in SIGNALS if any(wanted('signal/%s/%s' % (s, d)) for d in SIGNALS[s][0])]
        made = dict(zip(sigs, ex.map(lambda s: signal(s, SIGNALS[s][2]), sigs)))
    todo = []
    for s in sigs:
        path, held = made[s]
        if not path:
            if SIGNALS[s][2]:
                say('signal/' + s, 'its generator made no signal')
            else:
                say('signal/' + s, 'not in %s (the decoders suite makes it)' % CACHE, 'SKIP')
            continue
        with open(path + '.json') as f:
            pid = json.load(f)['decoder']
        if pid in broken:
            continue
        todo += [(one_signal, s, d) for d in SIGNALS[s][0] if wanted('signal/%s/%s' % (s, d))]
    todo += [(file_nan, p) for p in plugin_ids() if p not in broken and wanted('file-nan/' + p)]
    with cf.ProcessPoolExecutor(JOBS, mp_context=mp.get_context('fork')) as ex:
        jobs = {ex.submit(*t): t for t in todo}
        for j in cf.as_completed(jobs):
            try:
                say(*j.result())
            except Exception as e:   # noqa: BLE001  (a check that can't tell is no pass)
                say('/'.join(str(v) for v in jobs[j][1:]), 'the check itself failed: %r' % e)
    for _, held in made.values():
        if held:
            held.close()
    for d in ('tree', 'signals'):
        if not count['FAIL']:
            shutil.rmtree(os.path.join(OUT, d), ignore_errors=True)
    print('%(PASS)d passed, %(FAIL)d failed, %(SKIP)d skipped' % count)
    return 1 if count['FAIL'] else 0 if count['PASS'] else 77


if __name__ == '__main__':
    sys.exit(main())
