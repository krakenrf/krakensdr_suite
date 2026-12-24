#!/usr/bin/env python3
"""fetch_packages.py msys2 DEST windows/build.sh | zig DEST | brew DEST | libcxx14 DEST

The newest libraries the builds use, each checked against the checksum its
publisher lists. msys2 reads the package list from windows/build.sh itself,
so a package added there is fetched here too.
"""
import concurrent.futures
import hashlib
import io
import json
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
    {'msys2': msys2, 'zig': zig, 'brew': brew, 'libcxx14': libcxx14}[sys.argv[1]](*sys.argv[2:])
