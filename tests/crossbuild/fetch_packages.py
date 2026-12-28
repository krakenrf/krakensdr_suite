#!/usr/bin/env python3
"""fetch_packages.py msys2 DEST windows/build.sh | zig DEST | brew DEST | debian DEST install.sh | libcxx14 DEST

The newest libraries the builds use, each checked against the checksum its
publisher lists. msys2 reads the package list from windows/build.sh itself,
debian from install.sh, so a package added there is fetched here too.
"""
import concurrent.futures
import hashlib
import io
import json
import lzma
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request

MSYS = 'https://repo.msys2.org/mingw/ucrt64/'
PRE = 'mingw-w64-ucrt-x86_64-'
# the toolchain itself: the Arch folder's
MSYS_OWN = {'gcc', 'cmake', 'ninja', 'pkgconf'}
BREW = ['opus', 'openssl@3', 'sqlite', 'libusb', 'eigen', 'jpeg-turbo', 'zlib']

DEB = 'https://deb.debian.org/debian/'
# this PC's programs in the Debian folder: Debian's own arm64 cross compiler, and qemu to run the result
DEB_TOOLS = ('base-files bash dash coreutils sed grep gawk findutils diffutils tar gzip xz-utils file hostname procps '
             'make cmake pkgconf git python3 python3-numpy ccache qemu-user g++-aarch64-linux-gnu').split()


def get(url, headers=None):
    for i in range(4):
        try:
            return urllib.request.urlopen(urllib.request.Request(url, headers=headers or {}), timeout=120).read()
        except OSError as e:
            err = e
    sys.exit('%s: %s' % (url, err))


def check(data, want, name):
    if hashlib.sha256(data).hexdigest() != want:
        sys.exit('%s: wrong checksum' % name)


def unpack(data, dest, strip, zst=False):
    if zst:
        data = subprocess.run(['zstd', '-dc'], input=data, stdout=subprocess.PIPE, check=True).stdout
    with tarfile.open(fileobj=io.BytesIO(data)) as t:
        for m in t.getmembers():
            parts = m.name.split('/')[strip:]
            if not parts or '..' in parts or parts[0].startswith('.'):
                continue
            m.name = '/'.join(parts)
            if m.islnk():
                m.linkname = '/'.join(m.linkname.split('/')[strip:])
            t.extract(m, dest, set_attrs=not m.isdir(), **({'filter': 'tar'} if hasattr(tarfile, 'tar_filter') else {}))


def fresh(dest):
    tmp = dest + '.new'
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    return tmp


def put(tmp, dest):
    shutil.rmtree(dest, ignore_errors=True)
    os.rename(tmp, dest)


def msys2(dest, build_sh):
    with open(build_sh) as f:
        want = [w for w in re.findall(PRE + r'([a-z0-9.+-]+)', f.read().split('PACKAGES=(')[1].split(')')[0])
                if w not in MSYS_OWN]
    db = subprocess.run(['zstd', '-dc'], input=get(MSYS + 'ucrt64.db'), stdout=subprocess.PIPE, check=True).stdout
    pkgs = {}
    with tarfile.open(fileobj=io.BytesIO(db)) as t:
        for m in t.getmembers():
            if m.name.endswith('/desc'):
                d = {}
                for part in t.extractfile(m).read().decode().split('\n\n'):
                    lines = part.strip().split('\n')
                    d[lines[0].strip('%')] = lines[1:]
                for n in d['NAME'] + [re.split('[<>=]', p)[0] for p in d.get('PROVIDES', [])]:
                    # a package's own name wins over another's "provides"
                    if n not in pkgs or n == d['NAME'][0]:
                        pkgs[n] = d
    todo = []
    for w in want:
        d = pkgs.get(PRE + w)
        if not d:
            sys.exit('MSYS2 has no package %s%s any more: windows/build.sh fails there too' % (PRE, w))
        todo.append(d)
    tmp = fresh(dest)
    with concurrent.futures.ThreadPoolExecutor(6) as ex:
        for d, data in zip(todo, ex.map(lambda d: get(MSYS + d['FILENAME'][0]), todo)):
            check(data, d['SHA256SUM'][0], d['FILENAME'][0])
            unpack(data, tmp, 1, zst=True)
            print('   %s %s' % (d['NAME'][0][len(PRE):], d['VERSION'][0]))
    put(tmp, dest)


def zig(dest):
    idx = json.loads(get('https://ziglang.org/download/index.json'))
    ver = max((v for v in idx if re.fullmatch(r'\d+\.\d+\.\d+', v)), key=lambda v: [int(x) for x in v.split('.')])
    have = os.path.join(dest, 'zig')
    if os.path.exists(have) and subprocess.run([have, 'version'], stdout=subprocess.PIPE).stdout.decode().strip() == ver:
        print('   zig %s' % ver)
        return
    e = idx[ver]['x86_64-linux']
    data = get(e['tarball'])
    check(data, e['shasum'], 'zig')
    tmp = fresh(dest)
    unpack(data, tmp, 1)
    put(tmp, dest)
    print('   zig %s' % ver)


def brew(dest):
    def one(n):
        j = json.loads(get('https://formulae.brew.sh/api/formula/%s.json' % n))
        files = j['bottle']['stable']['files']
        # the oldest macOS on Apple Silicon that Homebrew still builds for
        key = next(k for k in ('arm64_sonoma', 'arm64_sequoia', 'arm64_tahoe', 'arm64_golden_gate', 'all') if k in files)
        data = get(files[key]['url'], {'Authorization': 'Bearer QQ=='})
        check(data, files[key]['sha256'], n)
        return n, j['versions']['stable'], data
    tmp = fresh(dest)
    with concurrent.futures.ThreadPoolExecutor(7) as ex:
        for n, ver, data in ex.map(one, BREW):
            unpack(data, os.path.join(tmp, 'opt', n), 2)
            print('   %s %s' % (n, ver))
    put(tmp, dest)


