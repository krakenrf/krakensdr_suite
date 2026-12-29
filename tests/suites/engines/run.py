#!/usr/bin/env python3
"""The offline validators that live beside the engines: the mobile DF heat map (C++ and its JavaScript
port), range and path loss (the page's code), road data (importer and reader), heimdall's conversion
and per-bin equalizer design.

    run.py [WORD ...]      only the checks whose name contains one of the words"""
import concurrent.futures
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'lib'))
import node18

ROOT = os.environ.get('KT_ROOT') or os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
OUT = os.environ.get('KT_OUT') or os.path.join(ROOT, 'tests', 'out', 'engines')
JOBS = int(os.environ.get('KT_JOBS', '4'))
PY = os.environ.get('KT_PYTHON', sys.executable)
CXX = os.environ.get('CXX', 'g++')
K, H = os.path.join(ROOT, 'kraken_doa_v2'), os.path.join(ROOT, 'heimdall_v2')
NODE = node18.find()
os.makedirs(OUT, exist_ok=True)


def run(cmd, cwd, env=None, sec=1500):
    r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                       env=dict(os.environ, **(env or {})), timeout=sec)
    return r.returncode, r.stdout.decode(errors='replace')


def compile(name, cwd, args):
    exe = os.path.join(OUT, 'kt_' + name)
    rc, text = run([CXX, '-std=c++20'] + args.split() + ['-o', exe], cwd)
    if rc:
        raise RuntimeError('does not build: ' + text[-900:])
    return exe


ROADS = 'src/roads_file.cpp src/roads_preamble.cpp -lz -pthread'
SHIPPED = '-O3 -ffast-math -fno-finite-math-only -march=native -Iinclude '   # (kraken_doa's: the engine is judged as it is built)
PROGRAMS = {
    # (-O2: compared with the JavaScript to a cell; -ffast-math rounds a window's step the other way at a tie)
    'rdf_cmp': (K, '-O2 -Iinclude tools/rdf_cmp.cpp src/rdf_engine.cpp'),
    'rdf_sim': (K, SHIPPED + 'tools/rdf_sim.cpp src/rdf_engine.cpp'),
    'north_seam': (K, SHIPPED + '%s/north_seam.cpp src/rdf_engine.cpp' % HERE),
    'roads_check': (K, '-O2 -Iinclude tools/roads_check.cpp ' + ROADS),
    'roads_import': (K, '-O2 -Iinclude %s/roads/imp_main.cpp src/roads_import.cpp src/osm_pbf.cpp src/utils/platform.cpp '
                        'src/utils/fs_compat.cpp %s' % (HERE, ROADS)),
    'fast_log': (K, SHIPPED + 'tools/fast_log_test.cpp'),
    'per_bin_design': (H, '-O3 -Isrc/dsp tools/per_bin_design/per_bin_design_test.cpp src/dsp/per_bin_wls.cpp'),
}


def program(name):
    return compile(name, *PROGRAMS[name])


def judged(cmd, cwd, env=None):
    """A validator that prints 'ok ' / 'PASS ' and 'FAIL ' lines: (count passed, what failed)"""
    rc, text = run(cmd, cwd, env)
    failed = re.findall(r'^FAIL.*', text, re.M)
    n = len(re.findall(r'^(?:ok|PASS)\s', text, re.M))
    if rc and not failed:
        failed = ['exit code %d: %s' % (rc, text[-600:])]
    if not rc and not n:
        failed = ['checked nothing: ' + text[-300:]]
    return n, failed


def js(script, *args):
    def f():
        n, failed = judged(NODE + [os.path.join('tools', script)] + list(args), K)
        return '%d checks' % n, failed
    return f


def replay(parts):
    def f():
        n, failed = judged(NODE + ['tools/replay_validate.mjs', '--cpp', EXES['rdf_cmp'].result(), '--only', parts], K, {'TMPDIR': OUT})
        return '%d checks' % n, failed
    return f


def drives():
    """16 simulated drives of 10 minutes (the same ones each time)"""
    texts = [DRIVES[seed].result()[1] for seed in DRIVES]
    rows = [(float(m), bool(o), abs(float(a) - float(b))) for t in texts for m, o, a, b in re.findall(
        r'error: this +(\d+) m \(r95 +\d+ m(, inside)?.*?offset true +([+-][\d.]+) est +([+-][\d.]+)', t)]
    if len(rows) != 16:
        return '', ['%d drives instead of 16: %s' % (len(rows), texts[0][-300:])]
    mid = [sorted(r[k] for r in rows)[8] for k in (0, 2)]
    inside = sum(r[1] for r in rows)
    what = 'median error %.0f m, %d of 16 inside the 95 %% region, array offset within %.1f deg' % (mid[0], inside, mid[1])
    return what, [what] if mid[0] > 250 or inside < 14 or mid[1] > 2.5 else []


