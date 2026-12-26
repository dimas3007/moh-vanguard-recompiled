"""Input test: drives the real window with window messages and reads the result from the game.

python tools/test/input_test.py <iso> [part ...] [--level 1_2] [--log file] [NAME=value ...]

Parts: look, actions, focus, pause, window, raw, toggles, rebind, gamepad (default: the first five; the others
start the game again with other settings). NAME=value are extra environment variables.
The window opens in the background (MOH_WINDOW_BACKGROUND=1): it takes neither the focus nor the
pointer. Keys, buttons and wheel are posted to it as window messages; raw mouse motion cannot be posted,
so it comes from the script command "motion", which calls the same entry point as the window.
"raw" checks the device path: move the mouse by hand while it runs. It listens to the same WM_INPUT
messages as the game and compares the sum of the counts with the angle the view turned."""
import ctypes
import os
import re
import subprocess
import sys
import threading
import time
from ctypes import wintypes as W

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
u = ctypes.windll.user32
ctypes.windll.shcore.SetProcessDpiAwareness(2)
u.PostMessageW.argtypes = (W.HWND, W.UINT, ctypes.c_size_t, ctypes.c_ssize_t)

# name: (virtual key, scan code)
KEYS = dict(w=(0x57, 0x11), a=(0x41, 0x1E), s=(0x53, 0x1F), d=(0x44, 0x20), c=(0x43, 0x2E), z=(0x5A, 0x2C),
            space=(0x20, 0x39), shift=(0x10, 0x2A), ctrl=(0x11, 0x1D), alt=(0x12, 0x38), r=(0x52, 0x13), q=(0x51, 0x10),
            g=(0x47, 0x22), v=(0x56, 0x2F), f=(0x46, 0x21), e=(0x45, 0x12), k=(0x4B, 0x25), j=(0x4A, 0x24), x=(0x58, 0x2D),
            esc=(0x1B, 1), enter=(0x0D, 0x1C), tab=(9, 0x0F), f1=(0x70, 0x3B), f11=(0x7A, 0x57),
            up=(0x26, 0x148), down=(0x28, 0x150), left=(0x25, 0x14B), right=(0x27, 0x14D))
KEYS.update({'1': (0x31, 2), '2': (0x32, 3)})
AIMING, SPRINTING, BUSY = 0x02000000, 0x00100000, 0x20000800
FIRE, RELOAD, USE, MELEE, WEAPON, JUMP = '0F', '10', '0C', '17', '14', '0A'  # ids in the game's action table


