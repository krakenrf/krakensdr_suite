"""A node of version 18 or later as a command line, or None: $KT_NODE, the PATH's, or the one in
the cross-build Arch folder (tests/crossbuild/setup.sh), started with its own libraries."""
import os
import subprocess


def find():
    arch = os.path.join(os.environ.get('KRAKEN_TOOLCHAINS') or os.path.expanduser('~/.cache/kraken_toolchains'), 'arch', 'usr')
    lib = os.path.join(arch, 'lib')
    for cmd in ([os.environ.get('KT_NODE') or 'node'], ['node'],
                [os.path.join(lib, 'ld-linux-x86-64.so.2'), '--library-path', lib, os.path.join(arch, 'bin', 'node')]):
        try:
            v = subprocess.run(cmd + ['--version'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=30).stdout.decode()
            if int(v.strip().lstrip('v').split('.')[0]) >= 18:
                return cmd
        except (OSError, ValueError, subprocess.TimeoutExpired):
            continue
    return None


WHY = 'needs node 18 or later (on the PATH, or tests/crossbuild/setup.sh)'
