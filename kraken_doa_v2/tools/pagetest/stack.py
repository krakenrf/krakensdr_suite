#!/usr/bin/env python3
"""A TEST receiver (+ a fake heimdall) beside the live stack, from ANY build (README.md).

    stack.py start <scratch> --exe <kraken_doa> [--scene scenes/uca_three.json | --no-heimdall]
                   [--settings file.json] [--page kraken_doa.html] [--files dir] [--name kdt_xyz] [--base P]
    stack.py stop <scratch>
    stack.py info <scratch>          the ports, URL and pids as JSON

    from stack import Stack
    s = Stack('/scratch/dir', exe='.../kraken_doa', scene='scenes/uca_three.json').start()
    ... s.url, s.ports['web'] ...
    s.stop()

Ports come from a free block of 8 chosen at run time (base: web, +1 DoA HTTP,
+2 AI MCP, +3 heimdall data, +4 heimdall control, +5 web mapper, +6 gpsd,
+7 spare) and reach the receiver as environment variables
(include/net_ports.hpp) - no build per port block. Blocks are registered in
~/.cache/kraken-pagetest-ports so parallel jobs never take the same one.

Process safety: the receiver runs as <scratch>/<name> (a link; the name is
what ps shows - unique per job, and never "kraken_doa", which run.sh's sweep
kills), in its own session, with a scratch HOME and cwd; everything is
stopped by pid only, after its /proc cmdline was checked.
"""
import argparse, json, os, random, shutil, signal, socket, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
REG = os.path.expanduser('~/.cache/kraken-pagetest-ports')
LIVE = {1234, 2947, 8021, 8070, 8079, 8080, 8081, 8091, 8092}
ROLES = ['web', 'doa_http', 'mcp', 'data', 'control', 'mapper', 'gpsd', 'spare']
SERVED = ['array_calculator.html', 'opus-decoder.min.js', 'VERSION', 'web_vendor', 'sigclass.model']


def port_free(p):
    for host in ('0.0.0.0', '127.0.0.1'):
        s = socket.socket()
        try:
            s.bind((host, p))
        except OSError:
            return False
        finally:
            s.close()
    return True


def pid_alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except (OSError, TypeError):
        return False


def cmdline(pid):
    try:
        with open('/proc/%d/cmdline' % pid, 'rb') as f:
            return f.read().replace(b'\0', b' ').decode('utf-8', 'replace')
    except OSError:
        return ''