class Game:
    files = 'input'  # start of the names in build/run

    def __init__(self, iso, level, log, env):
        run = os.path.join(ROOT, 'build', 'run')
        os.makedirs(run, exist_ok=True)
        self.live = os.path.join(run, self.files + '_live.txt')
        open(self.live, 'w').close()
        with open(os.path.join(run, self.files + '_start.txt'), 'w') as f:
            f.write('live build/run/%s_live.txt\n' % self.files)
        e = dict(os.environ, MOH_INPUT_LOG='1', MOH_WINDOW_BACKGROUND='1', MOH_AUDIO_DEVICE='0', MOH_FMV='0',
                 MOH_START_LEVEL=level, **env)
        self.p = subprocess.Popen([os.path.join(ROOT, 'build', 'moh_vanguard.exe'), '--script', 'build/run/%s_start.txt' % self.files,
                                   '--window', iso], cwd=ROOT, env=e, stdin=subprocess.DEVNULL, stdout=open(log, 'w'),
                                  stderr=subprocess.STDOUT, creationflags=0x40)  # idle priority
        self.log, self.n, self.last, self.hw = log, 0, '', None
        self.ok = self.bad = 0
        t = time.time()
        while not self.hw and time.time() - t < 90:
            self.hw = self.find()
            time.sleep(0.2)
        self.check('window opened, focus not taken', self.hw and u.GetForegroundWindow() != self.hw)

    def find(self):
        out = []

        @ctypes.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
        def cb(h, _):
            pid = W.DWORD()
            u.GetWindowThreadProcessId(h, ctypes.byref(pid))
            if pid.value == self.p.pid and u.IsWindowVisible(h) and 'Medal' in self.text(h):
                out.append(h)
            return True
        u.EnumWindows(cb, 0)
        return out[0] if out else None

    @staticmethod
    def text(h):
        b = ctypes.create_unicode_buffer(200)
        u.GetWindowTextW(h, b, 200)
        return b.value

    def mode(self):
        return self.text(self.hw).split('|')[-1].strip()

    # script side
    def do(self, cmds, timeout=60):
        """Runs script commands and returns what they printed."""
        # The checks count frames of 1/60 s. With fps = display they are shorter: wait for the time as well.
        cmds = re.sub(r'\bframes (\d+)', lambda m: 'frames %s;wait %d' % (m[1], int(m[1]) * 17), cmds)
        self.n += 1
        key = '%08X' % (0x100000 + self.n * 4)
        with open(self.log, errors='ignore') as f:
            f.seek(0, 2)
            pos = f.tell()
            with open(self.live, 'a') as o:
                o.write(cmds.replace(';', '\n') + '\npeek ' + key + '\n')
            out, t = '', time.time()
            while 'PEEK] ' + key not in out and time.time() - t < timeout and self.p.poll() is None:
                time.sleep(0.03)
                f.seek(pos)
                out = f.read()
        return out

    def state(self, cmds=''):
        for _ in range(40):
            m = re.findall(r'\[PLAYER\] (.*upd=\d+.*)', self.do((cmds + ';' if cmds else '') + 'player'))
            if m:
                s = dict(re.findall(r'(\w+)=(\([^)]*\)|\S*)', m[-1]))
                s['given'] = s['given'].strip(',').split(',')
                s['pos'] = eval(s['pos'])
                for k in ('yaw', 'pitch', 'fov', 'dt', 'time'):
                    s[k] = float(s[k])
                s['flags'] = int(s['flags'], 16)
                self.last = s
                return s
            cmds = ''
            if self.p.poll() is not None:
                raise SystemExit('the game ended')
            time.sleep(0.2)
        raise SystemExit('no player state')

    def until(self, f, timeout=25):
        t = time.time()
        while True:
            s = self.state('frames 2')
            if f(s) or time.time() - t > timeout:
                return s

    def ready(self):
        """The player may have been shot (stance 3): wait for the restart."""
        s = self.until(lambda s: s['play'] == '1' and s['stance'] == '2' and not s['flags'] & BUSY, 90)
        if s['play'] != '1' or s['stance'] != '2':
            self.check('player ready', False)
        return self.state('frames 6')

    # window side
    def dn(self, k, sysk=0):
        v, sc = KEYS[k]
        u.PostMessageW(self.hw, 0x104 if sysk else 0x100, v, 1 | (sc << 16) | (sysk << 29))

    def up(self, k, sysk=0):
        v, sc = KEYS[k]
        u.PostMessageW(self.hw, 0x105 if sysk else 0x101, v, 1 | (sc << 16) | 0xC0000000 | (sysk << 29))

    def tap(self, k, t=0.03):
        self.dn(k)
        time.sleep(t)
        self.up(k)

    def button(self, b, down):
        m = dict(l=(0x201, 0x202, 1), r=(0x204, 0x205, 2))[b]
        u.PostMessageW(self.hw, m[0 if down else 1], m[2] if down else 0, 0x00C80190)

    def wheel(self, n):
        u.PostMessageW(self.hw, 0x20A, (n * 120 & 0xFFFF) << 16, 0x00C80190)

    def check(self, name, c, info=''):
        self.ok += bool(c)
        self.bad += not c
        print('  PASS' if c else '  FAIL', name, info if info != '' else '', flush=True)
        if not c and self.last:
            print('      ', self.last, flush=True)

    def wait_play(self):
        t = time.time()
        while time.time() - t < 900:
            m = re.findall(r'play=1 .*flags=(\w+)', self.do('player'))
            if m and not int(m[-1], 16) & BUSY:
                break
            if self.p.poll() is not None:
                raise SystemExit('the game ended')
            time.sleep(1)
        s = self.until(lambda s: self.mode() == 'gameplay')
        self.check('level started, gameplay keys active', self.mode() == 'gameplay', 'after %.0f s, frame %.0f ms' % (time.time() - t, s['dt'] * 1000))

    def close(self):
        if self.p.poll() is None:  # the file belongs to the next game otherwise
            with open(self.live, 'a') as f:
                f.write('exit\n')
        try:
            self.p.wait(30)
        except subprocess.TimeoutExpired:
            self.p.kill()
        print('  passed %d, failed %d, exit code %s' % (self.ok, self.bad, self.p.returncode), flush=True)


