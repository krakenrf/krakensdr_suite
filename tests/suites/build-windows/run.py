#!/usr/bin/env python3
"""The Windows build, made and run here (tests/crossbuild/windows.sh): every
program builds, needs only DLLs Windows has, starts, and the receiver serves
its page and finds a known bearing. What it can't see: the USB driver, real
Windows' console, firewall, power and file-lock behaviour."""
import json
import os
import re
import shutil
import signal
import ssl
import subprocess
import sys
import time
import urllib.request
import zlib

ROOT, OUT, JOBS = os.environ['KT_ROOT'], os.environ['KT_OUT'], os.environ['KT_JOBS']
PORT = int(os.environ['KT_PORT'])
TC = os.environ.get('KRAKEN_TOOLCHAINS') or os.path.expanduser('~/.cache/kraken_toolchains')
WORK = os.path.join(TC, 'work', 'windows-%08x' % zlib.crc32(ROOT.encode()))
TREE = os.path.join(WORK, 'tree')
ENV = os.path.join(ROOT, 'tests', 'crossbuild', 'env.sh')
bad = 0


def check(name, ok, why=''):
    global bad
    print('PASS ' + name if ok else 'FAIL %s: %s' % (name, why), flush=True)
    bad += not ok
    return ok


def in_arch(cmd, opts='', timeout=60):
    """bash -c CMD in the Arch folder, the build at /b"""
    sh = '. %s; ARCH_OPTS=(--bind %s /b --chdir /b %s); in_arch bash -c "$CMD"' % (ENV, TREE, opts)
    r = subprocess.run(['bash', '-c', sh], env=dict(os.environ, CMD=cmd), stdout=subprocess.PIPE,
                       stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL, timeout=timeout)
    return r.stdout.decode('utf-8', 'replace').replace('\r', '')


def build():
    log = os.path.join(OUT, 'build.txt')
    with open(log, 'wb') as f:
        rc = subprocess.call(['bash', os.path.join(ROOT, 'tests/crossbuild/windows.sh'), WORK, JOBS], stdout=f,
                             stderr=subprocess.STDOUT)
    with open(log, errors='replace') as f:
        lines = f.read().split('\n')
    errors = [i for i, x in enumerate(lines) if re.search(r'(: (fatal )?error: |undefined reference to )', x)]
    # build.sh goes on after a plugin or a tool that fails: no error may hide in its output
    if not check('windows/build.sh', rc == 0 and not errors, 'exit code %d, %d errors; first: %s (%s)' % (
            rc, len(errors), (lines[errors[0]] if errors else lines[-2] if len(lines) > 1 else '')[:250], log)):
        for i in errors[:8]:
            print('    ' + lines[i][:300])
    return rc == 0


def programs():
    plugins = sorted(d for d in os.listdir(os.path.join(ROOT, 'kraken_doa_v2/plugins'))
                     if os.path.isfile(os.path.join(ROOT, 'kraken_doa_v2/plugins', d, 'decoder.cpp')))
    exes = ['heimdall_v2/heimdall.exe', 'kraken_doa_v2/kraken_doa.exe', 'krakensdr.exe',
            'librtlsdr/build/src/rtl_test.exe', 'librtlsdr/build/src/rtl_eeprom.exe',
            'kraken_doa_v2/plugins/lib/build/codecs.exe'] + [
                'kraken_doa_v2/plugins/%s/build/decoder.exe' % p for p in plugins]
    there = [e for e in exes if os.path.isfile(os.path.join(TREE, e))]
    check('every program is there (%d)' % len(exes), len(there) == len(exes),
          'missing: ' + ', '.join(e for e in exes if e not in there))
    # "static, no MSYS2 DLLs": what a program imports must exist on any Windows 10
    out = in_arch('for f in %s; do echo "= $f"; x86_64-w64-mingw32-objdump -p $f | sed -n "s/.*DLL Name: //p"; done' %
                  ' '.join(there))
    system = re.compile(r'^(api-ms-win-[a-z0-9-]+|kernel32|ws2_32|winmm|user32|shell32|ole32|dbghelp|userenv|iphlpapi|'
                        r'advapi32|bcrypt|setupapi|hid|crypt32|avrt|psapi|gdi32|ntdll|powrprof|ucrtbase|cfgmgr32)\.dll$', re.I)
    f, foreign = '', []
    for x in out.split('\n'):
        if x.startswith('= '):
            f = x[2:]
        elif x and not system.match(x):
            foreign.append('%s needs %s' % (f, x))
    check('no program needs a DLL that Windows has not', not foreign and '= ' in out, '; '.join(foreign[:5]))
    out = in_arch('cd kraken_doa_v2/plugins; for p in %s; do echo; echo "@@@ $p"; timeout 30 wine $p/build/decoder.exe --info; done' %
                  ' '.join(plugins), timeout=300)
    for part in out.split('\n@@@ ')[1:]:
        name, _, js = part.partition('\n')
        try:
            ok, why = json.loads(js)['id'] == name, 'another id: ' + js[:80]
        except (ValueError, KeyError):
            ok, why = False, 'no JSON from decoder.exe --info: %r' % js[:120]
        check('decoder.exe ' + name, ok, why)
    check('heimdall.exe starts', '--num-elements' in in_arch('timeout 30 wine heimdall_v2/heimdall.exe --help 2>&1'), 'no help text')
    check('krakensdr.exe starts', '--headless' in in_arch('timeout 30 wine krakensdr.exe --help 2>&1'), 'no help text')


