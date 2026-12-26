#!/usr/bin/env python3
"""The macOS arm64 build on Linux (tests/crossbuild/macos.sh runs install.sh as
GitHub's macOS job does), then what that build says about the Macs the job
doesn't have: an older one (macOS 12, Apple clang 14) and an Intel one."""
import concurrent.futures
import glob
import os
import re
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CROSS = os.path.join(HERE, '..', '..', 'crossbuild')
ROOT = os.environ.get('KT_ROOT') or os.path.abspath(os.path.join(HERE, '..', '..', '..'))
OUT = os.path.abspath(os.environ.get('KT_OUT') or os.path.join(ROOT, 'tests', 'out', 'build-macos'))
JOBS = int(os.environ.get('KT_JOBS') or max(1, (os.cpu_count() or 2) - 1))
TC = os.environ.get('KRAKEN_TOOLCHAINS') or os.path.expanduser('~/.cache/kraken_toolchains')
WORK = os.path.join(OUT, 'work')
TREE = os.path.join(WORK, 'tree')
TOOLS = ('rtl_sdr rtl_tcp rtl_udp rtl_test rtl_fm rtl_ir rtl_eeprom rtl_adsb rtl_power rtl_biast '
         'rtl_raw2wav rtl_wavestat rtl_wavestream').split()
failed = 0


def passed(name):
    print('PASS ' + name, flush=True)


def fail(name, why):
    global failed
    failed += 1
    print('FAIL %s: %s' % (name, why), flush=True)


def macos_sh(args, log):
    with open(log, 'wb') as f:
        return subprocess.run([os.path.join(CROSS, 'macos.sh'), WORK, str(JOBS)] + args, stdout=f, stderr=subprocess.STDOUT,
                              stdin=subprocess.DEVNULL, env=dict(os.environ, CROSSBUILD_ROOT=ROOT)).returncode


