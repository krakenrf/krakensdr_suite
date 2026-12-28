#!/usr/bin/env python3
"""A decoder plugin that misbehaves (installed as plugins/<mode>/build/decoder);
the mode is its folder's name."""
import json
import os
import random
import struct
import sys
import time

MODE = os.path.basename(os.path.dirname(os.path.dirname(os.path.abspath(sys.argv[0]))))
INFO = {'id': MODE, 'name': 'Bad ' + MODE, 'category': 'Test', 'version': '1', 'sample_rate': 48000, 'min_vfo_rate': 12500,
        'map': True, 'messages': True, 'talkers': True, 'voice': True, 'video': True, 'tunes': True,
        'options_tsv': 'a\tA\t1\t1=One|2=Two\thelp\nb\tB\t\t\t'}


def out(b):
    sys.stdout.buffer.write(b)
    sys.stdout.buffer.flush()


def msg(t, b=b''):
    return struct.pack('<II', t, len(b)) + b


def info():
    if MODE == 'badinfo':     # numbers that are not JSON
        s = json.dumps(INFO)
        return s.replace('"min_vfo_rate": 12500', '"min_vfo_rate": nan, "fixed_freq_hz": 1e999, "array_burst_s": nan')
    if MODE == 'badtext':     # markup, control characters, broken UTF-8
        d = dict(INFO, description='<script>x()</script>"\\\'\x01\x1f', author='\ud800\udfff', category='a' * 100000)
        return json.dumps(d)
    if MODE == 'badcut':
        return json.dumps(INFO)[:70]
    return json.dumps(INFO)


def numbers(r):
    return r.choice(['nan', 'inf', '-inf', '1e999', '-1e300', '1e18', '-1', '0', '', '18446744073709551616', '9223372036854775807', 'x',
                     '1.5', '100', '-41.2', '174.8', '3600', '0x1p5000', '1,1', '-0'])


def text(r):
    return r.choice(['', 'id', 'id1', 'id2', '<b>&"\'', '\u6f22\U0001f600', '\ud800', '\x01\x02\n\t', 'a' * 70, 'b' * 5000, '\\', '{"a":1}', 'p', 'k'])


def fields(r, n):
    return '\0'.join(numbers(r) if r.random() < .55 else text(r) for _ in range(n)).encode('utf-8', 'surrogatepass')


def fuzz(r):
    t = r.randrange(16, 60)
    c = r.randrange(8)
    if c == 0:
        b = r.randbytes(r.randrange(0, 200))
    elif c == 1:
        b = struct.pack('<%df' % 40, *[r.choice([float('nan'), float('inf'), 1e38, -1e38, 0, 1, -3.5]) for _ in range(40)])
    elif c == 2:
        b = struct.pack('<%dI' % 20, *[r.choice([0, 1, 2, 5, 8, 255, 65535, 1 << 31, (1 << 32) - 1]) for _ in range(20)]) + r.randbytes(r.randrange(100))
    elif c == 3:              # a covariance list in the middle
        m = r.randrange(0, 10)
        b = fields(r, r.randrange(1, 12)) + b'\0%d\0' % m + ','.join(numbers(r) for _ in range(2 * m * m)).encode()
    elif c == 4 and r.random() < .1:
        b = fields(r, 3) + b'\0' + b'7' * r.randrange(1 << 20 - 1 - 20)
    else:
        b = fields(r, r.randrange(0, 45))
    return msg(t, b[:1 << 20])


def serve():
    if sys.platform != 'win32':
        import fcntl
        fcntl.fcntl(0, fcntl.F_SETFL, fcntl.fcntl(0, fcntl.F_GETFL) & ~os.O_NONBLOCK)
    r = random.Random(int(os.environ.get('KT_SEED', '1')))
    f = os.path.join(os.environ.get('KT_MARKS', '.'), MODE)
    with open(f, 'a') as m:   # (how often it was started)
        m.write('s')
    if MODE == 'badgarbage':
        out(r.randbytes(200000))
    elif MODE == 'badlength':
        out(struct.pack('<II', 17, 0xffffffff) + b'x' * 100)
    elif MODE == 'badhalf':
        out(struct.pack('<II', 17, 100) + b'x' * 50)
        return
    elif MODE == 'badexit':
        return
    elif MODE == 'badstderr':
        for _ in range(200):
            sys.stderr.write('e' * 100000)
    elif MODE == 'badnoread':
        time.sleep(3600)
    elif MODE == 'badflood':
        b = b''.join(msg(17, struct.pack('<f', 0) + b'event %d' % i) + msg(26, b'key%d\0a\0b' % i) + msg(23, b'id%d\0001\0002\0l\0k' % i) for i in range(20000))
        while True:
            out(b)
    elif MODE == 'badfuzz':
        import select
        t0 = time.time()
        while True:
            # what the host sends is read (and its SYNCs answered, or every
            # report counts as one of before the start)
            while select.select([0], [], [], 0)[0]:
                h = sys.stdin.buffer.read(8)
                if len(h) < 8:
                    return
                t, n = struct.unpack('<II', h)
                p = sys.stdin.buffer.read(n)
                if t == 5:
                    out(msg(22, p[:4]))
            if time.time() - t0 < float(os.environ.get('KT_FUZZ_S', '20')):
                out(b''.join(fuzz(r) for _ in range(30)))
            time.sleep(0.02)
    while sys.stdin.buffer.read(65536):
        pass


if __name__ == '__main__':
    if '--info' in sys.argv:
        out(info().encode('utf-8', 'surrogatepass'))
    else:
        serve()