def dist(a, b):
    return ((a['pos'][0] - b['pos'][0]) ** 2 + (a['pos'][1] - b['pos'][1]) ** 2) ** 0.5


def seen(g, name, press, wanted, release=None):
    g.state()
    press()
    s = g.until(lambda s: all(i in s['given'] for i in wanted), 15)
    if release:
        release()
    g.check(name, all(i in s['given'] for i in wanted), s['given'])


def actions(g):
    s = g.until(lambda s: s['stance'] == '2')
    for k, want in (('c', '1'), ('c', '2'), ('ctrl', '1'), ('space', '2'), ('z', '0'), ('z', '2')):
        g.tap(k)
        s = g.until(lambda s: s['stance'] == want)
        g.check('%s: stance %s' % (k, want), s['stance'] == want)
    s = g.until(lambda s: 0, 1)
    ground, out = s['pos'][2], []
    t = threading.Thread(target=lambda: out.append(g.do(';'.join(['player;frames 1'] * 40))))  # a jump is over in 0.7 s
    t.start()
    time.sleep(0.3)
    g.tap('space')
    t.join()
    top = max(float(z) for z in re.findall(r'pos=\([^,]*,[^,]*,([^)]*)\)', out[0])) - ground
    g.check('space: jump', top > 0.2, '%.2f high' % top)
    one, two = s['slots'].split(',')
    for name, f, want in (('2', lambda: g.tap('2'), two), ('wheel', lambda: g.wheel(1), one), ('q', lambda: g.tap('q'), two),
                          ('1', lambda: g.tap('1'), one)):
        f()
        s = g.until(lambda s: s['weapon'] == want and not s['flags'] & BUSY)
        g.check(name + ': weapon change', s['weapon'] == want)
    g.tap('1')
    s = g.state('frames 12')
    g.check('1 again: no change', s['weapon'] == one and WEAPON not in s['given'])

    seen(g, 'left button: fire', lambda: g.button('l', 1), [FIRE], lambda: g.button('l', 0))
    s = g.state('frames 4;player;frames 4')
    g.check('left button up: fire ends', FIRE not in s['given'], s['given'])
    seen(g, 'r: reload only', lambda: g.tap('r'), [RELOAD])
    g.check('r does not use', USE not in g.last['given'])
    g.until(lambda s: 0, 5)
    seen(g, 'e: use only', lambda: g.tap('e'), [USE])
    g.check('e does not reload', RELOAD not in g.last['given'])
    for k in 'fv':
        seen(g, k + ': melee', lambda: g.tap(k), [MELEE])
        g.until(lambda s: 0, 4)

    g.button('r', 1)
    s = g.until(lambda s: s['flags'] & AIMING)
    g.check('right button: aim', s['flags'] & AIMING)
    a = g.until(lambda s: s['fov'] < 34, 10)
    g.dn('d')
    b = g.state('frames 12')
    g.up('d')
    g.check('walking while aiming', dist(a, b) > 0.05, '%.2f' % dist(a, b))
    g.button('r', 0)
    s = g.until(lambda s: not s['flags'] & AIMING)
    g.check('right button up: aim ends', not s['flags'] & AIMING)

    for k, back in (('w', 's'), ('s', 'w'), ('a', 'd'), ('d', 'a')):
        a = g.until(lambda s: 0, 2)
        g.dn(k)
        b = g.state('frames 10')
        g.up(k)
        g.state('frames 6')
        # direction of the step in the view frame: yaw 0 looks along +x or +y, so compare with w later
        MOVES[k] = (b['pos'][0] - a['pos'][0], b['pos'][1] - a['pos'][1])
        g.check(k + ': moves', dist(a, b) > 0.1, '%.2f' % dist(a, b))
    dot = lambda p, q: (p[0] * q[0] + p[1] * q[1]) / ((p[0] ** 2 + p[1] ** 2) * (q[0] ** 2 + q[1] ** 2) + 1e-9) ** 0.5
    cross = MOVES['w'][0] * MOVES['d'][1] - MOVES['w'][1] * MOVES['d'][0]
    g.check('s is opposite to w, a to d, d right of w', dot(MOVES['w'], MOVES['s']) < -0.7 and dot(MOVES['a'], MOVES['d']) < -0.7 and cross < 0,
            '%.2f %.2f' % (dot(MOVES['w'], MOVES['s']), dot(MOVES['a'], MOVES['d'])))
    g.dn('w')
    g.dn('shift')
    s = g.until(lambda s: s['flags'] & SPRINTING, 10)
    g.check('shift + w: sprint', s['flags'] & SPRINTING)
    g.up('shift')
    s = g.until(lambda s: not s['flags'] & SPRINTING, 10)
    g.check('shift up: sprint ends', not s['flags'] & SPRINTING)
    g.up('w')

    s = g.until(lambda s: 0, 2)
    gun = s['weapon']
    g.do('motion 0 -250')
    g.dn('g')
    s = g.until(lambda s: s['flags'] & 0x04000000)
    g.check('g down: grenade in hand, pin pulled', s['flags'] & 0x04000000 and s['weapon'] != gun)
    g.up('g')
    s = g.until(lambda s: s['weapon'] == gun and not s['flags'] & 0x24000000)
    g.check('g up: thrown, gun back', s['weapon'] == gun and not s['flags'] & 0x24000000)
    g.do('motion 0 250')
    still(g)


