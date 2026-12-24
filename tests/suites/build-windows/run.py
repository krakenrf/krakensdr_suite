#!/usr/bin/env python3
"""The Windows build, made and run here (tests/crossbuild/windows.sh): every
program builds, needs only DLLs Windows has, starts, and the receiver serves
its page and finds a known bearing. What it can't see: the USB driver, real
Windows' console, firewall, power and file-lock behaviour."""
import os
import re
import sys
import zlib

sys.path.insert(0, os.path.join(os.environ['KT_ROOT'], 'tests/crossbuild'))
import checks  # noqa: E402
from checks import PLUGINS, ROOT, TC, check  # noqa: E402

WORK = os.path.join(TC, 'work', 'windows-%08x' % zlib.crc32(ROOT.encode()))
TREE = os.path.join(WORK, 'tree')


def in_arch(cmd):
    return checks.run_in('arch', TREE, cmd)


def programs():
    there = checks.programs_there(TREE, [
        'heimdall_v2/heimdall.exe', 'kraken_doa_v2/kraken_doa.exe', 'krakensdr.exe',
        'librtlsdr/build/src/rtl_test.exe', 'librtlsdr/build/src/rtl_eeprom.exe',
        'kraken_doa_v2/plugins/lib/build/codecs.exe'] + ['kraken_doa_v2/plugins/%s/build/decoder.exe' % p for p in PLUGINS])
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
    checks.plugins_info('arch', TREE, 'wine', 'decoder.exe')
    check('heimdall.exe starts', '--num-elements' in in_arch('timeout 30 wine heimdall_v2/heimdall.exe --help 2>&1'), 'no help text')
    check('krakensdr.exe starts', '--headless' in in_arch('timeout 30 wine krakensdr.exe --help 2>&1'), 'no help text')


checks.need_toolchains('build-windows')
if checks.build('windows/build.sh', ['bash', os.path.join(ROOT, 'tests/crossbuild/windows.sh'), WORK, os.environ['KT_JOBS']]):
    programs()
    checks.receiver('arch', TREE, 'wine', 'kraken_doa.exe')
sys.exit(1 if checks.bad else 0)
