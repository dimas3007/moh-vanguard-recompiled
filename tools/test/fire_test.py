"""Weapons at 30 fps, as on the PS2, against higher frame rates, in virtual time (no window, about four minutes):
    python tools/test/fire_test.py "<iso>" [fps ...]      default 30 against 60 180 241
Player: rounds and their times, no round above the aim, spread while standing and turning. Soldiers: rounds a second."""
import os
import re
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
RUN = os.path.join(ROOT, 'build', 'run')
START = 'raster 0\ngameplay\nvb 700\n'
BAR = START + 'hold l1\nvb 80\n' + 'hold r1\nvb 6\nrelease r1\nvb 140\n' * 2 + 'hold r1\nvb 90\nrelease r1\nvb 20\nexit\n'
TURN = START + 'hold r1\nvb 60\nrelease r1\nvb 120\nstick 0 0 0.6 0\nvb 30\nhold r1\nvb 60\nrelease r1\nvb 20\nexit\n'
JOBS = {'bar': ('1_8', BAR), 'turn': ('1_5', TURN), 'soldiers': ('1_2', START + 'vb 1700\nexit\n')}
bad = 0


def check(name, ok, info=''):
    global bad
    bad += not ok
    print('  %s %s %s' % ('PASS' if ok else 'FAIL', name, info), flush=True)


def start(iso, job, fps):
    level, script = JOBS[job]
    base = os.path.join(RUN, 'fire_%s_%d' % (job, fps))
    with open(base + '.txt', 'w', newline='\n') as f:
        f.write(script)
    env = dict(os.environ, MOH_SHOT_LOG='1', MOH_VIRTUAL_TIME='1', MOH_FPS=str(fps), MOH_START_LEVEL=level, MOH_FMV='0',
               MOH_AUDIO_DEVICE='0', MOH_MEMCARD_DIR=base + '_card')
    return subprocess.Popen([os.path.join(ROOT, 'build', 'moh_vanguard.exe'), '--script', base + '.txt', iso], cwd=ROOT, env=env,
                            stdin=subprocess.DEVNULL, stdout=open(base + '.log', 'w'), stderr=subprocess.STDOUT, creationflags=0x4000)


def read(job, fps):
    """The player's rounds (time, elevation, spread) and those of the others per weapon."""
    mine, rounds, spread = [], {}, 0.0
    for l in open(os.path.join(RUN, 'fire_%s_%d.log' % (job, fps)), errors='ignore'):
        b = re.match(r'\[BULLET\] vb=([\d.]+) w=(\w+) int=(-?\d+)', l)
        s = re.match(r'\[SPREAD\] vb=[\d.]+ now=([\d.]+)', l)
        r = re.match(r'\[RAY\] vb=([\d.]+) from=\(([-\d.]+),([-\d.]+),[-\d.]+\) player=\(([-\d.]+),([-\d.]+),[-\d.]+\) up=([-\d.]+)', l)
        if b:
            rounds.setdefault((b[2], int(b[3])), []).append(float(b[1]))
        elif s:
            spread = float(s[1])
        elif r and abs(float(r[2]) - float(r[4])) < 0.5 and abs(float(r[3]) - float(r[5])) < 0.5:
            mine.append((float(r[1]), float(r[6]), spread))
    return mine, rounds


def main():
    iso = sys.argv[1]
    rates = [int(x) for x in sys.argv[2:]] or [60, 180, 241]
    os.makedirs(RUN, exist_ok=True)
    todo = [(j, f) for j in JOBS for f in [30] + rates]
    while todo:
        for p in [start(iso, *todo.pop(0)) for _ in range(min(3, len(todo)))]:
            p.wait(110)
    for f in rates:
        print('%d fps' % f)
        a, b = read('bar', 30)[0], read('bar', f)[0]
        ta, tb = ([x[0] - s[0][0] for x in s] for s in (a, b))
        check('aimed BAR: one round per pull, same rate', abs(len(a) - len(b)) <= 1 and len(b) > 8 and all(abs(x - y) < 5 for x, y in zip(ta, tb)),
              '%d and %d rounds' % (len(a), len(b)))
        check('no round with the view kicked up', max(x[1] for x in b[:3]) < 0.03, ['%.3f' % x[1] for x in b[:3]])
        a, b = read('turn', 30)[0], read('turn', f)[0]
        for name, part in (('standing', lambda s: [x[2] for x in s if x[0] - s[0][0] < 100]), ('turning', lambda s: [x[2] for x in s if x[0] - s[0][0] >= 100])):
            x, y = part(a), part(b)
            check('spread while ' + name, all(abs(p / q - 1) < 0.06 for p, q in ((x[0], y[0]), (x[-1], y[-1]))), '%.3f %.3f, %.3f %.3f' % (x[0], x[-1], y[0], y[-1]))
        mean = []
        for fps in (30, f):
            gaps = [y - x for (_, i), t in read('soldiers', fps)[1].items() if i == 3 for x, y in zip(t, t[1:]) if y - x < 20]
            mean.append(60 / statistics.mean(gaps))
        check('submachine guns of soldiers', abs(mean[1] / mean[0] - 1) < 0.12, '%.1f and %.1f rounds a second' % tuple(mean))
    sys.exit(bad != 0)


if __name__ == '__main__':
    main()