MOVES = {}


def still(g):
    for _ in range(3):
        g.until(lambda s: 0, 3)
        a = g.state('player')
        b = g.state('frames 15')
        if a['play'] == b['play'] == '1' and '3' not in (a['stance'], b['stance']):
            break
        print('    (player was shot, waiting for the restart)')
        g.ready()
    g.check('nothing stuck: player stands still, no action given', dist(a, b) < 0.005 and a['yaw'] == b['yaw'] and b['given'] == [''], (b['given'], a['pos'], b['pos'], a['yaw'], b['yaw']))


def turn(g, cmds, counts):
    a = g.state('frames 3')
    b = g.state(cmds + ';frames 3')
    return (a['yaw'] - b['yaw']) / counts, b['dt']


def look(g):
    per = []
    for vb in (1, 6):  # VBLANKs per game frame
        g.do('poke 4EDB34 %x;frames 6' % vb)
        for name, cmds, n in (('1', 'motion 1 0', 1), ('10', 'motion 10 0', 10), ('100', 'motion 100 0', 100), ('-400', 'motion -400 0', -400),
                              ('60 x 5', ';'.join(['motion 5 0;wait 8'] * 60), 300)):
            r, dt = turn(g, cmds, n)
            per.append(r)
            print('    %s counts: %.6f rad/count at %.1f ms per frame' % (name, r, dt * 1000), flush=True)
        a = g.state()
        b = g.state('motion 0 100;frames 3')
        g.state('motion 0 -100;frames 3')
        per.append(abs(a['pitch'] - b['pitch']) / 100)
        print('    pitch: %.6f rad/count (100 down: %+.4f)' % (per[-1], b['pitch'] - a['pitch']), flush=True)
    g.check('mouse back looks down, forward looks up', b['pitch'] < a['pitch'])
    g.do('poke 4EDB34 2')
    g.check('one count turns the same angle: any speed, both axes, both frame rates', min(per) > 0.98 * max(per), '%.6f .. %.6f' % (min(per), max(per)))
    a = g.state('frames 3')
    b = g.state('frames 15')
    g.check('no drift, no smoothing tail', a['yaw'] == b['yaw'] and a['pitch'] == b['pitch'])
    g.button('r', 1)
    g.until(lambda s: s['flags'] & AIMING and s['fov'] < 34)
    s = g.until(lambda s: 0, 2)
    r, _ = turn(g, 'motion 100 0', 100)
    g.check('aimed: scaled by the zoom', abs(r / (max(per) * s['fov'] / 35.0) - 1) < 0.03, '%.6f rad/count, field of view %.1f of 35' % (r, s['fov']))
    g.button('r', 0)
    g.until(lambda s: not s['flags'] & AIMING)


    # The game's own option "Invert Y Axis": byte 8 of the options record.
    word = lambda a: int(re.findall(r'PEEK\] %08X = (\w+)' % a, g.do('peek %08X' % a))[0], 16)
    opt = word(0x5B4290) + 0x30
    old = word(opt)
    g.do('poke %X %X' % (opt, old & ~0xFF | 1))
    a = g.state('frames 2')
    b = g.state('motion 0 100;frames 3')
    g.state('motion 0 -100;frames 3')
    g.do('poke %X %X' % (opt, old))
    g.check('the option Invert Y Axis applies to the mouse', b['pitch'] - a['pitch'] > 0.1, '%+.4f' % (b['pitch'] - a['pitch']))


