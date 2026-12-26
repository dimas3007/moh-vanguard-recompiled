"""menu_test.py <iso>: mouse and typed text in the menus, driven by window messages. About five minutes.

Starts with an empty memory card (build/run/menu_card), types a profile name, saves it, visits the menus with
the mouse, then starts the game again and loads the
profile, looks at the medals, sets up a multiplayer game against a synthetic second gamepad, and at last
deletes the profile. See input_test.py for the window harness."""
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

    def click_frozen(self, x, y, wait=1.2):
        """Click while the game hangs for 0.6 s."""
        self.move(x, y)
        h, nt = it.ctypes.c_void_p(int(self.p._handle)), it.ctypes.windll.ntdll
        nt.NtSuspendProcess(h)
        try:
            time.sleep(0.6)
            u.PostMessageW(self.hw, 0x201, 1, self.at)
            u.PostMessageW(self.hw, 0x202, 0, self.at)
        finally:
            nt.NtResumeProcess(h)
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
    os.makedirs(os.path.dirname(it.FAKE_PAD), exist_ok=True)
    pad2(0)
    it.build_fake_pad()
    env = dict(MOH_MEMCARD_DIR=CARD, MOH_XINPUT_DLL=it.FAKE_DLL, MOH_FAKE_PAD=it.FAKE_PAD, MOH_PAD_PLAYER='2')
    for n, part in enumerate(((new_profile, menus), (load, medals, multiplayer), (delete,))):
        g = Menus(iso, '', os.path.join(ROOT, 'build', 'menu_test_%d.log' % n), env)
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


def medals(g):
    """Service Record: the medals under the pointer, in the order of the menu's controls."""
    time.sleep(2)
    g.click(0.806, 0.789)  # Multiplayer turns to the middle and opens
    time.sleep(5)
    g.click(0.35, 0.51)  # Back
    g.shown('mainmenu', 'Back leaves the player setup')
    g.tap('right')  # each visit starts at Single Player; Service Record is two further
    time.sleep(1.5)
    g.click(0.8, 0.789)
    g.shown('medalMenu', 'click on Service Record')
    time.sleep(2)
    got = []
    for x, y in ((0.705, 0.31), (0.51, 0.31), (0.284, 0.31), (0.289, 0.49), (0.519, 0.51), (0.723, 0.49), (0.292, 0.66), (0.709, 0.66)):
        g.move(x, y)
        got.append(g.focus_of('medalMenu'))
    g.check('the pointer chooses each medal', got == list('21034567'), got)
    g.do('shot build/run/menu_medals.ppm 960 540')
    g.click(0.5, 0.9)
    g.shown('mainmenu', 'Back leaves the medals')


def pad2(buttons):
    with open(it.FAKE_PAD, 'w') as f:
        f.write('%x 0 0 0 0 0 0' % buttons)


def press2(buttons, wait=2.5):
    pad2(buttons)
    time.sleep(0.15)
    pad2(0)
    time.sleep(wait)


def value(g, clip, fn='getValue'):
    return g.ask(fn, '_level0.mcFG.' + clip)


def clicks(g, name, clip, steps, fn='getValue'):
    """steps: (x, y, change), change = +1, -1 or 0 values, or the text of the value expected."""
    for x, y, want in steps:
        a = value(g, clip, fn)
        g.click(x, y, 1.5)
        b = value(g, clip, fn)
        g.check('%s at %.2f' % (name, x), b == want if isinstance(want, str) else a != '' and b == str(int(a) + want), (a, b))


