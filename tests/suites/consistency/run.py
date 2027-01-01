#!/usr/bin/env python3
"""Rules the CLAUDE.md files state that a script can check: things kept equal in two places.
KT_ROOT may name another tree (to see a check fail)."""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'lib'))
import node18

ROOT = os.environ.get('KT_ROOT') or os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
PY = os.environ.get('KT_PYTHON', sys.executable)
H, K = 'heimdall_v2', 'kraken_doa_v2'
bad = 0


def path(*p):
    return os.path.join(ROOT, *p)


def read(*p):
    with open(path(*p), encoding='utf-8') as f:
        return f.read()


def result(name, wrong):
    global bad
    if wrong:
        bad += 1
        wrong = wrong if isinstance(wrong, str) else '; '.join(wrong[:8])
        print('FAIL %s: %s' % (name, re.sub(r'\s*\n\s*', ' | ', wrong)[-900:]), flush=True)
    else:
        print('PASS ' + name, flush=True)


def rtc_flags():
    """What rtc.mk hands cmake as C flags, run with stand-ins for the compiler, git and cmake. MSYS2 leaves a path
    inside them as /d/..., which the Windows compiler can't open (the cross-build on Linux can: it never showed)."""
    wrong = []
    for machine, windows in (('x86_64-w64-mingw32', True), ('x86_64-linux-gnu', False)):
        with tempfile.TemporaryDirectory() as d:
            shutil.copy(path(K, 'rtc.mk'), d)
            for name, body in (('cc', 'echo ' + machine), ('git', 'exit 0'), ('cmake', 'printf "%s\\n" "$@" > "$RTC_ARGS"; exit 1')):
                with open(os.path.join(d, name), 'w') as f:
                    f.write('#!/bin/sh\n%s\n' % body)
                os.chmod(os.path.join(d, name), 0o755)
            os.mkdir(os.path.join(d, 'libdatachannel'))
            args = os.path.join(d, 'args')
            env = {k: v for k, v in os.environ.items() if k not in ('CC', 'CFLAGS', 'MAKEFLAGS', 'MFLAGS')}
            env.update(PATH=d + os.pathsep + os.environ['PATH'], RTC_ARGS=args)
            subprocess.call(['make', '-C', d, '-f', 'rtc.mk', 'CC=cc', 'rtc'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            flags = ''
            if os.path.exists(args):
                with open(args) as f:
                    flags = ''.join(x for x in f if x.startswith('-DCMAKE_C_FLAGS='))
            if not flags:
                wrong.append('%s: cmake got no C flags' % machine)
            elif windows and re.search(r'[\s=]/', flags):
                wrong.append('%s: %s' % (machine, flags.strip()))
            elif not windows and 'rtc_no_dscp.h' not in flags:
                wrong.append('%s: rtc_no_dscp.h is not included' % machine)
    return wrong


def tool(name, cmd):
    r = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    result(name, r.stdout.decode(errors='replace') or 'exit code %d' % r.returncode if r.returncode else '')


def without_comments(text, mark):
    return '\n'.join(line.split(mark)[0] for line in text.split('\n'))


# --- the checks that already have a script ---
def existing():
    tool('band table', [PY, path(K, 'tools', 'band_table_check.py')])
    tool('theme palette', [PY, path(K, 'tools', 'theme_palette.py'), '--check'])
    tool('test signal catalogues', [PY, path(K, 'plugins', 'sdk', 'tools', 'make_testsignal.py'), '--check',
                                    '--plugins', path(K, 'plugins')])
    tool('every plugin built', ['bash', path('scripts', 'check-plugins-built.sh')])
    if shutil.which('node'):
        tool('station identity', ['node', path('scripts', 'check-station-identity.js')])
        tool('the plots\' block', ['node', path('scripts', 'check-kplot.js')])
    else:
        print('SKIP station identity, the plots\' block: needs node')
    node = node18.find()
    if node:
        r = subprocess.run(node + [os.path.join(HERE, 'page_scripts.js')] + [path(*p) for p in (
            (K, 'kraken_doa.html'), (K, 'array_calculator.html'), (H, 'index.html'))], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        text = r.stdout.decode(errors='replace')
        if r.returncode not in (0, 1) or not re.search('^(PASS|FAIL) ', text, re.M):
            result('page scripts', text or 'exit code %d' % r.returncode)
        else:
            global bad
            bad += r.returncode
            print(text, end='')
    else:
        print('SKIP page scripts: ' + node18.WHY)


# --- the shared copies in both apps ---
def shared_copies():
    wrong = []
    for n in ('host_check', 'log_sanitize', 'net_compat', 'platform', 'fs_compat', 'version_info'):
        if read(H, 'src', 'core', n + '.hpp') != read(K, 'include', 'utils', n + '.hpp'):
            wrong.append(n + '.hpp differs')
    for n in ('platform', 'fs_compat', 'version_info'):    # (each names its own header by its own path)
        if read(H, 'src', 'core', n + '.cpp').replace('#include "%s.hpp"' % n, '#include "utils/%s.hpp"' % n) != \
                read(K, 'src', 'utils', n + '.cpp'):
            wrong.append(n + '.cpp differs')
    for d in ('win', 'mac', 'external/pffft'):
        names = [set(tracked(app + '/' + d)) for app in (H, K)]
        for n in sorted(names[0] ^ names[1]):
            wrong.append('%s/%s is only in one app' % (d, n))
        for n in sorted(names[0] & names[1]):
            if (d, n) == ('external/pffft', 'README.md'):   # (says who uses it)
                continue
            with open(path(H, d, n), 'rb') as a, open(path(K, d, n), 'rb') as b:
                if a.read() != b.read():
                    wrong.append('%s/%s differs' % (d, n))
    result('shared copies equal in both apps', wrong)


def tracked(folder):
    """The files of a folder that git knows or would add, relative to it."""
    r = subprocess.run(['git', '-C', path(folder), 'ls-files', '-co', '--exclude-standard'], stdout=subprocess.PIPE)
    if r.returncode:
        return [os.path.relpath(os.path.join(d, f), path(folder)) for d, _x, fs in os.walk(path(folder)) for f in fs]
    return [f for f in r.stdout.decode().split('\n') if f and os.path.exists(path(folder, f))]


# --- numbers kept in two places ---
def pins():
    found = {}
    for f, pat in ((H + '/Makefile', r'^UWS_COMMIT \?= (\w+)$'), (K + '/Makefile', r'^UWS_COMMIT \?= (\w+)$'),
                   ('Dockerfile', r'^ARG UWS_COMMIT=(\w+)$')):
        m = re.search(pat, read(f), re.M)
        found[f] = m.group(1) if m else None
    result('uWebSockets commit the same everywhere', '' if len(set(found.values())) == 1 and None not in found.values() else str(found))

    m = re.search(r'^RTC_BUILD := \$\(RTC_DIR\)/build-\$\(RTC_COMMIT\)(\S*)$', read(K, 'rtc.mk'), re.M)
    tag = m.group(1) if m else '?'
    have = {'scripts/autobuild.sh': ('/build-$want%s/libkrakenrtc.a' % tag, 'm.group(1) + "%s", "libkrakenrtc.a"' % tag),
            K + '/CMakeLists.txt': ('libdatachannel/build-${RTC_COMMIT}%s)' % tag,)}
    result("libdatachannel's build folder the same everywhere", ['%s: no %s' % (f, x) for f, xs in have.items() for x in xs if x not in read(f)])

    result('libdatachannel gets no Unix path on Windows', rtc_flags())

    m = re.search(r'^ARG LIBRTLSDR_COMMIT=(\w+)$', read('Dockerfile'), re.M)
    marks = re.findall(r'^RTLSDR_(?:FIX|FEATURE)_MARK\s*=\s*(\S+)', read(H, 'Makefile'), re.M)
    lib = path('librtlsdr')
    if not m or len(marks) != 2:
        result('librtlsdr pin has the fix marks', 'LIBRTLSDR_COMMIT %s, marks %s' % (m and m.group(1), marks))
    elif subprocess.call(['git', '-C', lib, 'cat-file', '-e', m.group(1) + '^{commit}'], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL) or not os.path.exists(os.path.join(lib, '.git')):
        print('SKIP librtlsdr pin has the fix marks: librtlsdr/ here has not the commit the Dockerfile pins')
    else:
        result('librtlsdr pin has the fix marks', [
            'the Dockerfile pins %s, which has no %s' % (m.group(1)[:8], k) for k in marks
            if subprocess.call(['git', '-C', lib, 'grep', '-q', k, m.group(1), '--', 'src/librtlsdr.c', 'include/rtl-sdr.h'])])

    a = dict(re.findall(r'^#define (WB_\w+)\s+(\d+)(?:ULL)?\b', read(H, 'config.h'), re.M))
    b = dict(re.findall(r'^constexpr \w+ (WB_\w+)\s*=\s*(\d+)(?:ULL)?;', read(K, 'include', 'config.hpp'), re.M))
    wrong = ['%s: heimdall %s, kraken_doa %s' % (k, a.get(k), b[k]) for k in b if a.get(k) != b[k]]
    result('Wideband constants equal in both apps', wrong or ('' if len(b) >= 7 else 'only found %s' % sorted(b)))


# --- the compiler flags ---
def flags():
    wrong = []
    for f in [H + '/Makefile', H + '/CMakeLists.txt', K + '/Makefile', K + '/CMakeLists.txt', K + '/liquid.mk', K + '/rtc.mk',
              K + '/plugins/Makefile', 'Dockerfile', 'install.sh', 'windows/build.sh'] + \
            [os.path.relpath(p, ROOT) for p in glob.glob(path(K, 'plugins', '*', 'CXXFLAGS'))]:
        text = without_comments(read(f), '#')
        # (what a plugin's CXXFLAGS file may contain, not what is compiled with)
        text = re.sub(r'^CXXFLAGS_ALLOWED\s*=(.*\\\n)*.*$', '', text, flags=re.M)
        wrong += ['%s: %s' % (f, x) for x in re.findall(r'(?<![\w-])(-Ofast|-ffinite-math-only)\b', text)]
        for line in text.split('\n'):
            if '-ffast-math' in line and '-fno-finite-math-only' not in line:
                wrong.append('%s: -ffast-math without -fno-finite-math-only' % f)
    result('no finite-math flags', wrong)


# --- the source lists ---
def sources():
    """CMakeLists.txt builds what the Makefile builds."""
    def in_makefile(app):
        text = without_comments(read(app, 'Makefile'), '#').replace('$(SRCDIR)', 'src')
        return set(re.findall(r'\bsrc/[\w/]+\.cpp\b', text))

    there = {app: {'src/' + f for f in tracked(app + '/src') if f.endswith('.cpp')} for app in (H, K)}
    wrong = []
    for app in (H, K):
        wrong += ['%s/%s is not in the Makefile' % (app, f) for f in sorted(there[app] - in_makefile(app))]
        wrong += ['%s\'s Makefile names %s, which is not there' % (app, f) for f in sorted(in_makefile(app) - there[app])]
    cm = set(re.findall(r'^\s*(src/[\w/]+\.cpp)\b', without_comments(read(H, 'CMakeLists.txt'), '#'), re.M))
    wrong += ['%s: only in %s' % (f, 'CMakeLists.txt' if f in cm else 'the Makefile') for f in sorted(cm ^ in_makefile(H))]
    globs = re.findall(r'file\(GLOB(_RECURSE)? \w+ "(src/[\w/]*)\*\.cpp"\)', read(K, 'CMakeLists.txt'))
    for f in sorted(there[K]):
        if not any(f.startswith(d) and (rec or '/' not in f[len(d):]) for rec, d in globs):
            wrong.append('%s/%s is in no list of CMakeLists.txt' % (K, f))
    result('CMakeLists.txt and Makefile build the same files', wrong)


# --- the files served from the disk, in the Docker image too ---
def docker():
    ignore = read('.dockerignore').split('\n')
    dockerfile = without_comments(read('Dockerfile'), '#').replace('.mode[l]', '.model')
    entry = without_comments(read('docker', 'entrypoint.sh'), '#')
    linked = ' '.join(re.findall(r'^\s*link_(?:files|if_absent) ((?:.*\\\n)*.*)$', entry, re.M))
    served = {K: {'web_vendor'}, H: set()}
    for app in (H, K):
        served[app] |= {f for f in tracked(app) if re.fullmatch(r'[\w.-]+\.(html|js|css|svg|png|ico|model|wasm|webmanifest)', f)}
    wrong = []
    for app, names in served.items():
        for n in sorted(names):
            if '!%s/%s' % (app, n) not in [x.rstrip('/') for x in ignore]:
                wrong.append('%s/%s is not in .dockerignore\'s list' % (app, n))
            if not re.search(r'/src/%s/%s(?=[\s/])' % (app, re.escape(n)), dockerfile):
                wrong.append('%s/%s is not copied into the image (Dockerfile)' % (app, n))
            if not re.search(r'(^|\s)%s(?=\s|$)' % re.escape(n), linked):
                wrong.append('%s/%s is not linked by docker/entrypoint.sh' % (app, n))
    result('served files in the Docker image', wrong or ('' if len(served[K]) >= 4 and served[H] else 'found only %s' % served))


# --- kraken_doa's settings ---
def settings():
    text = read(K, 'src', 'settings_store.cpp')
    table = text[text.index('const Setting SCHEMA[] = {'):]
    rows = re.findall(r'^\s*\{"(\w+)",\s*"([\w:]+)",\s*VType::(\w+),\s*"([^"]*)"\},', table[:table.index('\n    };')], re.M)
    wrong = []
    if len(rows) < 100:
        wrong.append('only %d settings read from settings_store.cpp' % len(rows))
    keys, prefixes = [r[0] for r in rows], [r[1] for r in rows]
    wrong += ['key %s twice' % k for k in sorted(set(keys)) if keys.count(k) > 1]
    for i, p in enumerate(prefixes):
        if not p.endswith(':'):
            wrong.append(p + ' does not end in a colon')
        wrong += ['%s is taken for %s' % (q, p) for j, q in enumerate(prefixes) if i != j and q.startswith(p)]
    for k, p, kind, value in rows:
        if kind == 'BOOL' and value not in ('0', '1') or kind == 'NUMBER' and not re.fullmatch(r'-?\d+(\.\d+)?', value):
            wrong.append('%s: "%s" is no %s' % (k, value, kind))
    result('settings: keys, prefixes and defaults are sound', wrong)

    code = ''.join(without_comments(read(K, 'src', f), '//') for f in tracked(K + '/src')
                   if f.endswith('.cpp') and f != 'settings_store.cpp')
    # a handler tests the whole prefix, or its family's and then the rest
    def handled(p):
        if '"%s"' % p in code or '"%s"' % p[:-1] in code:
            return True
        parts = p[:-1].split('_')
        return any('"%s_"' % '_'.join(parts[:n]) in code and re.search(r'"_?%s:?"' % '_'.join(parts[n:]), code)
                   for n in range(1, len(parts)))
    result('settings: every saved command is handled', ['nothing handles %s' % p for p in prefixes if not handled(p) and not p.startswith('UI:')])

    handler = read(K, 'src', 'control_handler.cpp')
    a = handler.index('static bool is_replayed_command(')
    replayed = re.findall(r'"([A-Z_0-9]+:)"', without_comments(handler[a:handler.index('\n}', a)], '//'))
    result('settings: what new pages are told is saved', ['%s is replayed to pages but not saved' % p for p in replayed if p not in prefixes]
           or ('' if len(replayed) > 25 else 'only found %s' % replayed))

    recorded = set(re.findall(r'SettingsStore::record\((?:string\()?"([A-Z_0-9]+:)', code))
    result('settings: what the code saves is in the list', ['%s is not in SCHEMA: never saved' % p for p in sorted(recorded) if p not in prefixes]
           or ('' if len(recorded) >= 5 else 'only found %s' % sorted(recorded)))

    order = [('MIXER_SIDE:', 'FREQ:'), ('CHANNEL:', 'FREQ:'), ('CHANNEL:', 'GAIN:'), ('DECODER_LOG_DIR:', 'DECODER_LOG:'),
             ('DECODER_LOG_TYPES:', 'DECIMATORS:'), ('VOICE2TEXT_MODEL:', 'DECIMATORS:'), ('FREQ:', 'TUNERS:'),
             ('DECIMATORS:', 'TUNERS:'), ('TUNERS:', 'OPERATING_MODE:'), ('SWEEP_RANGE:', 'OPERATING_MODE:'),
             ('SWEEP_GAINS:', 'OPERATING_MODE:'), ('WEB_MAPPER_MODE:', 'WEB_MAPPER:'), ('WEB_MAPPER_KEY:', 'WEB_MAPPER:'),
             ('WEB_MAPPER_URL:', 'WEB_MAPPER:'), ('WEB_MAPPER_WS_PORT:', 'WEB_MAPPER:'), ('TOPOLOGY:', 'MUSIC_FB_AVERAGING:')]
    result('settings: replayed in an order that works', ['%s comes after %s' % (a, b) for a, b in order
                                                         if a not in prefixes or b not in prefixes or prefixes.index(a) > prefixes.index(b)])


def contribution_terms():
    """The sentence a pull request ticks, in the three files that hold it."""
    m = re.search(r'\[ \] (.+?)(?=\n\n|\n- |\n<!--|\Z)', read('.github', 'PULL_REQUEST_TEMPLATE.md'), re.S)
    flat = [re.sub(r'[\s>`\'"*]+', ' ', t) for t in ((m.group(1) if m else ''), read('CONTRIBUTING.md'),
                                                    read('.github', 'workflows', 'contribution-terms.yml'))]
    result('contribution terms the same everywhere', 'no sentence in the template' if len(flat[0]) < 40 else
           ['not in ' + f for f, t in (('CONTRIBUTING.md', flat[1]), ('contribution-terms.yml', flat[2])) if flat[0].strip() not in t])


def windows_build():
    """build_windows.bat shows why it failed. powershell.exe writes its errors to stdout: captured, they were lost."""
    bat = '\n'.join(x for x in read('build_windows.bat').split('\n') if not re.match(r'\s*rem\b', x, re.I))
    ps1 = without_comments(read('windows', 'setup_msys2.ps1'), '#')
    wrong = []
    calls = [x for x in bat.split('\n') if re.search(r'\bpowershell\b', x, re.I)]
    if not calls:
        wrong.append('build_windows.bat does not run powershell')
    wrong += ['its output is captured: ' + x.strip() for x in calls if re.search(r'\bfor\b.*/f|[|>]', x, re.I)]
    if re.search(r'\bif errorlevel 1\b', bat, re.I):
        wrong.append('"if errorlevel 1" misses negative exit codes')
    wrong += ['a download without -UseBasicParsing (may ask first)' for x in ps1.split('\n')
              if 'Invoke-WebRequest' in x and '-UseBasicParsing' not in x]
    result('build_windows.bat shows the errors', wrong)
    result('setup_msys2.ps1 does not create a drive root', [x.strip() for x in ps1.split('\n')
           if re.search(r'New-Item.*\$parent', x) and 'Test-Path' not in x])
    # Join-Path is an error for a drive the PC does not have (D: on most): MSYS2 was not installed there
    body = re.search(r'function Test-Msys2\b.*', ps1)
    result('setup_msys2.ps1 works without a D: drive', [] if body and 'Join-Path' not in body.group(0) and not re.search(r"['\"][D-Z]:", ps1)
           else 'Test-Msys2 uses Join-Path, or a drive other than the Windows one is named')


for check in (existing, shared_copies, pins, flags, sources, docker, settings, contribution_terms, windows_build):
    try:
        check()
    except (OSError, ValueError, AttributeError, IndexError) as e:
        result(check.__name__, '%s: %s' % (type(e).__name__, e))
sys.exit(1 if bad else 0)
