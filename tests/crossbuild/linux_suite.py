#!/usr/bin/env python3
"""linux_suite.py arm64|arch: the build on another Linux (linux.sh), then its
programs run: every decoder, heimdall, and the receiver finding a known
bearing. arm64 runs under qemu: right answers, not a Pi's speed."""
import os
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import checks  # noqa: E402

KIND = sys.argv[1]
FOLDER, LAUNCHER = {'arm64': ('debian', 'qemu-aarch64 -cpu cortex-a72'), 'arch': ('arch', '')}[KIND]
WORK = os.path.join(checks.TC, 'work', '%s-%08x' % (KIND, zlib.crc32(checks.ROOT.encode())))
TREE = os.path.join(WORK, 'tree')

checks.need_toolchains('build-linux-' + KIND)
if checks.build('build', ['bash', os.path.join(checks.ROOT, 'tests/crossbuild/linux.sh'), KIND, WORK, os.environ['KT_JOBS']]):
    checks.programs_there(TREE, ['heimdall_v2/heimdall', 'kraken_doa_v2/kraken_doa', 'librtlsdr/build/src/rtl_test'] +
                          ['kraken_doa_v2/plugins/%s/build/decoder' % p for p in checks.PLUGINS])
    checks.plugins_info(FOLDER, TREE, LAUNCHER, 'decoder')
    checks.check('heimdall starts', '--num-elements' in checks.run_in(
        FOLDER, TREE, 'timeout 60 %s heimdall_v2/heimdall --help 2>&1' % LAUNCHER, 90), 'no help text')
    checks.receiver(FOLDER, TREE, LAUNCHER, 'kraken_doa')
sys.exit(1 if checks.bad else 0)
