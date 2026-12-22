#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A dongle that went silent: found and reset (Linux; run.sh starts this).

  usb_watch.py watch PID LOGFILE   beside a running heimdall (its pid)
  usb_watch.py check PID           print every dongle's transfer rate, touch nothing

A dongle can stop delivering samples while its USB link stays up; restarting
heimdall doesn't bring it back, a USB reset does. heimdall then waits for that
channel and reports "L1 overflow: sample drain fell behind" for the others.
The sign used here is the kernel's count of USB transfers per device (sysfs
urbnum): SILENT_S seconds in a row at under a tenth of the busiest dongle's
rate. All of them silent is no sign (heimdall starting, reopening, stopping).

`watch` then stops heimdall (SIGTERM, SIGKILL after STOP_S), resets only the
silent dongles - only ones that heimdall had open - and exits 3; the caller
starts heimdall again. It prints only once heimdall has gone: until then the
terminal is heimdall's dashboard. Exit 0 = heimdall ended by itself.
docs/dev/run-and-deploy.md, "A silent dongle".
"""
import fcntl
import os
import signal
import sys
import time

SILENT_S = 10        # this long silent while another dongle streams
MIN_RATE = 20        # transfers/s of the busiest one that count as streaming (2.4 MS/s: ~148)
STOP_S = 15          # heimdall's clean shutdown, then SIGKILL
USBDEVFS_RESET = 0x5514   # _IO('U', 20), what usbreset sends
PROC, SYS, DEV = "/proc", "/sys/bus/usb/devices", "/dev/bus/usb"


def read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except (OSError, UnicodeDecodeError):
        return ""


def start_time(pid):
    """The process's start time ("" = gone or a zombie): a reused pid is not it."""
    stat = read("%s/%d/stat" % (PROC, pid)).rpartition(")")[2].split()
    return stat[19] if len(stat) > 19 and stat[0] not in "ZX" else ""


def open_dongles(pid):
    """{sysfs folder: (bus, dev, serial)} of the USB devices pid has open."""
    nodes = set()
    try:
        fds = os.listdir("%s/%d/fd" % (PROC, pid))
    except OSError:
        return {}
    for fd in fds:
        try:
            t = os.readlink("%s/%d/fd/%s" % (PROC, pid, fd))
        except OSError:
            continue
        if t.startswith("/dev/bus/usb/"):   # (an unplugged one ends in " (deleted)")
            p = t.split("/")[-2:]
            if p[0].isdigit() and p[1].isdigit():
                nodes.add((int(p[0]), int(p[1])))
    out = {}
    for name in os.listdir(SYS) if nodes else []:
        d = os.path.join(SYS, name)
        bus, dev = read(d + "/busnum"), read(d + "/devnum")
        if bus.isdigit() and dev.isdigit() and (int(bus), int(dev)) in nodes:
            # RTL-SDRs only: heimdall also has the Wideband's LO open (another device)
            if read(d + "/idProduct") in ("2832", "2838"):
                out[d] = (int(bus), int(dev), read(d + "/serial"))
    return out


class Rates:
    """Transfers per second of each dongle since the last call."""
    def __init__(self):
        self.last = {}

    def __call__(self, dongles):
        now, rates = time.monotonic(), {}
        seen = {}
        for d, key in dongles.items():
            n = read(d + "/urbnum")
            if not n.isdigit():
                continue
            seen[d] = (key, now, int(n))
            old = self.last.get(d)
            if old and old[0] == key and now > old[1]:
                rates[d] = (int(n) - old[2]) / (now - old[1])
        self.last = seen
        return rates


def silent_ones(rates):
    top = max(rates.values(), default=0)
    return {d for d, r in rates.items() if r < top / 10} if top >= MIN_RATE else set()


def usb_reset(bus, dev):
    fd = os.open("%s/%03d/%03d" % (DEV, bus, dev), os.O_WRONLY)
    try:
        fcntl.ioctl(fd, USBDEVFS_RESET, 0)
    finally:
        os.close(fd)


def watch(pid, logfile):
    born = start_time(pid)

    def running():
        return born and start_time(pid) == born

    def log(text):
        try:
            os.makedirs(os.path.dirname(logfile), exist_ok=True)
            with open(logfile, "a") as f:
                f.write(time.strftime("%Y-%m-%d %H:%M:%S ") + text + "\n")
        except OSError:
            pass

    rates, since, refused = Rates(), {}, set()
    while True:
        for _ in range(4):   # (heimdall's own end is noticed within 0.25 s)
            if not running():
                return 0
            time.sleep(0.25)
        dongles = open_dongles(pid)
        quiet = silent_ones(rates(dongles))
        now = time.monotonic()
        since = {d: since.get(d, now) for d in quiet}
        stuck = {d: dongles[d] for d in quiet if now - since[d] >= SILENT_S and d not in refused}
        for d, (bus, dev, serial) in list(stuck.items()):
            if not os.access("%s/%03d/%03d" % (DEV, bus, dev), os.W_OK):
                log("dongle %s sends no samples, but this user may not reset it (udev rule)" % serial)
                refused.add(d)
                del stuck[d]
        if not stuck or not running():
            continue

        names = ", ".join(sorted(s for _, _, s in stuck.values()))
        log("dongle %s sent no samples for %d s - stopping heimdall to reset it" % (names, SILENT_S))
        try:
            os.kill(pid, signal.SIGTERM)
            end = time.monotonic() + STOP_S
            while running() and time.monotonic() < end:
                time.sleep(0.1)
            if running():
                log("heimdall didn't stop within %d s - killed" % STOP_S)
                os.kill(pid, signal.SIGKILL)
                while running():
                    time.sleep(0.1)
        except ProcessLookupError:
            pass
        print("   ! Dongle %s stopped sending samples - resetting it on USB" % names, flush=True)
        for d, (bus, dev, serial) in stuck.items():
            # still the same device at that address?
            if (read(d + "/busnum"), read(d + "/devnum"), read(d + "/serial")) != (str(bus), str(dev), serial):
                log("dongle %s is no longer at %03d/%03d - not reset" % (serial, bus, dev))
                continue
            try:
                usb_reset(bus, dev)
                log("dongle %s reset" % serial)
            except OSError as e:
                log("dongle %s: reset failed: %s" % (serial, e.strerror))
                print("   ! Dongle %s: USB reset failed: %s" % (serial, e.strerror), flush=True)
        time.sleep(2)   # it answers again
        return 3


def check(pid):
    rates = Rates()
    rates(open_dongles(pid))
    time.sleep(2)
    dongles = open_dongles(pid)
    now = rates(dongles)
    quiet = silent_ones(now)
    for d, r in sorted(now.items(), key=lambda x: dongles[x[0]][2]):
        print("%s  %03d/%03d  %4.0f transfers/s%s" % (dongles[d][2], dongles[d][0], dongles[d][1], r,
                                                     "  SILENT" if d in quiet else ""))
    if not now:
        print("no dongles open (heimdall not running, another user's, or still starting)")
    return 1 if quiet else 0


def main(argv):
    signal.signal(signal.SIGINT, signal.SIG_DFL)   # Ctrl+C in the pane: no traceback
    if len(argv) == 4 and argv[1] == "watch" and argv[2].isdigit():
        return watch(int(argv[2]), argv[3])
    if len(argv) == 3 and argv[1] == "check" and argv[2].isdigit():
        return check(int(argv[2]))
    sys.stderr.write("usage: usb_watch.py watch PID LOGFILE | check PID\n")
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