def get(url):
    ctx = ssl._create_unverified_context()
    with urllib.request.urlopen(url, timeout=4, context=ctx if url.startswith('https') else None) as r:
        return r.read()


def receiver():
    """kraken_doa.exe with the page-test kit's fake heimdall (three signals of a UCA)"""
    kit = os.path.join(ROOT, 'kraken_doa_v2/tools/pagetest')
    cwd = os.path.join(OUT, 'cwd')
    os.makedirs(cwd)
    for f in ('kraken_doa.html', 'array_calculator.html', 'opus-decoder.min.js', 'VERSION', 'sigclass.model', 'web_vendor'):
        src = os.path.join(TREE, 'kraken_doa_v2', f)
        if os.path.isdir(src):
            shutil.copytree(src, os.path.join(cwd, f))
        elif os.path.exists(src):
            shutil.copy(src, cwd)
    with open(os.path.join(kit, 'scenes/uca_three.json')) as f:
        scene = json.load(f)
    scene['signals'] = scene['signals'][:1]
    want = scene['signals'][0]['az']
    with open(os.path.join(OUT, 'scene.json'), 'w') as f:
        json.dump(scene, f)
    shutil.copy(os.path.join(kit, 'scenes/settings_uca.json'), os.path.join(cwd, 'doa_settings.json'))
    ports = {'KRAKEN_WEB_PORT': 80, 'KRAKEN_DOA_HTTP_PORT': 81, 'KRAKEN_AI_MCP_PORT': 79, 'KRAKEN_GPSD_PORT': 94,
             'KRAKEN_HEIMDALL_DATA_PORT': 91, 'KRAKEN_HEIMDALL_CONTROL_PORT': 92}
    opts = ' '.join('--setenv %s %d' % (k, PORT + v) for k, v in ports.items())
    procs = []
    try:
        procs.append(subprocess.Popen(
            [sys.executable, os.path.join(kit, 'fake_heimdall.py'), '--scene', os.path.join(OUT, 'scene.json'), '--log',
             os.path.join(OUT, 'heimdall.log'), '--data-port', str(PORT + 91), '--control-port', str(PORT + 92)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        sh = '. %s; ARCH_OPTS=(--bind %s /b --bind %s /cwd --chdir /cwd --setenv KRAKEN_DOA_VERBOSE_LOG 1 %s); ' \
             'in_arch wine /b/kraken_doa_v2/kraken_doa.exe' % (ENV, TREE, cwd, opts)
        log = open(os.path.join(OUT, 'receiver.log'), 'wb')
        procs.append(subprocess.Popen(['bash', '-c', sh], stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                      start_new_session=True))
        page, deadline = b'', time.time() + 60
        while time.time() < deadline and not page and procs[1].poll() is None:
            try:
                page = get('https://localhost:%d/' % (PORT + 80))
            except OSError:
                time.sleep(0.3)
        with open(os.path.join(cwd, 'kraken_doa.html'), 'rb') as f:
            check('kraken_doa.exe serves its page', page == f.read(), 'got %d bytes (%s)' % (len(page), log.name))
        got, deadline = None, time.time() + 60
        while time.time() < deadline and procs[1].poll() is None:
            try:
                got = float(get('http://localhost:%d/DOA_value.html' % (PORT + 81)).split(b',')[1])
                # (this page counts counter-clockwise: 360 - the bearing)
                if abs((360 - got - want + 180) % 360 - 180) <= 3:
                    break
            except (OSError, ValueError, IndexError):
                pass
            time.sleep(0.5)
        check('kraken_doa.exe finds the signal at %g degrees' % want,
              got is not None and abs((360 - got - want + 180) % 360 - 180) <= 3, 'DOA_value.html says %s' % got)
        check('kraken_doa.exe still runs', procs[1].poll() is None, 'exit code %s (%s)' % (procs[1].poll(), log.name))
    finally:
        for p in procs:
            if p.poll() is None:
                (os.killpg if p is procs[-1] and len(procs) > 1 else os.kill)(p.pid, signal.SIGTERM)
        for p in procs:
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()


if not os.path.exists(os.path.join(TC, 'ready')):
    print('SKIP build-windows: run tests/crossbuild/setup.sh once (6 GB, no root)')
    sys.exit(77)
if build():
    programs()
    receiver()
sys.exit(1 if bad else 0)
