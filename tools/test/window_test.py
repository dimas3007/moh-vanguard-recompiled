"""window_test.py <iso>: the real window with the real focus and pointer, about a minute. It takes the focus and
moves the mouse pointer: do not use the computer meanwhile. Checks the start in full screen, F11, that the pointer
can leave a window in the menus and drag it by the title bar, and that it is held during play."""
import ctypes
import os
import subprocess
import sys
import time
from ctypes import wintypes as W

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
u = ctypes.windll.user32
ctypes.windll.shcore.SetProcessDpiAwareness(2)
u.GetForegroundWindow.restype = u.WindowFromPoint.restype = W.HWND
bad = 0


class Info(ctypes.Structure):
    _fields_ = [('size', W.DWORD), ('flags', W.DWORD), ('cursor', W.HANDLE), ('at', W.POINT)]


def check(name, ok, info=''):
    global bad
    bad += not ok
    print('  PASS' if ok else '  FAIL', name, info, flush=True)


def pid(h):
    d = W.DWORD()
    u.GetWindowThreadProcessId(h, ctypes.byref(d))
    return d.value


def rect(h):
    r = W.RECT()
    u.GetWindowRect(h, ctypes.byref(r))
    return r.left, r.top, r.right, r.bottom


def visible():
    c = Info(size=ctypes.sizeof(Info))
    u.GetCursorInfo(ctypes.byref(c))
    return bool(c.flags & 1 and c.cursor)


def clip():
    r = W.RECT()
    u.GetClipCursor(ctypes.byref(r))
    return r.left, r.top, r.right, r.bottom


def go(x, y):
    """Move like a mouse, so that the window gets its messages."""
    u.SetCursorPos(x, y)
    for d in (1, 1, -1, -1):
        u.mouse_event(1, d, 0, 0, 0)
        time.sleep(0.05)
    time.sleep(0.3)
    p = W.POINT()
    u.GetCursorPos(ctypes.byref(p))
    return p.x, p.y


def tap(vk, scan):
    u.keybd_event(vk, scan, 0, 0)
    time.sleep(0.08)
    u.keybd_event(vk, scan, 2, 0)
    time.sleep(1.5)


def away(h):
    for _ in range(5):
        if u.GetForegroundWindow() == h:
            break
        u.keybd_event(0x12, 0, 0, 0)
        u.keybd_event(0x12, 0, 2, 0)
        u.SetForegroundWindow(h)
        time.sleep(1)