def text(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        return f.read()


def first_error(log):
    """the compiler's or linker's first error in a build log, on one line"""
    lines = [l.replace(TREE + '/', '') for l in re.sub(r'\x1b\[[0-9;]*m', '', log).splitlines()]
    for i, l in enumerate(lines):
        if re.search(r'(^|\s)(fatal )?error: ', l) or re.search(r'command not found|No rule to make', l):
            ref = next((n.strip() for n in lines[i + 1:i + 4] if 'referenced by' in n), '')
            return l.strip() + (' (%s)' % ref if ref else '')
    bad = [l for l in lines if '***' in l or 'Error' in l]
    return bad[0].strip() if bad else 'no error message; see the log'


def macho_arm64(path):
    """None, or what is wrong with a program"""
    if not os.path.isfile(path):
        return 'not built'
    if not os.access(path, os.X_OK):
        return 'not executable'
    with open(path, 'rb') as f:
        magic, cpu, _, kind = struct.unpack('<4I', f.read(16))
    # MH_MAGIC_64, CPU_TYPE_ARM64, MH_EXECUTE
    return None if (magic, cpu, kind) == (0xfeedfacf, 0x100000c, 2) else 'not an arm64 macOS program'


def programs():
    """(name, file, the make command that builds it alone)"""
    plugins = os.path.join(ROOT, 'kraken_doa_v2', 'plugins')
    yield 'heimdall', 'heimdall_v2/heimdall', ['make', '-C', 'heimdall_v2']
    yield 'kraken_doa', 'kraken_doa_v2/kraken_doa', ['make', '-C', 'kraken_doa_v2', 'kraken_doa']
    for p in sorted(glob.glob(os.path.join(plugins, '*', 'decoder.cpp'))):
        i = os.path.basename(os.path.dirname(p))
        yield 'plugin ' + i, 'kraken_doa_v2/plugins/%s/build/decoder' % i, \
            ['make', '-C', 'kraken_doa_v2/plugins', i + '/build/decoder']
    yield 'codec check', 'kraken_doa_v2/plugins/lib/build/codecs', ['make', '-C', 'kraken_doa_v2/plugins', 'lib/build/codecs']
    for t in TOOLS:
        yield t, 'librtlsdr/build/src/' + t, ['make', '-C', 'librtlsdr/build', t]


def main_build():
    log = os.path.join(OUT, 'build.log')
    rc = macos_sh([], log)
    if not os.path.isdir(TREE):
        fail('macos.sh', first_error(text(log)))
        return False
    if rc == 0:
        passed('install.sh')
    else:
        said = [l for l in text(log).splitlines() if 'ABORTED' in l]
        fail('install.sh', re.sub(r'\x1b\[[0-9;]*m', '', said[-1]) if said else first_error(text(log)))
        # it stops at the first app that fails: the rest is built all the same
        for app in ('heimdall_v2', 'kraken_doa_v2'):
            macos_sh(['make', '-k', '-j%d' % JOBS, '-C', app], os.path.join(OUT, 'build-%s.log' % app))
    for name, path, make in programs():
        why = macho_arm64(os.path.join(TREE, path))
        if why == 'not built':
            one = os.path.join(OUT, 'fail-%s.log' % name.replace(' ', '-'))
            why = first_error(text(one)) if macos_sh(make, one) else 'the full build leaves it out, `%s` builds it' % ' '.join(make)
        if why:
            fail(name, why)
        else:
            passed(name)
    return True


def too_new_calls():
    """functions newer than macOS 12: no error on a Mac, but the program doesn't start or crashes there"""
    logs = ''.join(text(p) for p in glob.glob(os.path.join(OUT, '*.log')))
    found = {}
    for m in re.finditer(r"^(\S+?:\d+):\d+: \w+: '(.+?)' is only available on (macOS \S+) or newer.*\n((?:.*\n){1,8})", logs, re.M):
        where = re.search(r"^(\S+?):\d+:\d+: note: .* has been marked as being introduced", m[4], re.M)
        # mac/posix_compat.h defines it itself: the newer macOS one isn't called
        if not (where and where[1].endswith('mac/posix_compat.h')):
            found.setdefault(m[1].replace(TREE + '/', ''), '%s needs %s' % (m[2], m[3]))
    for where, what in sorted(found.items()):
        fail('macOS 12: ' + where, what)
    if not found:
        passed('macOS 12: no call that is newer')


def commands():
    """(is it C++, folder, arguments, source, tree-relative source) of every compile
    of the suite's own code that worked (one that failed is reported already)"""
    for p in glob.glob(os.path.join(WORK, 'commands', '*')):
        with open(p, 'rb') as f:
            cxx, cwd, *args = f.read().decode().split('\0')[:-1]
        src = next((a for a in args if re.search(r'\.(c|cpp|cc)$', a)), None)
        if not src or not os.path.exists(os.path.join(cwd, args[args.index('-o') + 1] if '-o' in args else '')):
            continue
        rel = os.path.relpath(os.path.join(cwd, src), TREE)
        if rel.startswith(('heimdall_v2/', 'kraken_doa_v2/')) and not re.search('uWebSockets|liquid-dsp|libdatachannel', rel):
            yield cxx == '1', cwd, args, src, rel


def without_outputs(args):
    keep, skip = [], False
    for a in args:
        if skip or a in ('-MMD', '-MP', '-o', '-MF', '-c'):
            skip = a in ('-o', '-MF') and not skip
            continue
        keep.append(a)
    return keep


def recompile(title, jobs, env):
    """jobs: (command, folder, source); one line per group of sources"""
    out = os.path.join(WORK, 'objects-' + re.sub(r'\W+', '-', title))
    os.makedirs(out, exist_ok=True)

    def one(j):
        i, (cmd, cwd, rel) = j
        r = subprocess.run(cmd + ['-o', os.path.join(out, '%d.o' % i)], cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return rel, r.returncode, r.stdout.decode('utf-8', 'replace')
    group = lambda rel: 'heimdall' if rel.startswith('heimdall') else 'plugins' if '/plugins/' in rel else 'kraken_doa'
    bad, sizes = {}, {}
    with concurrent.futures.ThreadPoolExecutor(JOBS) as ex, open(out.replace(WORK, OUT) + '.log', 'w') as log:
        for rel, rc, said in ex.map(one, enumerate(jobs)):
            sizes[group(rel)] = sizes.get(group(rel), 0) + 1
            if rc:
                bad.setdefault((group(rel), first_error(said)), []).append(rel)
                log.write('== %s\n%s\n' % (rel, said))
    for (g, why), files in sorted(bad.items()):
        more = ' and %d more files' % (len(files) - 1) if len(files) > 1 else ''
        fail('%s: %s%s' % (title, sorted(files)[0], more), why)
    for g, n in sorted(sizes.items()):
        if g not in {k[0] for k in bad}:
            passed('%s: %s (%d files, compiled only)' % (title, g, n))
    if not jobs:
        fail(title, 'found nothing to compile')


def old_compiler(env):
    """clang 14 with libc++ 14: nearly Apple clang 14, the newest a macOS 12 Mac gets"""
    title = 'macOS 12 compiler'
    clang = shutil.which('clang++-14')
    headers = os.path.join(TC, 'work', 'macos-libcxx14', 'include')
    if not clang or not os.path.isdir(headers):
        print('SKIP %s: %s' % (title, 'no clang++-14 (apt install clang-14)' if not clang else 'no libc++ 14 (tests/crossbuild/setup.sh)'))
        return
    env = {k: v for k, v in env.items() if k != 'CCACHE_COMPILERCHECK'}
    flags = ['-target', 'arm64-apple-macos12.0', '-nostdinc++', '-nostdlibinc', '-O0', '-w',
             '-Xclang', '-fno-cxx-modules',     # else the newer math.h leaves out isnan() & co.
             # TargetConditionals.h in short: the newer one asks clang about 'kernelkit', and 14 says yes to that
             '-D__TARGETCONDITIONALS__', '-DTARGET_OS_MAC=1', '-DTARGET_OS_OSX=1', '-DTARGET_CPU_ARM64=1',
             '-DTARGET_RT_LITTLE_ENDIAN=1', '-DTARGET_RT_64_BIT=1',
             '-isystem', headers,
             '-isystem', os.path.join(TC, 'zig/lib/libcxxabi/include'), '-isystem', env['KM_SDK'] + '/include',
             '-isystem', env['KM_SDKLIB'] + '/include', '-idirafter', os.path.join(TC, 'zig/lib/libc/include/any-darwin-any')]
    jobs = [(['ccache', clang] + [a for a in without_outputs(args) if not a.startswith(('-O', '-I/usr/'))] + flags + ['-c'], cwd, rel)
            for cxx, cwd, args, src, rel in commands() if cxx]
    recompile(title, jobs, env)


def intel(env):
    """Homebrew's arm64 libraries don't link for x86_64: only the sources with platform or CPU code, compiled"""
    jobs = []
    for cxx, cwd, args, src, rel in commands():
        if 'pffft' in rel or re.search(r'__APPLE__|__x86_64__|__aarch64__|__SSE|__AVX|__ARM_NEON', text(os.path.join(cwd, src))):
            args = [a for a in without_outputs(args) if a != '-DPFFFT_ENABLE_NEON' and not a.startswith('-I/usr/')]
            jobs.append((['ccache', os.path.join(env['KM_BIN'], 'zig-c++' if cxx else 'zig-cc'), '-target', 'x86_64-macos.12.0',
                          '-mcpu=haswell', '-g0', '-w', '-Wno-date-time', '-U_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS',
                          '-D_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS=1', '-isystem', env['KM_SDK'] + '/include',
                          '-isystem', env['KM_SDKLIB'] + '/include'] + args + ['-c'], cwd, rel))
    recompile('Intel Mac', jobs, env)


def main():
    if not os.path.exists(os.path.join(TC, 'brew/opt')) or not os.path.exists(os.path.join(TC, 'zig/zig')):
        print('SKIP macOS build: the cross-build tools are not installed (tests/crossbuild/setup.sh, about 6 GB)')
        return 77
    os.makedirs(OUT, exist_ok=True)
    for p in glob.glob(os.path.join(OUT, '*.log')):
        os.remove(p)
    if main_build():
        too_new_calls()
        envfile = os.path.join(WORK, 'env')
        macos_sh(['env', '-0'], envfile)
        env = dict(v.split('=', 1) for v in text(envfile).split('\0') if '=' in v)
        old_compiler(env)
        intel(env)
    if not failed:
        shutil.rmtree(WORK, ignore_errors=True)     # 300 MB; kept after a failure
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
