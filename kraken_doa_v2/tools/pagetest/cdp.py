#!/usr/bin/env python3
"""Headless Chromium over the DevTools protocol, for page tests (README.md).

    import cdp
    b = cdp.Browser('/scratch/dir', 'j1')          # GPU WebGL unless PAGETEST_GPU=0
    p = b.page(w=1600, h=1000)                      # or mobile=True, w=400, h=800
    p.goto(stack.url)                               # e.g. https://localhost:<port>/
    p.wait("ws && ws.readyState === 1", 20)
    p.click('#some-button')                         # real mouse events (focus, :hover)
    p.shot('after-click')                           # <scratch>/shots/after-click.png
    b.close()

Talks to the browser over --remote-debugging-pipe (no port to collide with
other jobs) with the standard library only. Every browser gets its own
fresh profile under the scratch folder, no internet (localhost only) unless
allow_net=True, muted audio, and the page's certificate accepted.
"""
import base64, fcntl, glob, json, os, shutil, subprocess, sys, threading, time

PW = os.path.expanduser('~/.cache/ms-playwright')

# WebGL on the GPU (MapLibre's vector maps): without these flags the headless
# browser renders WebGL in SwiftShader on the CPU - measured on the page in
# drive mode with the map moving: 11 fps and 8 cores, against 60 fps and 0.8
# cores on the RTX 3060 (README.md "Why the GPU").
GPU_FLAGS = ['--enable-gpu', '--ignore-gpu-blocklist', '--use-angle=vulkan',
             '--enable-features=Vulkan,VulkanFromANGLE', '--disable-vulkan-surface']


def find_chrome(full=False):
    """PAGETEST_CHROME, else the newest Playwright headless shell (full=True: the full Chromium)"""
    e = os.environ.get('PAGETEST_CHROME')
    if e:
        return e
    pat = 'chromium-*/chrome-linux64/chrome' if full else 'chromium_headless_shell-*/chrome-headless-shell-linux64/chrome-headless-shell'
    found = sorted(glob.glob(os.path.join(PW, pat)), key=lambda p: int(''.join(c for c in p.split('/')[-3] if c.isdigit()) or 0))
    if not found:
        raise RuntimeError('no Chromium under %s (set PAGETEST_CHROME)' % PW)
    return found[-1]


class CdpError(RuntimeError):
    pass