class RawMouse(threading.Thread):
    """Sums the relative counts of all WM_INPUT mouse messages, independent of the game."""
    def __init__(self):
        super().__init__(daemon=True)
        self.x = self.y = self.n = 0
        self.last = time.time()
        self.up = threading.Event()
        self.start()
        self.up.wait(5)

    def run(self):
        class Dev(ctypes.Structure):
            _fields_ = [('page', W.USHORT), ('usage', W.USHORT), ('flags', W.DWORD), ('hwnd', W.HWND)]
        u.CreateWindowExW.restype = W.HWND
        u.CreateWindowExW.argtypes = (W.DWORD, W.LPCWSTR, W.LPCWSTR, W.DWORD) + (ctypes.c_int,) * 4 + (W.HWND, W.HMENU, W.HINSTANCE, W.LPVOID)
        u.GetRawInputData.argtypes = (W.HANDLE, W.UINT, W.LPVOID, ctypes.POINTER(W.UINT), W.UINT)
        h = u.CreateWindowExW(0, 'STATIC', 'raw', 0, 0, 0, 0, 0, W.HWND(-3), None, None, None)
        dev = Dev(1, 2, 0x100, h)  # RIDEV_INPUTSINK
        assert u.RegisterRawInputDevices(ctypes.byref(dev), 1, ctypes.sizeof(dev)), ctypes.GetLastError()
        self.up.set()
        msg, buf = W.MSG(), ctypes.create_string_buffer(256)
        while u.GetMessageW(ctypes.byref(msg), None, 0, 0) > 0:
            if msg.message == 0xFF:
                size = W.UINT(256)
                u.GetRawInputData(msg.lParam, 0x10000003, buf, ctypes.byref(size), 24)
                flags, dx, dy = (int.from_bytes(buf.raw[a:b], 'little', signed=s) for a, b, s in ((24, 26, False), (36, 40, True), (40, 44, True)))
                if not flags & 1 and (dx or dy):
                    self.x, self.y, self.n, self.last = self.x + dx, self.y + dy, self.n + 1, time.time()
            u.DefWindowProcW(msg.hWnd, msg.message, ctypes.c_size_t(msg.wParam), ctypes.c_ssize_t(msg.lParam))


def raw(g):
    a = g.state('frames 3')
    b = g.state('motion 100 0;frames 3')
    per = (a['yaw'] - b['yaw']) / 100
    m = RawMouse()

    def quiet():
        while True:
            while time.time() - m.last < 0.4:
                time.sleep(0.05)
            n, s = m.n, g.state('frames 3')
            if m.n == n:
                return s, m.x, m.n
    good, t, (a, x, n) = 0, time.time(), quiet()
    print('    move the mouse now', flush=True)
    while good < 5 and time.time() - t < 120:
        time.sleep(0.2)
        if m.n == n:
            continue
        b, x2, n2 = quiet()
        turned, want = a['yaw'] - b['yaw'], (x2 - x) * per
        turned = (turned - want + 3.14159265) % 6.2831853 - 3.14159265 + want
        ok = abs(turned - want) < 0.002 + abs(want) * 0.002
        g.check('real WM_INPUT counts = turned angle', ok, '%d messages, %+d counts: %.4f rad, expected %.4f' % (n2 - n, x2 - x, turned, want))
        good += 1
        a, x, n = b, x2, n2
    g.check('the mouse was moved during the test', good > 0)


def focus(g):
    g.dn('w')
    g.button('r', 1)
    g.until(lambda s: s['flags'] & AIMING)
    u.PostMessageW(g.hw, 0x86, 1, 0)  # WM_NCACTIVATE, WM_SETFOCUS, WM_KILLFOCUS
    u.PostMessageW(g.hw, 7, 0, 0)
    time.sleep(0.3)
    u.PostMessageW(g.hw, 8, 0, 0)
    u.PostMessageW(g.hw, 0x86, 0, 0)
    menu(g, 'focus lost: the game pauses')
    g.up('w')
    g.button('r', 0)
    g.tap('esc')
    t = time.time()
    while time.time() - t < 15 and g.mode() != 'gameplay':
        time.sleep(0.2)
    g.check('Escape goes back to the game', g.mode() == 'gameplay')
    s = g.until(lambda s: not s['flags'] & AIMING)
    g.check('focus lost: aim ends', not s['flags'] & AIMING)
    still(g)
    g.tap('c')
    s = g.until(lambda s: s['stance'] == '1')
    g.tap('c')
    s2 = g.until(lambda s: s['stance'] == '2')
    g.check('keys work again afterwards', s['stance'] == '1' and s2['stance'] == '2')