def main():
    screen = 0, 0, u.GetSystemMetrics(0), u.GetSystemMetrics(1)
    desktop = clip()
    before, start = u.GetForegroundWindow(), W.POINT()
    u.GetCursorPos(ctypes.byref(start))
    env = dict(os.environ, MOH_AUDIO_DEVICE='0', MOH_FMV='0', MOH_START_LEVEL='1_2', MOH_MEMCARD_DIR=os.path.join(ROOT, 'build', 'run', 'test_card'))
    env.pop('MOH_WINDOW_BACKGROUND', None)
    os.makedirs(env['MOH_MEMCARD_DIR'], exist_ok=True)
    live = os.path.join(ROOT, 'build', 'run', 'window_live.txt')
    open(live, 'w').close()
    open(os.path.join(ROOT, 'build', 'run', 'window_start.txt'), 'w').write('live build/run/window_live.txt\n')
    log = os.path.join(ROOT, 'build', 'window_test.log')
    p = subprocess.Popen([os.path.join(ROOT, 'build', 'moh_vanguard.exe'), '--script', 'build/run/window_start.txt', '--window', sys.argv[1]],
                         cwd=ROOT, env=env, stdin=subprocess.DEVNULL, stdout=open(log, 'w'), stderr=subprocess.STDOUT)

    def state():
        with open(live, 'a') as f:
            f.write('player\n')
        time.sleep(1.5)
        return open(log, errors='ignore').read()[-20000:].split('[PLAYER]')[-1][:300]

    try:
        t = time.time()
        while time.time() - t < 30 and pid(u.GetForegroundWindow()) != p.pid:
            time.sleep(0.1)
        h = u.GetForegroundWindow()
        check('the game has the focus', pid(h) == p.pid)
        if pid(h) != p.pid:
            return
        time.sleep(2)
        check('starts in full screen', rect(h) == screen, rect(h))
        go(screen[2] // 2, screen[3] // 2)
        check('full screen: pointer hidden', not visible())
        tap(0x7A, 0x57)  # F11, while the level loads: the state of the menus
        r = rect(h)
        check('F11: a window, all of it on the screen', r != screen and r[1] >= 0 and r[3] <= screen[3], r)
        middle = (r[0] + r[2]) // 2, (r[1] + r[3]) // 2
        check('window: pointer free', clip() == desktop, clip())
        go(*middle)
        check('window: hidden over the picture', not visible())
        title = middle[0], r[1] + 15
        at = go(*title)
        check('window: visible over the title bar', at[1] == title[1] and visible(), at)
        u.mouse_event(2, 0, 0, 0, 0)
        for _ in range(12):
            u.mouse_event(1, -5, 5, 0, 0)
            time.sleep(0.03)
        time.sleep(0.5)
        r2 = rect(h)
        check('the title bar drags the window', r2[0] < r[0] and r2[1] > r[1], (r, r2))
        r = r2  # keep the button down until play has begun
        limits = set()
        for i in range(50):
            limits.add(clip())
            u.mouse_event(1, 1 if i % 2 else -1, 0, 0, 0)
            time.sleep(0.5)
        r2 = rect(h)
        check('play begins during a drag: the window does not jump', abs(r2[0] - r[0]) < 5 and abs(r2[1] - r[1]) < 5 and all(c[1] <= r[1] for c in limits) and 'play=1' in state(), (r, r2, limits))  # Windows sets limits of its own
        u.mouse_event(4, 0, 0, 0, 0)
        time.sleep(0.2)
        t = time.time()
        while time.time() - t < 60 and clip() == desktop:
            time.sleep(0.5)
        c = clip()
        r2 = rect(h)
        print('    held %.1f s after the button' % (time.time() - t))
        check('play: held in the picture', c != desktop and c[0] >= r2[0] and c[1] > r2[1] and c[3] <= r2[3], c)
        check('play: hidden', not visible())
        time.sleep(6)
        tap(0x1B, 1)
        time.sleep(1)
        check('pause: free again', clip() == desktop, clip())
        at = go((r2[0] + r2[2]) // 2, r2[1] + 15)
        check('pause: title bar reachable', visible() and at[1] == r2[1] + 15)
        go((r2[0] + r2[2]) // 2, (r2[1] + r2[3]) // 2)
        tap(0x1B, 1)
        check('play again: held', clip() != desktop)
        tap(0x7A, 0x57)
        check('F11 during play: full screen, held', rect(h) == screen and not visible(), rect(h))
        check('the pointer reaches the whole screen', clip() == screen, clip())
        tap(0x7A, 0x57)
        c, r2 = clip(), rect(h)
        check('F11 during play: window, held', c[0] >= r2[0] and c[1] > r2[1] and c[3] <= r2[3] and not visible(), c)
        for i in range(2):  # another window and back; the game pauses
            away(before)
            check('other window: pointer visible and free', visible() and clip() == desktop)
            away(h)
            go((r2[0] + r2[2]) // 2, (r2[1] + r2[3]) // 2)
            check('back in the window: hidden, free', u.GetForegroundWindow() == h and not visible() and clip() == desktop)
        tap(0x1B, 1)
        check('play after that: held, hidden', clip() != desktop and not visible())
        tap(0x70, 0x3B)
        check('F1: pointer visible and free', visible() and clip() == desktop, clip())
    finally:
        p.kill()
        p.wait()
        time.sleep(0.5)
        u.SetForegroundWindow(before)
        u.SetCursorPos(start.x, start.y)
        check('pointer given back', clip() == desktop)
        print('failed', bad)
    sys.exit(bad != 0)


if __name__ == '__main__':
    main()