class Browser:
    """One headless browser. gpu: None = PAGETEST_GPU (default on); full: the full
    Chromium with --headless=new (certificate warnings, extensions) instead of the shell;
    cert_errors: False shows the certificate warning page as a user gets it."""

    def __init__(self, scratch, name, gpu=None, full=False, allow_net=False, cert_errors=True, extra=(), w=1600, h=1000):
        self.scratch = os.path.abspath(scratch)
        self.name = name
        self.prof = os.path.join(self.scratch, 'prof-' + name)
        self.shots = os.path.join(self.scratch, 'shots')
        shutil.rmtree(self.prof, ignore_errors=True)
        os.makedirs(self.prof)
        os.makedirs(self.shots, exist_ok=True)
        if gpu is None:
            gpu = os.environ.get('PAGETEST_GPU', '1') != '0'
        self.gpu = gpu
        args = [find_chrome(full), '--remote-debugging-pipe', '--user-data-dir=' + self.prof,
                '--no-proxy-server', '--password-store=basic', '--mute-audio', '--no-first-run',
                '--no-default-browser-check', '--autoplay-policy=no-user-gesture-required',
                '--window-size=%d,%d' % (w, h)]
        if full:
            args.append('--headless=new')
        if cert_errors:
            args.append('--ignore-certificate-errors')
        if not allow_net:
            args.append('--host-resolver-rules=MAP * ~NOTFOUND , EXCLUDE localhost, EXCLUDE 127.0.0.1')
        if gpu:
            args += GPU_FLAGS
        args += list(extra)
        args.append('about:blank')
        # fd 3: commands to the browser, fd 4: its answers
        cmd_r, self._cmd_w = os.pipe()
        self._rsp_r, rsp_w = os.pipe()

        def fds():
            a = fcntl.fcntl(cmd_r, fcntl.F_DUPFD, 100)
            b = fcntl.fcntl(rsp_w, fcntl.F_DUPFD, 100)
            os.dup2(a, 3)
            os.dup2(b, 4)

        self.log = open(os.path.join(self.scratch, 'chrome-%s.log' % name), 'ab')
        self.p = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=self.log, stderr=self.log,
                                  pass_fds=(3, 4), preexec_fn=fds, start_new_session=True)
        os.close(cmd_r)
        os.close(rsp_w)
        with open(os.path.join(self.scratch, 'chrome-%s.pid' % name), 'w') as f:
            f.write('%d\n' % self.p.pid)
        self._seq = 0
        self._lock = threading.Lock()
        self._cv = threading.Condition()
        self._replies = {}
        self._sessions = {}
        self.closed = False
        threading.Thread(target=self._reader, daemon=True).start()
        self.version = self.send('Browser.getVersion')['product']
        self.renderer = None

    # --- the pipe ---
    def _reader(self):
        buf = b''
        while True:
            try:
                d = os.read(self._rsp_r, 1 << 20)
            except OSError:
                d = b''
            if not d:
                break
            buf += d
            while b'\0' in buf:
                raw, buf = buf.split(b'\0', 1)
                try:
                    m = json.loads(raw)
                except ValueError:
                    continue
                if 'id' in m:
                    with self._cv:
                        self._replies[m['id']] = m
                        self._cv.notify_all()
                else:
                    pg = self._sessions.get(m.get('sessionId'))
                    if pg:
                        pg._event(m.get('method'), m.get('params') or {})
        self.closed = True
        with self._cv:
            self._cv.notify_all()

    def send(self, method, session=None, timeout=60, **params):
        with self._lock:
            self._seq += 1
            i = self._seq
            m = {'id': i, 'method': method, 'params': params}
            if session:
                m['sessionId'] = session
            os.write(self._cmd_w, json.dumps(m).encode() + b'\0')
        end = time.time() + timeout
        with self._cv:
            while i not in self._replies:
                left = end - time.time()
                if left <= 0 or self.closed:
                    raise CdpError('%s: no answer%s' % (method, ' (browser gone)' if self.closed else ''))
                self._cv.wait(left)
            r = self._replies.pop(i)
        if 'error' in r:
            raise CdpError('%s: %s' % (method, r['error'].get('message')))
        return r.get('result', {})

    # --- pages ---
    def page(self, w=1600, h=1000, mobile=False, scale=1, touch=None):
        t = self.send('Target.createTarget', url='about:blank')['targetId']
        s = self.send('Target.attachToTarget', targetId=t, flatten=True)['sessionId']
        pg = Page(self, t, s)
        self._sessions[s] = pg
        pg.init(w, h, mobile, scale, mobile if touch is None else touch)
        if self.renderer is None:
            self.renderer = pg.webgl_renderer()
            soft = 'SwiftShader' in (self.renderer or '') or not self.renderer
            if self.gpu and soft:
                print('pagetest: WebGL is NOT on the GPU (%s) - map tests will be slow' % self.renderer, file=sys.stderr, flush=True)
        return pg

    def close(self):
        if self.p.poll() is None:
            try:
                self.send('Browser.close', timeout=5)
            except CdpError:
                pass
            try:
                self.p.wait(5)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        for fd in (self._cmd_w, self._rsp_r):
            try:
                os.close(fd)
            except OSError:
                pass
        self.log.close()
        try:
            os.remove(os.path.join(self.scratch, 'chrome-%s.pid' % self.name))
        except OSError:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()