def roads(test):
    def f():
        work = os.path.join(OUT, test)
        rc, text = run([PY, '-B', os.path.join(HERE, 'roads', test + '.py')], OUT, {
            'IMP': EXES['roads_import'].result(), 'CHECK': EXES['roads_check'].result(), 'WORK': work})
        m = re.search(r'^%s: (\d+) checks' % test, text, re.M)
        failed = re.findall(r'^FAIL.*', text, re.M)
        return '%s checks' % (m and m.group(1)), failed or ([text[-600:]] if rc or not m else [])
    return f


def exits_0(name):
    def f():
        rc, text = run([program(name)], OUT)
        return '', [] if rc == 0 else re.findall(r'^.*(?:FAIL|fail|BAD).*', text, re.M) or [text[-500:]]
    return f


def convert_blocks():
    with open(os.path.join(H, 'src', 'sdr', 'sdr_pipeline.cpp'), encoding='utf-8') as f:
        m = re.search(r'^// CONVBLK-BEGIN.*?^// CONVBLK-END', f.read(), re.S | re.M)
    inc = os.path.join(OUT, 'convblk.inc')
    with open(inc, 'w', encoding='utf-8') as f:
        f.write(m.group(0) + '\n')
    exe = os.path.join(OUT, 'kt_convert_blocks')
    rc, text = run([CXX, '-O3', '-march=native', '-fno-math-errno', '-fcx-fortran-rules', '-std=c++20', '-DCONVBLK_INC="%s"' % inc,
                    '-o', exe, 'tools/convert_blocks/convert_blocks_test.cpp'], H)
    if not rc:
        rc, text = run([exe], OUT)
    return '', ([l for l in text.split('\n') if l.strip() and ' identical ' not in l][:4] or [text[-600:]]) if rc else []


TESTS = [('road tags', roads('t_tags')), ('road shapes', roads('t_shapes')),
         ('turn restrictions', roads('t_restr')), ('a town: nearest, searches, damaged queries', roads('t_town')),
         ('heat map across north', exits_0('north_seam')), ('fast_log2', exits_0('fast_log')), ('block-wise conversion', convert_blocks), ('per-bin equalizer design', exits_0('per_bin_design')),
         ('drive simulations', drives)]
JS = [('log replay: a 120 km drive = the C++ engine', replay('5')), ('log replay: a 120 km drive', replay('3')),
      ('log replay: log formats, damaged files, = the C++ engine', replay('1,2,4')), ('the record gates and the recorded rows = the C++ engine', replay('6')), ('range from signal strength', js('range_validate.mjs')),
      ('path loss', js('pathloss_validate.mjs', '--no-refs')),
      ('a phone\'s gyroscope and the GPS course: simulated drives', js('phone_gyro_test.mjs'))]


def one(t):
    try:
        return (t[0],) + t[1]()
    except Exception as e:
        return t[0], '', ['%s: %s' % (type(e).__name__, e)]


if sys.argv[1:]:
    JS, TESTS = [[t for t in ts if any(w in t[0] for w in sys.argv[1:])] for ts in (JS, TESTS)]
bad = 0
if not NODE:
    for name, _f in JS:
        print('SKIP %s: %s' % (name, node18.WHY))
with concurrent.futures.ThreadPoolExecutor(2) as builders, concurrent.futures.ThreadPoolExecutor(JOBS) as ex:
    EXES = {n: builders.submit(program, n) for n in ('rdf_cmp', 'rdf_sim', 'roads_import', 'roads_check')}
    jobs = [ex.submit(one, t) for t in (JS if NODE else [])]
    DRIVES = {} if drives not in [t[1] for t in TESTS] else {seed: ex.submit(lambda seed: run([EXES['rdf_sim'].result(), '4', '10', str(seed)], OUT), seed) for seed in (1, 2, 3, 4)}
    jobs += [ex.submit(one, t) for t in TESTS]
    for j in concurrent.futures.as_completed(jobs):
        name, what, failed = j.result()
        if failed:
            bad += 1
            print('FAIL %s: %s' % (name, re.sub(r'\s*\n\s*', ' | ', '; '.join(failed[:6]))[:1200]), flush=True)
        else:
            print('PASS %s%s' % (name, ' (%s)' % what if what else ''), flush=True)
sys.exit(1 if bad else 0)
