#!/usr/bin/env python3
"""Builds and runs the C++ test programs that live beside the code they test."""
import concurrent.futures
import os
import subprocess
import sys

ROOT, OUT = os.environ['KT_ROOT'], os.environ['KT_OUT']
JOBS = int(os.environ.get('KT_JOBS', '2'))
K, H = os.path.join(ROOT, 'kraken_doa_v2'), os.path.join(ROOT, 'heimdall_v2')
CXX = os.environ.get('CXX', 'g++')

os.environ['SIGCLASS_NO_BUSY'] = '1'   # (the full tier's sigclass-rules runs it all)
RUN_ARGS = {'sigclass_rules': ['20000', '12345']}
# name, folder, compiler arguments (as in the head of each source file)
TESTS = [
    ('sigclass_rules', K, '-O2 -pthread -Iinclude tools/sigclass_rules_test.cpp src/sigclass/tracker.cpp'),
    ('geomag', K, '-O2 -Iinclude tools/geomag_test.cpp'),
    ('trunk_text', K, '-O2 -Iplugins/sdk tools/trunk_text_test.cpp'),
    ('auto_lead', K, '-O2 -Iinclude tools/auto_lead_test.cpp'),
    ('afc_mixer', K, '-O3 -ffast-math -fno-finite-math-only -march=native -Iinclude tools/afc_mixer_test.cpp'),
    ('load_rules', K, '-O2 -Iinclude tools/load_rules_test.cpp'),
    ('cross_spectra', K, '-g -O1 -fsanitize=address,undefined -Iinclude tools/cross_spectra_test.cpp'),
    ('pack16', K, '-g -O1 -fsanitize=address,undefined -Iinclude tools/pack16_test.cpp'),
    ('chunk_queue', K, '-g -O1 -fsanitize=address,undefined -Iinclude tools/chunk_queue_test.cpp'),
    ('beamformer', K, '-O2 -march=native -isystem liquid-dsp/build-kraken/include -Iinclude -Iplugins/sdk -Iexternal/pffft '
     '-IuWebSockets/src -IuWebSockets/uSockets/src -isystem /usr/include/eigen3 -isystem /usr/local/include/eigen3 tools/beamformer_test.cpp '
     + ' '.join('obj/%s.o' % o for o in ('signal_processing/beamformer', 'signal_processing/music_processor', 'signal_processing/edu_doa',
                                         'signal_processing/edu_param', 'pffft/pffft', 'pffft/pffft_common')) + ' -lpthread'),
    ('m17_coding', os.path.join(K, 'plugins'),
     '-O2 -Im17 -Ilib -Isdk m17/tests/unit.cpp m17/m17_coding.cpp lib/build/libkrakendig.a -lm -ldl'),
]


def one(t):
    name, cwd, args = t
    exe = os.path.join(OUT, 'kt_' + name)
    b = subprocess.run([CXX, '-std=c++20', '-Wall', '-Wextra', '-o', exe] + args.split(), cwd=cwd,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if b.returncode:
        return name, False, 'does not build', b.stdout.decode(errors='replace')[-1500:]
    try:
        r = subprocess.run([exe] + RUN_ARGS.get(name, []), cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    except subprocess.TimeoutExpired:
        return name, False, 'still running after 120 s', ''
    out = r.stdout.decode(errors='replace')
    return name, r.returncode == 0, 'exit code %d' % r.returncode, out[-2500:]


def main():
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(JOBS) as ex:
        for name, ok, why, out in ex.map(one, TESTS):
            print(out)
            print('PASS ' + name if ok else 'FAIL %s: %s' % (name, why))
            bad += not ok
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