def menu(g, name):
    t = time.time()
    while time.time() - t < 25 and g.mode() != 'menu':
        time.sleep(0.2)
    g.check(name, g.mode() == 'menu')
    g.do('frames 12')


def resumed(g, name):
    t = time.time()
    while time.time() - t < 25 and g.mode() != 'gameplay':
        time.sleep(0.2)
    g.check(name, g.mode() == 'gameplay')
    if g.mode() != 'gameplay':
        raise SystemExit('stuck in a menu')


def pause(g):
    shot = os.path.join('build', 'run', 'input_%s.ppm').replace('\\', '/')
    g.dn('w')
    g.state('frames 4')
    g.tap('esc')
    menu(g, 'escape: pause')
    g.up('w')
    g.do('player')
    g.do('dump ' + shot % 'pause')
    g.tap('esc')
    resumed(g, 'escape: game goes on')
    s = g.state('frames 30')
    g.check('escape did not pause again', g.mode() == 'gameplay' and s['given'] == [''], s['given'])
    g.tap('esc')
    menu(g, 'escape: pause again')
    # The row is Resume, Options, Restart, Quit; compare the pictures.
    for i, k in enumerate(('right', 'd', 'a', 'enter', 'down', 'w', 'esc', 'd', 'enter', 'esc', 'd', 'enter', 'esc')):
        g.tap(k)
        g.do('frames 25;dump ' + shot % ('menu%02d_%s' % (i, k)))
    g.check('escape in Options and in the Restart and Quit questions goes back one page', g.mode() == 'menu')
    g.tap('esc')
    resumed(g, 'escape: game goes on')
    g.tap('esc')
    menu(g, 'escape: pause')
    g.do('player')
    g.tap('enter')
    resumed(g, 'enter on Resume: game goes on')
    s = g.state('frames 6')
    g.check('enter did nothing in the game', s['given'] == [''], s['given'])
    still(g)
    g.tap('tab')
    menu(g, 'tab: objectives')
    g.do('player;dump ' + shot % 'objectives')
    r = W.RECT()
    u.GetClientRect(g.hw, ctypes.byref(r))
    for x in (0.25, 0.236):  # Resume
        u.PostMessageW(g.hw, 0x200, 0, int(0.78 * r.bottom) << 16 | int(x * r.right))
        time.sleep(0.2)
    g.button('l', 1)
    time.sleep(0.05)
    resumed(g, 'click on Resume: game goes on')
    s = g.state('frames 10')
    g.check('the held click does not fire', FIRE not in s['given'], s['given'])
    g.button('l', 0)
    seen(g, 'next click fires', lambda: g.button('l', 1), [FIRE], lambda: g.button('l', 0))
    still(g)


def window(g):
    r = W.RECT()

    def size():
        u.GetClientRect(g.hw, ctypes.byref(r))
        return r.right, r.bottom
    a = size()
    g.tap('f11')
    time.sleep(3)
    b = size()
    g.dn('alt', 1)
    g.dn('enter', 1)
    time.sleep(0.05)
    g.up('enter', 1)
    g.up('alt', 1)
    time.sleep(3)
    c = size()
    g.check('F11: full screen, Alt+Enter: back', a != b and a == c, (a, b, c))
    g.tap('f1')
    time.sleep(2)
    g.check('F1: pointer given back', g.mode() == 'pointer free')
    g.state()
    g.button('l', 1)
    g.button('l', 0)
    s = g.until(lambda s: g.mode() == 'gameplay', 10)
    g.check('click: pointer taken again, no shot', g.mode() == 'gameplay' and FIRE not in s['given'], s['given'])
    g.check('never took the focus', u.GetForegroundWindow() != g.hw)