def listener_pids(port):
    """the pids holding a listening TCP port (ss): more than one while a child the server has just started
    still shares its sockets (until its exec), and the child can come first"""
    try:
        out = subprocess.run(['ss', '-tnlpH', 'sport = :%d' % port], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    return [int(x.split(',')[0]) for x in out.split('pid=')[1:]]


def reserve_block(scratch, base=None):
    """a free block of 8 ports, registered as this scratch folder's; base: that block or fail"""
    os.makedirs(REG, exist_ok=True)
    cands = [base] if base else random.sample(range(20000, 28000, 10), 800)
    for b in cands:
        ports = list(range(b, b + 8))
        if LIVE & set(ports):
            continue
        f = os.path.join(REG, str(b))
        try:
            fd = os.open(f, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
        except FileExistsError:
            try:
                owner = json.load(open(f))
            except (OSError, ValueError):
                owner = {}
            # a dead owner's block (all its pids gone, older than a minute) is free again
            if any(pid_alive(p) for p in owner.get('pids', [])) or time.time() - os.path.getmtime(f) < 60:
                continue
            os.remove(f)
            try:
                fd = os.open(f, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
            except FileExistsError:
                continue
        if not all(port_free(p) for p in ports):
            os.close(fd)
            os.remove(f)
            continue
        os.write(fd, json.dumps({'scratch': scratch, 'pids': [], 't': time.time()}).encode())
        os.close(fd)
        return b
    raise RuntimeError('no free port block' + (' at %d' % base if base else ''))


def register(scratch, base, pids):
    with open(os.path.join(REG, str(base)), 'w') as f:
        json.dump({'scratch': scratch, 'pids': pids, 't': time.time()}, f)


def release(base):
    try:
        os.remove(os.path.join(REG, str(base)))
    except OSError:
        pass


def stop_pid(pid, must_contain, sec=10):
    """SIGTERM pid if its cmdline holds must_contain; SIGKILL after sec. True when gone"""
    if not pid or not pid_alive(pid):
        return True
    if must_contain not in cmdline(pid):
        print('stack: pid %d is not %s any more - left alone' % (pid, must_contain), file=sys.stderr)
        return True
    os.kill(pid, signal.SIGTERM)
    end = time.time() + sec
    while time.time() < end:
        if not pid_alive(pid) or must_contain not in cmdline(pid):
            return True
        time.sleep(0.1)
    if must_contain in cmdline(pid):
        os.kill(pid, signal.SIGKILL)
        time.sleep(0.3)
    return not pid_alive(pid)


class Stack:
    def __init__(self, scratch, exe=None, scene=None, settings=None, page=None, files=None, name=None,
                 base=None, heimdall=True, env=None, args=()):
        self.scratch = os.path.abspath(scratch)
        self.exe = os.path.abspath(exe) if exe else None
        self.scene = os.path.abspath(scene) if scene else os.path.join(HERE, 'scenes', 'uca_three.json')
        self.settings = settings
        self.page = page
        self.files = files
        self.name = name or 'kdt_%04x' % random.randrange(1 << 16)
        self.base = base
        self.heimdall = heimdall
        self.env = env or {}
        self.args = list(args)
        self.state_file = os.path.join(self.scratch, 'stack.json')
        self.state = {}

    @property
    def ports(self):
        return self.state.get('ports', {})

    @property
    def url(self):
        return self.state.get('url')

    def start(self, sec=60):
        if not self.exe or not os.path.isfile(self.exe):
            raise RuntimeError('no receiver executable: %s' % self.exe)
        if len(self.name) > 15 or self.name.startswith('kraken_doa'):
            raise RuntimeError('name %r: at most 15 characters (ps shows 15) and not kraken_doa*' % self.name)
        with open(self.exe, 'rb') as f:
            if b'KRAKEN_HEIMDALL_CONTROL_PORT' not in f.read():
                raise RuntimeError('%s has no port overrides (include/net_ports.hpp): it would use the live ports' % self.exe)
        if os.path.exists(self.state_file):
            old = json.load(open(self.state_file))
            if any(pid_alive(p) for p in old.get('pids', {}).values()):
                raise RuntimeError('a stack is running in %s: stop it first' % self.scratch)
        tree = os.path.dirname(self.exe)
        run = os.path.join(self.scratch, 'run')
        shutil.rmtree(run, ignore_errors=True)
        cwd, home = os.path.join(run, 'cwd'), os.path.join(run, 'home')
        os.makedirs(cwd)
        os.makedirs(home)
        os.symlink(os.path.abspath(self.page) if self.page else os.path.join(tree, 'kraken_doa.html'), os.path.join(cwd, 'kraken_doa.html'))
        for f in SERVED:
            if os.path.exists(os.path.join(tree, f)):
                os.symlink(os.path.join(tree, f), os.path.join(cwd, f))
        if self.files:
            shutil.copytree(self.files, cwd, dirs_exist_ok=True, symlinks=True)
        base = reserve_block(self.scratch, self.base)
        ports = dict(zip(ROLES, range(base, base + 8)))
        st = {}
        if self.settings:
            st = json.load(open(self.settings))
        elif os.path.exists(os.path.join(cwd, 'doa_settings.json')):
            st = json.load(open(os.path.join(cwd, 'doa_settings.json')))
        st['web_mapper_ws_port'] = ports['mapper']
        with open(os.path.join(cwd, 'doa_settings.json'), 'w') as f:
            json.dump(st, f)
        pids = {}
        self.state = {'scratch': self.scratch, 'name': self.name, 'base': base, 'ports': ports,
                      'url': 'https://localhost:%d/' % ports['web'], 'pids': pids, 'exe': self.exe}
        try:
            if self.heimdall:
                fh_log = open(os.path.join(run, 'fh.log'), 'ab')
                p = subprocess.Popen(['/usr/bin/python3', '-I', os.path.join(HERE, 'fake_heimdall.py'), '--scene', self.scene,
                                      '--log', os.path.join(run, 'fh_cmds.jsonl'), '--data-port', str(ports['data']),
                                      '--control-port', str(ports['control'])],
                                     stdin=subprocess.DEVNULL, stdout=fh_log, stderr=fh_log, start_new_session=True, cwd=run)
                pids['heimdall'] = p.pid
                self._save(base, pids)
                self._wait_listen(p, [ports['data'], ports['control']], sec, 'fake heimdall', os.path.join(run, 'fh.log'))
            exe_link = os.path.join(run, self.name)
            os.symlink(self.exe, exe_link)
            env = dict(os.environ)
            env.update({
                'PATH': '/usr/bin:' + env.get('PATH', ''),          # (not conda's python3: debug playback needs numpy)
                'HOME': home,                                       # (the plugin sandbox hides ~/.claude)
                'KRAKEN_PLUGIN_DIR': os.path.join(tree, 'plugins'),
                'KRAKEN_WEB_PORT': str(ports['web']), 'KRAKEN_DOA_HTTP_PORT': str(ports['doa_http']),
                'KRAKEN_AI_MCP_PORT': str(ports['mcp']),
                'KRAKEN_HEIMDALL_DATA_PORT': str(ports['data']), 'KRAKEN_HEIMDALL_CONTROL_PORT': str(ports['control']),
                'KRAKEN_GPSD_HOST': '127.0.0.1', 'KRAKEN_GPSD_PORT': str(ports['gpsd']),
                'KRAKEN_DOA_VERBOSE_LOG': '1', 'KRAKEN_DOA_NO_TUI': '1',
            })
            env.update(self.env)
            self._rx = ([exe_link] + self.args, cwd, env)
            self._run_receiver(sec)
        except Exception:
            self.stop()
            raise
        return self

    def _run_receiver(self, sec):
        cmd, cwd, env = self._rx
        log = os.path.join(self.scratch, 'run', 'rx.log')
        with open(log, 'ab') as f:
            p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=f, stderr=f, start_new_session=True, cwd=cwd, env=env)
        self.state['pids']['receiver'] = p.pid
        self._save(self.state['base'], self.state['pids'])
        self._wait_listen(p, [self.state['ports']['web']], sec, 'receiver', log)

    def restart_receiver(self, sec=60):
        """the receiver alone stopped and started again in its folder: what it saved is there again"""
        if not stop_pid(self.state['pids'].get('receiver'), self.name):
            raise RuntimeError('the receiver does not stop')
        self._run_receiver(sec)

    def _save(self, base, pids):
        with open(self.state_file, 'w') as f:
            json.dump(self.state, f, indent=1)
        register(self.scratch, base, list(pids.values()))

    @staticmethod
    def _wait_listen(proc, ports, sec, what, log):
        end = time.time() + sec
        while time.time() < end:
            if proc.poll() is not None:
                raise RuntimeError('%s exited at once (%s): %s' % (what, proc.returncode, open(log, errors='replace').read()[-600:]))
            got = [listener_pids(p) for p in ports]
            if all(proc.pid in g for g in got):
                return
            if any(g and proc.pid not in g for g in got):
                raise RuntimeError('%s: a port of %s is held by another process (%s)' % (what, ports, got))
            time.sleep(0.1)
        raise RuntimeError('%s not listening on %s after %d s' % (what, ports, sec))

    def stop(self):
        if not self.state and os.path.exists(self.state_file):
            self.state = json.load(open(self.state_file))
        pids = self.state.get('pids', {})
        ok = stop_pid(pids.get('receiver'), self.state.get('name', '\0'))
        ok = stop_pid(pids.get('heimdall'), 'fake_heimdall.py') and ok
        if ok and self.state.get('base'):
            release(self.state['base'])
        if ok and os.path.exists(self.state_file):
            os.remove(self.state_file)
        return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    a = sub.add_parser('start')
    a.add_argument('scratch')
    a.add_argument('--exe', required=True)
    a.add_argument('--scene')
    a.add_argument('--no-heimdall', action='store_true')
    a.add_argument('--settings')
    a.add_argument('--page')
    a.add_argument('--files', help='a folder copied into the receiver\'s cwd (offline_maps/, roads/, ...)')
    a.add_argument('--name')
    a.add_argument('--base', type=int)
    for c in ('stop', 'info'):
        sub.add_parser(c).add_argument('scratch')
    o = ap.parse_args()
    if o.cmd == 'start':
        s = Stack(o.scratch, exe=o.exe, scene=o.scene, settings=o.settings, page=o.page, files=o.files,
                  name=o.name, base=o.base, heimdall=not o.no_heimdall).start()
        print(json.dumps(s.state))
    elif o.cmd == 'stop':
        print('stopped' if Stack(o.scratch).stop() else 'NOT all stopped')
    else:
        print(open(os.path.join(os.path.abspath(o.scratch), 'stack.json')).read())


if __name__ == '__main__':
    main()
