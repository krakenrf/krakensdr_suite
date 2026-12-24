"""What the cross-build suites share: checks on the programs a build made."""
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

ROOT, OUT = os.environ['KT_ROOT'], os.environ['KT_OUT']
PORT = int(os.environ['KT_PORT'])
TC = os.environ.get('KRAKEN_TOOLCHAINS') or os.path.expanduser('~/.cache/kraken_toolchains')
ENV = os.path.join(ROOT, 'tests', 'crossbuild', 'env.sh')
PLUGINS = sorted(d for d in os.listdir(os.path.join(ROOT, 'kraken_doa_v2/plugins'))
                 if os.path.isfile(os.path.join(ROOT, 'kraken_doa_v2/plugins', d, 'decoder.cpp')))
bad = 0


def check(name, ok, why=''):
    global bad
    print('PASS ' + name if ok else 'FAIL %s: %s' % (name, why), flush=True)
    bad += not ok
    return ok


def need_toolchains(suite):
    if not os.path.exists(os.path.join(TC, 'ready')):
        print('SKIP %s: run tests/crossbuild/setup.sh once (8 GB, no root)' % suite)
        sys.exit(77)


def build(name, cmd):
    """runs the build; an error in its output fails it too (a plugin that fails doesn't stop every build)"""
    log = os.path.join(OUT, 'build.txt')
    with open(log, 'wb') as f:
        rc = subprocess.call(cmd, stdout=f, stderr=subprocess.STDOUT)
    with open(log, errors='replace') as f:
        lines = f.read().split('\n')
    errors = [i for i, x in enumerate(lines) if re.search(r'(: (fatal )?error: |undefined (reference to|symbol: ))', x)]
    if not check(name, rc == 0 and not errors, 'exit code %d, %d errors; first: %s (%s)' % (
            rc, len(errors), (lines[errors[0]] if errors else lines[-2] if len(lines) > 1 else '')[:250], log)):
        for i in errors[:8]:
            print('    ' + lines[i][:300])
    return rc == 0


def folder_cmd(folder, tree, opts=''):
    """shell text that runs what follows it in the toolchain folder `folder` (arch, debian), the build at /b"""
    return '. %s; ARCH_OPTS=(--bind %s /b --chdir /b %s); in_folder %s ' % (ENV, tree, opts, folder)


def run_in(folder, tree, cmd, timeout=60):
    r = subprocess.run(['bash', '-c', folder_cmd(folder, tree) + 'bash -c "$CMD"'], env=dict(os.environ, CMD=cmd),
                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL, timeout=timeout)
    return r.stdout.decode('utf-8', 'replace').replace('\r', '')


def programs_there(tree, exes):
    there = [e for e in exes if os.path.isfile(os.path.join(tree, e))]
    check('every program is there (%d)' % len(exes), len(there) == len(exes),
          'missing: ' + ', '.join(e for e in exes if e not in there))
    return there


def plugins_info(folder, tree, launcher, exe):
    """every decoder answers --info with its own id"""
    out = run_in(folder, tree, 'cd kraken_doa_v2/plugins; for p in %s; do echo; echo "@@@ $p"; timeout 30 %s $p/build/%s --info; done' %
                 (' '.join(PLUGINS), launcher, exe), timeout=300)
    seen = set()
    for part in out.split('\n@@@ ')[1:]:
        name, _, js = part.partition('\n')
        seen.add(name)
        try:
            ok, why = json.loads(js)['id'] == name, 'another id: ' + js[:80]
        except (ValueError, KeyError):
            ok, why = False, 'no JSON from %s --info: %r' % (exe, js[:120])
        check('%s %s' % (exe, name), ok, why)
    check('every decoder was asked', seen == set(PLUGINS), 'not asked: ' + ', '.join(sorted(set(PLUGINS) - seen)))


def get(url):
    ctx = ssl._create_unverified_context()
    with urllib.request.urlopen(url, timeout=4, context=ctx if url.startswith('https') else None) as r:
        return r.read()


def receiver(folder, tree, launcher, exe):
    """kraken_doa with the page-test kit's fake heimdall (three signals of a UCA)"""
    kit = os.path.join(ROOT, 'kraken_doa_v2/tools/pagetest')
    cwd = os.path.join(OUT, 'cwd')
    os.makedirs(cwd)
    for f in ('kraken_doa.html', 'array_calculator.html', 'opus-decoder.min.js', 'VERSION', 'sigclass.model', 'web_vendor'):
        src = os.path.join(tree, 'kraken_doa_v2', f)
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
        sh = folder_cmd(folder, tree, '--bind %s /cwd --chdir /cwd --setenv KRAKEN_DOA_VERBOSE_LOG 1 %s' % (cwd, opts)) + \
            '%s /b/kraken_doa_v2/%s' % (launcher, exe)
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
            check(exe + ' serves its page', page == f.read(), 'got %d bytes (%s)' % (len(page), log.name))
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
        check('%s finds the signal at %g degrees' % (exe, want),
              got is not None and abs((360 - got - want + 180) % 360 - 180) <= 3, 'DOA_value.html says %s' % got)
        check(exe + ' still runs', procs[1].poll() is None, 'exit code %s (%s)' % (procs[1].poll(), log.name))
    finally:
        for p in procs:
            if p.poll() is None:
                (os.killpg if p is procs[-1] and len(procs) > 1 else os.kill)(p.pid, signal.SIGTERM)
        for p in procs:
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