def toggles(g):
    """aim_toggle=1 crouch_toggle=0 sprint_toggle=1 invert_y=1 sensitivity=2 aim_sensitivity=0.5 grenade_quick=0"""
    g.button('r', 1)
    g.button('r', 0)
    g.until(lambda s: s['flags'] & AIMING)
    s = g.state('frames 12')
    g.check('aim_toggle: one click aims', s['flags'] & AIMING)
    r, _ = turn(g, 'motion 100 0', 100)
    g.check('aim_sensitivity', abs(r / (0.0024 * 0.5 * s['fov'] / 35) - 1) < 0.05, '%.6f rad/count, field of view %.1f' % (r, s['fov']))
    g.button('r', 1)
    g.button('r', 0)
    s = g.until(lambda s: not s['flags'] & AIMING)
    g.check('aim_toggle: second click ends it', not s['flags'] & AIMING)
    g.until(lambda s: 0, 2)
    r, _ = turn(g, 'motion 100 0', 100)
    g.check('sensitivity = 2 doubles the turn', abs(r / 0.0024 - 1) < 0.02, '%.6f rad/count' % r)
    a = g.state()
    b = g.state('motion 0 100;frames 3')
    g.state('motion 0 -100;frames 3')
    print('    invert_y: 100 counts down: pitch %+.4f' % (b['pitch'] - a['pitch']))
    g.check('invert_y', b['pitch'] - a['pitch'] > 0.1)
    g.dn('c')
    s = g.until(lambda s: s['stance'] == '1')
    s2 = g.state('frames 10')
    g.up('c')
    s3 = g.until(lambda s: s['stance'] == '2')
    g.check('crouch_toggle = 0: crouched while held', (s['stance'], s2['stance'], s3['stance']) == ('1', '1', '2'))
    g.dn('w')
    g.tap('shift')
    g.until(lambda s: s['flags'] & SPRINTING, 10)
    s = g.state('frames 4')
    g.check('sprint_toggle: goes on after the key', s['flags'] & SPRINTING)
    g.up('w')
    g.until(lambda s: not s['flags'] & SPRINTING)
    g.dn('w')
    s = g.state('frames 8')
    g.check('sprint_toggle: ends with the movement', not s['flags'] & SPRINTING)
    g.up('w')
    still(g)


def rebind(g):
    """moh.ini: bind_forward=up bind_crouch=k bind_reload=none bind_melee=j, x bind_fire=space"""
    a = g.state()
    g.dn('up')
    b = g.state('frames 10')
    g.up('up')
    g.check('bind_forward = up', dist(a, b) > 0.1, '%.2f' % dist(a, b))
    a = g.until(lambda s: 0, 2)
    g.dn('w')
    b = g.state('frames 10')
    g.up('w')
    g.check('w is free now', dist(a, b) < 0.01, '%.2f' % dist(a, b))
    g.tap('k')
    s = g.until(lambda s: s['stance'] == '1')
    g.tap('k')
    s2 = g.until(lambda s: s['stance'] == '2')
    g.check('bind_crouch = k', s['stance'] == '1' and s2['stance'] == '2')
    g.state()
    g.tap('r')
    g.check('bind_reload = none', RELOAD not in g.state('frames 8')['given'])
    for k in 'jx':
        seen(g, 'bind_melee = j, x: ' + k, lambda: g.tap(k), [MELEE])
        g.until(lambda s: 0, 4)
    seen(g, 'bind_fire = space', lambda: g.tap('space'), [FIRE])
    g.check('space does not jump', JUMP not in g.last['given'])