class Page:
    """One tab. Collects uncaught exceptions (exc), console errors / warnings (console),
    WebSocket frames (ws_rx / ws_tx: (time, text or None for binary, byte length))."""

    def __init__(self, br, target, session):
        self.br, self.target, self.session = br, target, session
        self.exc, self.console, self.ws_rx, self.ws_tx, self.requests = [], [], [], [], []
        self.handlers = []   # fn(method, params) for any other event

    def init(self, w, h, mobile, scale, touch):
        for m in ('Page.enable', 'Runtime.enable', 'Network.enable'):
            self.cdp(m)
        self.size(w, h, mobile, scale, touch)

    def _event(self, method, p):
        if method == 'Runtime.exceptionThrown':
            d = p.get('exceptionDetails', {})
            self.exc.append((d.get('exception') or {}).get('description') or d.get('text'))
        elif method == 'Runtime.consoleAPICalled' and p.get('type') in ('error', 'warning', 'assert'):
            self.console.append(p['type'] + ': ' + ' '.join(str(a.get('value', a.get('description', ''))) for a in p.get('args', [])))
        elif method == 'Network.webSocketFrameReceived':
            r = p.get('response', {})
            self.ws_rx.append((time.time(), r.get('payloadData') if r.get('opcode') == 1 else None, len(r.get('payloadData', ''))))
        elif method == 'Network.webSocketFrameSent':
            r = p.get('response', {})
            self.ws_tx.append((time.time(), r.get('payloadData') if r.get('opcode') == 1 else None, len(r.get('payloadData', ''))))
        elif method == 'Network.requestWillBeSent':
            self.requests.append(p.get('request', {}).get('url'))
        for fn in self.handlers:
            fn(method, p)

    def cdp(self, method, timeout=60, **params):
        return self.br.send(method, session=self.session, timeout=timeout, **params)

    def size(self, w, h, mobile=False, scale=1, touch=False):
        self.cdp('Emulation.setDeviceMetricsOverride', width=w, height=h, deviceScaleFactor=scale, mobile=mobile)
        self.cdp('Emulation.setTouchEmulationEnabled', enabled=bool(touch))

    # --- script ---
    def ev(self, expr, timeout=60):
        """the value of a JS expression (promises awaited); raises on a thrown error"""
        r = self.cdp('Runtime.evaluate', timeout=timeout, expression=expr, returnByValue=True, awaitPromise=True)
        if 'exceptionDetails' in r:
            d = r['exceptionDetails']
            raise CdpError('ev: ' + ((d.get('exception') or {}).get('description') or d.get('text', '')))
        return r.get('result', {}).get('value')

    def wait(self, expr, sec=10, step=0.1):
        """True as soon as expr is truthy (errors count as false), False after sec"""
        end = time.time() + sec
        while True:
            try:
                if self.ev(expr):
                    return True
            except CdpError:
                pass
            if time.time() >= end:
                return False
            time.sleep(step)

    def on_new_document(self, js):
        """run js before the page's own scripts on every load (stubs, recorders)"""
        self.cdp('Page.addScriptToEvaluateOnNewDocument', source=js)

    def goto(self, url, sec=30):
        self.cdp('Page.navigate', url=url)
        return self.wait("document.readyState === 'complete'", sec)

    # --- input (real events: focus, :hover, pointer events as a user makes them) ---
    def xy(self, sel):
        """the centre of the first visible element matching sel (scrolled into view), or None"""
        return self.ev("(()=>{for (const e of document.querySelectorAll(%s)) { const r0 = e.getBoundingClientRect();"
                       " if (!r0.width || !r0.height) continue; e.scrollIntoView({block:'nearest', inline:'nearest'});"
                       " const r = e.getBoundingClientRect(); return [r.left + r.width/2, r.top + r.height/2]; } return null})()"
                       % json.dumps(sel))

    def mouse(self, x, y, typ='click', button='left'):
        self.cdp('Input.dispatchMouseEvent', type='mouseMoved', x=x, y=y)
        if typ == 'move':
            return
        n = 2 if typ == 'dblclick' else 1
        for c in range(1, n + 1):
            self.cdp('Input.dispatchMouseEvent', type='mousePressed', x=x, y=y, button=button, clickCount=c)
            self.cdp('Input.dispatchMouseEvent', type='mouseReleased', x=x, y=y, button=button, clickCount=c)

    def click(self, sel, button='left'):
        p = self.xy(sel)
        if not p:
            raise CdpError('not on screen: ' + sel)
        self.mouse(p[0], p[1], button=button)
        return p

    def tap(self, x, y):
        """a touch tap: start and end sent back to back - with a gap past the page's
        tooltip hold (550 ms, easily reached on a loaded machine) the tap shows help, not a click"""
        pt = [{'x': x, 'y': y}]
        self.br.send('Input.dispatchTouchEvent', session=self.session, type='touchStart', touchPoints=pt)
        self.br.send('Input.dispatchTouchEvent', session=self.session, type='touchEnd', touchPoints=[])

    def drag(self, x0, y0, x1, y1, steps=10):
        self.cdp('Input.dispatchMouseEvent', type='mouseMoved', x=x0, y=y0)
        self.cdp('Input.dispatchMouseEvent', type='mousePressed', x=x0, y=y0, button='left', clickCount=1)
        for i in range(1, steps + 1):
            self.cdp('Input.dispatchMouseEvent', type='mouseMoved', x=x0 + (x1 - x0) * i / steps, y=y0 + (y1 - y0) * i / steps, button='left', buttons=1)
        self.cdp('Input.dispatchMouseEvent', type='mouseReleased', x=x1, y=y1, button='left', clickCount=1)

    def wheel(self, x, y, dy):
        self.cdp('Input.dispatchMouseEvent', type='mouseWheel', x=x, y=y, deltaX=0, deltaY=dy)

    KEYS = {'Enter': (13, '\r'), 'Escape': (27, ''), 'Tab': (9, '\t'), 'Backspace': (8, ''), 'Delete': (46, ''),
            'ArrowUp': (38, ''), 'ArrowDown': (40, ''), 'ArrowLeft': (37, ''), 'ArrowRight': (39, ''),
            'Home': (36, ''), 'End': (35, ''), 'PageUp': (33, ''), 'PageDown': (34, ''), ' ': (32, ' ')}

    def key(self, k, modifiers=0):
        code, text = self.KEYS.get(k, (ord(k.upper()[0]) if len(k) == 1 else 0, k if len(k) == 1 else ''))
        base = dict(key=k, windowsVirtualKeyCode=code, modifiers=modifiers)
        self.cdp('Input.dispatchKeyEvent', type='keyDown' if text else 'rawKeyDown', text=text, **base)
        self.cdp('Input.dispatchKeyEvent', type='keyUp', **base)

    def type(self, text):
        self.cdp('Input.insertText', text=text)

    def fill(self, sel, text, enter=False):
        """click into a field, select what is there, type text over it"""
        self.click(sel)
        self.ev("(()=>{const e=document.activeElement; if (e && e.select) e.select(); return 1})()")
        self.type(text)
        if enter:
            self.key('Enter')

    # --- reading ---
    def text(self, sel):
        return self.ev("(()=>{const e=document.querySelector(%s); return e ? e.textContent : null})()" % json.dumps(sel))

    def shown(self, sel):
        return bool(self.ev("(()=>{const e=document.querySelector(%s); if (!e) return false; const r=e.getBoundingClientRect();"
                            " return r.width > 0 && r.height > 0 && getComputedStyle(e).visibility !== 'hidden'})()" % json.dumps(sel)))

    def tip(self, sel):
        """a control's help text: the page moves a hovered control's title to data-tip"""
        return self.ev("(()=>{const e=document.querySelector(%s); if (!e) return null;"
                       " return typeof tipText === 'function' ? tipText(e) : (e.title || e.getAttribute('data-tip'))})()" % json.dumps(sel))

    def webgl_renderer(self):
        return self.ev("(()=>{try{const g=document.createElement('canvas').getContext('webgl2')||document.createElement('canvas').getContext('webgl');"
                       " if(!g) return null; const d=g.getExtension('WEBGL_debug_renderer_info');"
                       " const r=d?g.getParameter(d.UNMASKED_RENDERER_WEBGL):g.getParameter(g.RENDERER);"
                       " const l=g.getExtension('WEBGL_lose_context'); if(l) l.loseContext(); return r}catch(e){return null}})()")

    def shot(self, name, full=False):
        """a PNG in <scratch>/shots/<name>.png; returns its path"""
        r = self.cdp('Page.captureScreenshot', format='png', captureBeyondViewport=full)
        path = os.path.join(self.br.shots, name + '.png')
        with open(path, 'wb') as f:
            f.write(base64.b64decode(r['data']))
        return path

    def downloads_to(self, folder):
        """let the page download into folder (a later file of the same name overwrites: watch size / mtime)"""
        os.makedirs(folder, exist_ok=True)
        self.br.send('Browser.setDownloadBehavior', behavior='allow', downloadPath=os.path.abspath(folder))

    def errors(self):
        return list(self.exc) + [c for c in self.console if c.startswith('error')]

    def close(self):
        try:
            self.br.send('Target.closeTarget', targetId=self.target, timeout=10)
        except CdpError:
            pass
        self.br._sessions.pop(self.session, None)
