"""Weapons at 30 fps, as on the PS2, against higher frame rates, in virtual time (no window, about eight minutes for one rate):
    python tools/test/fire_test.py "<iso>" [fps ...]      default 30 against 180
Every gun of the player: rounds and their times, direction and spread, aimed and from the hip, standing and turning.
Soldiers: rounds a second. Reload with the aim key held: the player walks."""
import os
import re
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
RUN = os.path.join(ROOT, 'build', 'run')
START = 'raster 0\ngameplay\nvb 700\n'
GUN = (START + 'hold l1\nvb 90\n' + 'hold r1\nvb 6\nrelease r1\nvb 200\n' * 3 + 'hold r1\nvb 60\nrelease r1\nvb 260\nrelease l1\nvb 60\n'
       'hold r1\nvb 60\nrelease r1\nvb 200\nstick 0 0 0.6 0\nvb 30\nhold r1\nvb 40\nrelease r1\nvb 20\nexit\n')
RELOAD = (START + 'key mouse2 down\nvb 60\nkey mouse1 down\nvb 40\nkey mouse1 up\nvb 60\nkey d down\nvb 40\nkey r down\nvb 4\nkey r up\nvb 30\n'
          'player\nvb 60\nplayer\nexit\n')
GUNS = {'Kar98': ('1_2', 'FF16FBCE'), 'M1 Garand': ('1_2', 'PlayerM1'), 'Thompson': ('1_2', 'PlayerThompson'), 'MP40': ('1_2', 'PlayerMP40'),
        'StG44': ('1_8', 'PlayerStg'), 'BAR': ('1_8', 'PlayerBar'), 'MG42': ('1_2', 'PlayerMG42'), 'Bazooka': ('1_8', '03157301')}
bad = 0


def check(name, ok, info=''):
    global bad
    bad += not ok
    print('  %s %s %s' % ('PASS' if ok else 'FAIL', name, info), flush=True)


def base(job, fps):
    return os.path.join(RUN, 'fire_%s_%d' % (job.replace(' ', '_'), fps))


def start(iso, job, fps):
    level, script, weapon = '1_2', START + 'vb 1700\nexit\n', ''
    if job in GUNS:
        (level, weapon), script = GUNS[job], GUN
    elif job == 'reload':
        script, weapon = RELOAD, 'PlayerThompson'
    with open(base(job, fps) + '.txt', 'w', newline='\n') as f:
        f.write(script)
    env = dict(os.environ, MOH_SHOT_LOG='1', MOH_VIRTUAL_TIME='1', MOH_FPS=str(fps), MOH_START_LEVEL=level, MOH_FMV='0',
               MOH_NPC_FIRE_RATE='1', MOH_AUDIO_DEVICE='0', MOH_MEMCARD_DIR=base(job, fps) + '_card')
    if weapon:
        env['MOH_GIVE_WEAPON'] = weapon
    return subprocess.Popen([os.path.join(ROOT, 'build', 'moh_vanguard.exe'), '--script', base(job, fps) + '.txt', iso], cwd=ROOT, env=env,
                            stdin=subprocess.DEVNULL, stdout=open(base(job, fps) + '.log', 'w'), stderr=subprocess.STDOUT, creationflags=0x4000)


def read(job, fps):
    """The player's rounds (time, elevation above the view on the screen, spread) and those of the others per weapon."""
    mine, rounds, spread, view, kicks = [], {}, 0.0, 0.0, 0
    for l in open(base(job, fps) + '.log', errors='ignore'):
        k = re.match(r'\[KICK\].* pitch=([-\d.]+)', l)
        b = re.match(r'\[BULLET\] vb=([\d.]+) w=(\w+) int=(-?\d+)', l)
        s = re.match(r'\[SPREAD\] vb=[\d.]+ now=([\d.]+)', l)
        r = re.match(r'\[RAY\] vb=([\d.]+) from=\(([-\d.]+),([-\d.]+),[-\d.]+\) player=\(([-\d.]+),([-\d.]+),[-\d.]+\) up=([-\d.]+)', l)
        if k:
            view = float(k[1])
        elif b:
            rounds.setdefault((b[2], int(b[3])), []).append(float(b[1]))
        elif s:
            spread = float(s[1])
        elif r and abs(float(r[2]) - float(r[4])) < 0.6 and abs(float(r[3]) - float(r[5])) < 0.6:
            mine.append((float(r[1]), float(r[6]) - view, spread))
    return mine, rounds


def main():
    iso = os.path.abspath(sys.argv[1])
    rates = [int(x) for x in sys.argv[2:]] or [180]
    os.makedirs(RUN, exist_ok=True)
    todo = [(j, f) for j in list(GUNS) + ['soldiers'] for f in [30] + rates] + [('reload', f) for f in rates]
    while todo:
        for p in [start(iso, *todo.pop(0)) for _ in range(min(3, len(todo)))]:
            p.wait(110)
    for f in rates:
        print('%d fps' % f)
        for gun in GUNS:
            a, b = read(gun, 30)[0], read(gun, f)[0]
            if not a or not b:
                check(gun, False, 'no rounds: %d and %d' % (len(a), len(b)))
                continue
            # With the bazooka the player stands among tanks and is sometimes shot.
            late = max(abs((y[0] - b[0][0]) - (x[0] - a[0][0])) for x, y in zip(a, b))
            check('%s: rounds and times' % gun, (gun == 'Bazooka' or abs(len(a) - len(b)) <= 1) and late < 5, '%d and %d, at most %.1f/60 s apart' % (len(a), len(b), late))
            wide = max(abs(x[2] - y[2]) for x, y in zip(a, b))
            check('%s: spread' % gun, wide < 0.04, 'aimed %.3f, widest %.3f, difference at most %.3f' % (b[0][2], max(x[2] for x in b), wide))
            first = [x[1] for x in b if x[0] - b[0][0] < 600 and x[2] < b[0][2] + 0.01]
            check('%s: along the view' % gun, max(first) < 0.03, 'highest aimed round %.3f above' % max(first))
        mean = []
        for fps in (30, f):
            gaps = [y - x for (_, i), t in read('soldiers', fps)[1].items() if i == 3 for x, y in zip(t, t[1:]) if y - x < 20]
            mean.append(60 / statistics.mean(gaps))
        check('submachine guns of soldiers', abs(mean[1] / mean[0] - 1) < 0.12, '%.1f and %.1f rounds a second' % tuple(mean))
        pos = [eval(m) for m in re.findall(r'\[PLAYER\].*? pos=(\([^)]*\))', open(base('reload', f) + '.log', errors='ignore').read())]
        way = ((pos[-1][0] - pos[-2][0]) ** 2 + (pos[-1][1] - pos[-2][1]) ** 2) ** 0.5 if len(pos) > 1 else 0.0
        check('walking during a reload with the aim key held', way > 1.0, '%.1f m in a second' % way)
    sys.exit(bad != 0)


if __name__ == '__main__':
    main()