def multiplayer(g):
    A = 0x1000
    time.sleep(2)
    g.click(0.806, 0.789, 6)
    g.click(0.34, 0.75, 2)
    g.check('a click on the place of another player does nothing', g.focus_of('ui_0.mcMenuProfiles') == '')
    joined = lambda: g.focus_of('ui_0.mcMenuProfiles') != ''
    g.click_frozen(0.34, 0.75)
    g.check('nor does one while the game hangs', not joined())
    lost = 0
    for _ in range(8):  # clicks were lost at a high frame rate, about one in ten
        g.click(0.34, 0.394, 0.8)
        lost += not joined()
        if joined():
            g.tap('esc')
            time.sleep(1.2)
    g.check('eight clicks on "to join", none lost', lost == 0, lost)
    g.click(0.34, 0.394)
    g.shown('ui_0.mcMenuProfiles', 'click on "to join"')
    g.do('shot build/run/menu_join.ppm 960 540')
    press2(A)
    got = []
    for x, y in ((0.26, 0.38), (0.42, 0.32), (0.26, 0.435), (0.58, 0.38), (0.42, 0.26)):
        g.move(x, y)
        got.append(g.focus_of('ui_0.mcMenuProfiles'))
    g.check('the pointer chooses a player profile, only in the first place', got == list('25334'), got)
    g.click(0.42, 0.32, 5)
    g.click(0.27, 0.515, 5)  # Options
    g.click(0.34, 0.435)  # Next, past the name
    g.shown('ui_0.mcMenuCtrlOptions', 'Options')
    clicks(g, 'invert y', 'ui_0.spnInvertY', ((0.446, 0.287, '1'), (0.228, 0.287, '2')))
    clicks(g, 'vibration', 'ui_0.spnVibration', ((0.446, 0.373, '2'), (0.228, 0.373, '1')))
    clicks(g, 'sensitivity', 'ui_0.sliderXYSensitivity', ((0.375, 0.453, '70'), (0.237, 0.453, '0')), 'get_selection')
    g.click(0.387, 0.515, 5)  # Next
    g.click(0.34, 0.435, 3)  # Play
    press2(A)
    press2(A)
    g.wait('changed options: the game asks to save', lambda: alert(g))
    saved = lambda: max(os.path.getmtime(os.path.join(d, f)) for d, _, fs in os.walk(CARD) for f in fs)
    old = saved()
    g.do('shot build/run/menu_save1.ppm 960 540')
    g.click(0.45, 0.617, 6)  # Yes
    g.do('shot build/run/menu_save2.ppm 960 540')
    for _ in range(3):  # overwrite: Yes, on the right here; then Continue
        if not alert(g):
            break
        g.click(0.55, 0.617, 6)
    g.check('the profile was saved', saved() > old)
    g.shown('avOptionMenu', 'choice of the game')
    g.move(0.32, 0.433)
    g.check('the pointer chooses the game', g.focus_of('avOptionMenu') == '2')
    g.click(0.32, 0.249, 5)
    clicks(g, 'map', 'spnMap', ((0.787, 0.327, 1), (0.212, 0.327, -1)))
    clicks(g, 'score', 'spnScore', ((0.584, 0.442, -1), (0.811, 0.442, 1)))
    clicks(g, 'time', 'spnMaxTime', ((0.811, 0.618, 1), (0.584, 0.618, -1)))
    clicks(g, 'locked friendly fire', 'spnFriendlyFire', ((0.811, 0.707, 0),))
    clicks(g, 'team', 'spnTeamPlay', ((0.811, 0.531, '1'),))
    clicks(g, 'friendly fire', 'spnFriendlyFire', ((0.811, 0.707, 1), (0.584, 0.707, -1)))
    g.click(0.437, 0.9)  # Select
    g.shown('menuInput0', 'lobby')
    clicks(g, 'team of player 1', 'spnTeamP0', ((0.486, 0.267, '2'), (0.4725, 0.267, '1')))
    clicks(g, 'skin of player 1', 'spnSkinP0', ((0.486, 0.333, '2'), (0.4725, 0.333, '1')))
    clicks(g, 'team of player 2', 'spnTeamP1', ((0.804, 0.267, 0),))
    g.click(0.55, 0.515, 1)  # Confirm of player 2
    clicks(g, 'not confirmed by the click on player 2', 'spnTeamP0', ((0.486, 0.267, '2'), (0.4725, 0.267, '1')))
    g.click(0.231, 0.515, 1.5)  # Confirm
    clicks(g, 'confirmed: locked', 'spnTeamP0', ((0.486, 0.267, 0),))
    g.do('shot build/run/menu_lobby.ppm 960 540')
    g.click(0.381, 0.515, 1.5)  # Change
    clicks(g, 'after Change', 'spnTeamP0', ((0.486, 0.267, '2'), (0.4725, 0.267, '1')))
    g.click(0.231, 0.515, 1.5)
    press2(A)
    g.wait('both confirmed: the game starts', lambda: g.focus_of('menuInput0') == '' and 'play=1' in g.do('player'), 60)
    g.do('shot build/run/menu_match.ppm 960 540')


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
