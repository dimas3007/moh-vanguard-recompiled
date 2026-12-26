"""menu_test.py <iso>: mouse and typed text in the menus, driven by window messages. About three minutes.

Starts with an empty memory card (build/run/menu_card), types a profile name, saves it, visits the menus with
the mouse, then starts the game again and loads the
profile, and at last deletes it. See input_test.py for the window harness."""
import os
import re
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import input_test as it
from input_test import ROOT, u

it.KEYS.update({c: (ord(c.upper()), s) for c, s in dict(i=0x17, m=0x32, n=0x31, t=0x14).items()})
it.KEYS['back'] = (8, 0x0E)
CARD = os.path.join(ROOT, 'build', 'run', 'menu_card')


class Menus(it.Game):
    files = 'menu'

    def move(self, x, y):
        r = it.W.RECT()
        u.GetClientRect(self.hw, it.ctypes.byref(r))
        self.at = int(y * r.bottom) << 16 | int(x * r.right)
        u.PostMessageW(self.hw, 0x200, 0, self.at + 8)  # the first position in a menu only counts as the start
        time.sleep(0.1)
        u.PostMessageW(self.hw, 0x200, 0, self.at)
        time.sleep(0.4)

    def click(self, x, y, wait=0.0):
        self.move(x, y)
        u.PostMessageW(self.hw, 0x201, 1, self.at)
        time.sleep(0.08)
        u.PostMessageW(self.hw, 0x202, 0, self.at)
        time.sleep(wait)

    def ask(self, fn, clip, *args):
        m = re.findall(r'\[APT\] .* = "(.*)"', self.do(' '.join(('apt', fn, clip) + args)))
        return m[-1] if m else ''

    def focus_of(self, name):
        return self.ask('get_focusIndex', '_level0.mcFG.' + name)

    def wait(self, name, f, seconds=25):
        t = time.time()
        while time.time() - t < seconds:
            if f():
                break
            time.sleep(0.3)
        self.check(name, f())
        time.sleep(1.2)

    def shown(self, menu, name):
        self.wait(name, lambda: self.focus_of(menu) != '')

    def title(self, ready, name):
        """Past the logos and the title: Enter until the wanted screen is there."""
        t = time.time()
        while not ready() and time.time() - t < 90:
            self.tap('enter')
            time.sleep(2.5)
        self.check(name, ready())
        time.sleep(1.5)


def typed(g):
    return g.ask('getStr', '_level0.mcFG.vDisplay')


def new_profile(g):
    g.title(lambda: typed(g) != '', 'typewriter')
    for k in 'dimaa':
        g.tap(k)
        time.sleep(0.1)
    g.tap('back')
    g.tap('s')
    g.wait('typed name', lambda: typed(g).startswith('dimas'), 5)
    print('    name:', typed(g))
    g.tap('enter')
    time.sleep(4)
    g.click(0.445, 0.617)  # Yes
    g.shown('mainmenu', 'click on Yes saves the profile and opens the main menu')


def alert(g):
    return 'true' in g.ask('getAlertStatus', '_global.gStateHandler')


def menus(g):
    time.sleep(3)
    g.click(0.5, 0.79)
    g.wait('click on Single Player', lambda: alert(g))
    time.sleep(1)
    g.click(0.5, 0.617)  # Continue, below the text about autosave
    time.sleep(4)
    g.do('shot build/run/menu_a.ppm 960 540')
    for name, x, y in (('campMenu', 0.5, 0.335), ('MissSelect_Husky', 0.5, 0.45)):
        if g.focus_of(name) != '':
            g.click(x, y, 4)
    g.shown('sp_diff_menu', 'choice of the difficulty')
    g.move(0.5, 0.45)
    a = g.focus_of('sp_diff_menu')
    g.do('shot build/run/menu_b.ppm 960 540')
    g.move(0.5, 0.35)
    b = g.focus_of('sp_diff_menu')
    g.check('the pointer moves the choice', a != b, (a, b))
    g.do('shot build/run/menu_c.ppm 960 540')


def main():
    iso = sys.argv[1]
    shutil.rmtree(CARD, ignore_errors=True)
    os.makedirs(CARD)
    bad = 0
    for part in ((new_profile, menus), (load,), (delete,)):
        g = Menus(iso, '', os.path.join(ROOT, 'build', 'menu_test.log'), dict(MOH_MEMCARD_DIR=CARD))
        try:
            for f in part:
                print(f.__name__, flush=True)
                f(g)
        finally:
            g.close()
            bad += g.bad
    sys.exit(bad != 0)


def load(g):
    g.title(lambda: g.focus_of('profileMenu') != '', 'profile list')
    g.do('shot build/run/menu_load.ppm 960 540')
    g.move(0.39, 0.44)
    time.sleep(1.5)
    g.click(0.55, 0.9)  # Delete
    g.wait('click on Delete asks', lambda: alert(g))
    g.do('shot build/run/menu_d.ppm 960 540')
    g.click(0.455, 0.617, 4)  # No, on the left here
    g.check('No: the profile is still there', any('dimas' in f for f in os.listdir(os.path.join(CARD, 'slot0'))))
    g.wait('the list is back', lambda: not alert(g) and g.focus_of('profileMenu') != '')
    g.click(0.39, 0.44)
    g.shown('mainmenu', 'click on the saved profile loads it')


def delete(g):
    g.title(lambda: g.focus_of('profileMenu') != '', 'profile list')
    g.move(0.39, 0.44)
    time.sleep(1.5)
    g.click(0.55, 0.9)
    g.wait('click on Delete asks', lambda: alert(g))
    g.click(0.55, 0.617)  # Yes
    g.wait('Yes: the profile is gone', lambda: not any('dimas' in f for f in os.listdir(os.path.join(CARD, 'slot0'))))


if __name__ == '__main__':
    main()