def deb_index(arch, release):
    path = 'main/binary-%s/Packages.xz' % arch
    data = get(DEB + 'dists/stable/' + path)
    check(data, re.search(r'^ ([0-9a-f]{64}) +\d+ %s$' % re.escape(path), release, re.M).group(1), path)
    pkgs, virtual = {}, {}
    for part in lzma.decompress(data).decode().split('\n\n'):
        d = dict(x.split(': ', 1) for x in part.split('\n') if ': ' in x and x[0] != ' ')
        if d:
            pkgs[d['Package']] = d
            for v in d.get('Provides', '').split(','):
                virtual.setdefault(re.split(r'[ (]', v.strip())[0], d['Package'])
    return pkgs, virtual


def deb_closure(want, pkgs, virtual, needed=True):
    """want and all they depend on (no version solving: one release fits together)"""
    out, todo = {}, list(want)
    while todo:
        alts = [re.split(r'[ (:]', a.strip())[0] for a in todo.pop().split('|')]
        n = next((a for a in alts if a in pkgs), None) or next((virtual[a] for a in alts if a in virtual), None)
        if not n:
            if needed:
                sys.exit('Debian stable has no package %s' % alts[0])
            continue
        if n not in out:
            out[n] = pkgs[n]
            todo += [x for k in ('Pre-Depends', 'Depends') for x in pkgs[n].get(k, '').split(',') if x.strip()]
    return out


def debian(dest, install_sh):
    """a folder with this PC's compiler and tools plus the arm64 libraries that
    install.sh asks apt for (its -dev packages): unpacked only, no package's
    install script runs"""
    with open(install_sh) as f:
        listed = f.read().split('\nPACKAGES=(')[1].split('\n)')[0]
    libs = [w for w in re.sub('#.*', '', listed).split() if w.endswith('-dev')]
    release = get(DEB + 'dists/stable/Release').decode()
    host, target = deb_index('amd64', release), deb_index('arm64', release)
    todo = list(deb_closure(libs + ['libstdc++6', 'libgcc-s1'], *target).values()) + list(deb_closure(DEB_TOOLS, *host).values())
    print('   Debian %s: %d packages' % (re.search('^Version: (.*)$', release, re.M).group(1), len(todo)))
    tmp = fresh(dest)
    # (base-files first: /bin, /lib ... are links into /usr, which the others unpack through)
    todo.sort(key=lambda d: (d['Package'] != 'base-files', d['Architecture'] != 'arm64'))
    with concurrent.futures.ThreadPoolExecutor(8) as ex:
        for d, data in zip(todo, ex.map(lambda d: get(DEB + d['Filename']), todo)):
            check(data, d['SHA256'], d['Package'])
            pos = 8                              # an ar archive: 60-byte headers, even offsets
            while data[pos:pos + 8] != b'data.tar':
                pos += 60 + (int(data[pos + 48:pos + 58]) + 1) // 2 * 2
            size, name = int(data[pos + 48:pos + 58]), data[pos:pos + 16].decode().strip(' /')
            body = data[pos + 60:pos + 60 + size]
            if name.endswith('.xz'):
                body = lzma.decompress(body)
            deb_unpack(body, tmp, name.endswith('.zst'))
    for link, to in (('usr/bin/awk', 'gawk'), ('usr/bin/sh', 'dash')):
        if not os.path.lexists(os.path.join(tmp, link)):
            os.symlink(to, os.path.join(tmp, link))
    put(tmp, dest)


def deb_unpack(data, dest, zst):
    if zst:
        data = subprocess.run(['zstd', '-dc'], input=data, stdout=subprocess.PIPE, check=True).stdout
    # GNU tar: it keeps to DEST through the links of base-files (--keep-directory-symlink)
    subprocess.run(['tar', 'x', '-C', dest, '--no-same-owner', '--no-same-permissions', '--keep-directory-symlink',
                    '--exclude=./dev/*', '--exclude=./usr/share/doc', '--exclude=./usr/share/man', '--exclude=./usr/share/locale'],
                   input=data, check=True)


def libcxx14(dest):
    """The C++ headers of an old Mac's compiler: LLVM 14's, which Apple clang 14
    (macOS 12) comes closest to. A fixed version, so its checksum is here."""
    data = get('https://github.com/llvm/llvm-project/releases/download/llvmorg-14.0.0/libcxx-14.0.0.src.tar.xz')
    check(data, '2afa906b1a9c6fef0c83af576f54191c33b5170de3c4adf01aab66a510af3fd6', 'libcxx 14')
    tmp = fresh(dest)
    unpack(data, tmp, 1)
    for d in os.listdir(tmp):
        if d not in ('include', 'LICENSE.TXT'):
            p = os.path.join(tmp, d)
            shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
    # as Apple configures it: the unfinished parts (std::format, most of <ranges>) off
    with open(os.path.join(tmp, 'include/__config_site'), 'w') as f:
        f.write('#pragma once\n#define _LIBCPP_ABI_VERSION 1\n#define _LIBCPP_ABI_NAMESPACE __1\n'
                '#define _LIBCPP_HAS_NO_INCOMPLETE_FORMAT\n#define _LIBCPP_HAS_NO_INCOMPLETE_RANGES\n')
    put(tmp, dest)
    print('   libc++ 14.0.0 (headers)')


if __name__ == '__main__':
    {'msys2': msys2, 'zig': zig, 'brew': brew, 'debian': debian, 'libcxx14': libcxx14}[sys.argv[1]](*sys.argv[2:])