def gamepad(g):
    """Uses build/fake_xinput.dll (tools/test/fake_xinput.c), built on the first run."""
    def pad(buttons=0, lt=0, rt=0, lx=0, ly=0, rx=0, ry=0):
        with open(FAKE_PAD, 'w') as f:
            f.write('%x %d %d %d %d %d %d' % (buttons, lt, rt, lx, ly, rx, ry))

    def press(b):
        pad(b)
        g.do('frames 4')
        pad()
    s = g.state('frames 4')
    press(0x4000)
    s = g.until(lambda s: s['stance'] == '1')
    g.check('X: crouch', s['stance'] == '1')
    press(0x8000)
    s = g.until(lambda s: s['stance'] == '2')
    g.check('Y: stand up', s['stance'] == '2')
    a = g.state('frames 4')
    pad(ly=32767)
    b = g.state('frames 12')
    pad()
    g.check('left stick: move', dist(a, b) > 0.1, '%.2f' % dist(a, b))
    a = g.until(lambda s: 0, 2)
    pad(rx=32767)
    b = g.state('frames 12')
    pad()
    g.check('right stick: turn right', b['yaw'] < a['yaw'] - 0.05, '%.2f' % (b['yaw'] - a['yaw']))
    pad(0x0100)
    s = g.until(lambda s: s['flags'] & AIMING)
    g.check('LB: aim', s['flags'] & AIMING)
    pad()
    s = g.until(lambda s: not s['flags'] & AIMING)
    g.check('LB up: aim ends', not s['flags'] & AIMING)
    pad(0x0040, ly=32767)
    s = g.until(lambda s: s['flags'] & SPRINTING, 10)
    g.check('left stick click: sprint', s['flags'] & SPRINTING)
    pad()
    gun = g.until(lambda s: 0, 2)['weapon']
    press(0x2000)
    s = g.until(lambda s: s['weapon'] != gun and not s['flags'] & BUSY)
    g.check('B: weapon change', s['weapon'] != gun)
    press(0x0010)
    menu(g, 'Start: pause')
    press(0x1000)
    resumed(g, 'A: resume')
    g.tap('c')
    s = g.until(lambda s: s['stance'] == '1')
    g.tap('c')
    g.check('keyboard works beside it', s['stance'] == '1')
    g.until(lambda s: s['stance'] == '2')
    still(g)


FAKE_DLL = os.path.join(ROOT, 'build', 'fake_xinput.dll')


def build_fake_pad():
    if not os.path.exists(FAKE_DLL):
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import build
        subprocess.check_call([build.find_clang(), '-shared', '-O2', '-o', FAKE_DLL, os.path.join(ROOT, 'tools', 'test', 'fake_xinput.c')])


FAKE_PAD = os.path.join(ROOT, 'build', 'run', 'fake_pad.txt')
SETTINGS = {
    'raw': dict(MOH_RAW_BACKGROUND='1'),
    'gamepad': dict(MOH_XINPUT_DLL=FAKE_DLL, MOH_FAKE_PAD=FAKE_PAD),
    'toggles': dict(MOH_AIM_TOGGLE='1', MOH_CROUCH_TOGGLE='0', MOH_SPRINT_TOGGLE='1', MOH_INVERT_Y='1', MOH_SENSITIVITY='2', MOH_AIM_SENSITIVITY='0.5'),
}
SEPARATE = ('raw', 'toggles', 'rebind', 'gamepad')
REBIND_INI = 'bind_forward = up   # moved\nbind_look_up = none\nbind_crouch = k\nbind_reload = none\nbind_melee = j, x\nbind_lean = none\nbind_fire = space\nbind_jump = none\n'


def main():
    iso, level, log, env, parts, args = None, '1_2', os.path.join(ROOT, 'build', 'input_test.log'), {}, [], sys.argv[1:]
    while args:
        a = args.pop(0)
        if a == '--level':
            level = args.pop(0)
        elif a == '--log':
            log = args.pop(0)
        elif a.lower().endswith('.iso'):
            iso = a
        elif '=' in a:
            env.update([a.split('=', 1)])
        else:
            parts.append(a)
    if not iso:
        raise SystemExit(__doc__)
    bad = 0
    same = [p for p in parts or ['look', 'actions', 'focus', 'pause', 'window'] if p not in SEPARATE]
    for group in ([same] if same else []) + [[p] for p in parts if p in SEPARATE]:
        ini, old = os.path.join(ROOT, 'build', 'moh.ini'), None
        if group == ['rebind']:
            old = open(ini).read() if os.path.exists(ini) else ''
            open(ini, 'w').write(REBIND_INI)
        g = None
        if group == ['gamepad']:
            os.makedirs(os.path.dirname(FAKE_PAD), exist_ok=True)
            open(FAKE_PAD, 'w').write('0 0 0 0 0 0 0')
            build_fake_pad()
        try:
            g = Game(iso, level, log, dict(env, **SETTINGS.get(group[0], {})))
            g.wait_play()
            for p in group:
                print(p, flush=True)
                g.ready()
                globals()[p](g)
        finally:
            if g:
                g.close()
                bad += g.bad
            if old is not None:
                open(ini, 'w').write(old) if old else os.remove(ini)
    sys.exit(bad != 0)


if __name__ == '__main__':
    main()
