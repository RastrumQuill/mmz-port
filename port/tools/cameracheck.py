#!/usr/bin/env python3
"""Checks the wide view's camera, frame by frame, from the emulator's VIEWDEBUG log.

  cameracheck.py [--bin MMZ] [--rom ROM] [--view x3] [--frames N] NAME=ROUTE ...
  cameracheck.py --log FILE

ROUTE is a route file (docs: port/main.c, route_step) or a bookmark in quotes,
walked right and left with jumps. For every frame drawn wide it checks:
  zoom    the view's size changes only while the room changes
  camera  no jump, no turning back and forth in consecutive frames
  flash   no wide picture cut to the GBA's and back outside scenes
  against a backdrop moves with the view: by the view's movement times the
          layer's speed (to 1 px), never the other way, still when it is still
          (layers the game waves line by line are left out)
and lists each reframing (frames, size, distance)."""
import argparse, collections, os, re, subprocess, sys, tempfile

CAM = re.compile(r'cam: F(\d+) area (\d+) event (\d) view (\d+)x(\d+) at (-?\d+),(-?\d+) gba (-?\d+),(-?\d+) asked (\d+) room (\S+) x (\S+) leaving (\d) zero (-?\d+),(-?\d+)')
BG = re.compile(r'bg: F(\d+) look (\w+) bg(\d) speed (-?\d+),(-?\d+) at (-?\d+),(-?\d+) wave (\d)')

def walk(bookmark, frames):
    r = ['10 cheat invincible 1', '10 cheat noenemies 1', '0 warp ' + bookmark]
    t, half = 60, frames // 2
    for k, d in enumerate(('RIGHT', 'LEFT')):
        end = 60 + half * (k + 1)
        while t < end:
            r += ['%d %s' % (t, d), '%d %s,A' % (t + 40, d), '%d %s' % (t + 60, d), '%d %s,A' % (t + 68, d), '%d %s' % (t + 82, d)]
            t += 90
    r.append('%d end' % t)
    return '\n'.join(sorted(r, key=lambda l: int(l.split()[0]))) + '\n'

def run(a, route):
    text = open(route).read() if os.path.exists(route) else walk(route, a.frames)
    with tempfile.TemporaryDirectory() as d:
        open(d + '/r.txt', 'w').write(text)
        env = dict(os.environ, VIEWDEBUG='1', MMZ_ROM=a.rom)
        with open(d + '/log', 'w') as f:
            subprocess.run([a.bin, '--headless', '--route', 'r.txt', '--view', a.view, '--rom', a.rom], cwd=d, env=env, stdout=f, stderr=f, timeout=600)
        return open(d + '/log', errors='replace').read()

def check(name, log, verbose):
    cams, bgs = [], collections.defaultdict(dict)
    at = log.find('warp: at ')
    for l in log[max(at, 0):].splitlines():
        m = CAM.match(l)
        if m: cams.append([int(x) if re.fullmatch(r'-?\d+', x) else x for x in m.groups()]); continue
        m = BG.match(l)
        if m: bgs[int(m[1])][m[2], int(m[3])] = tuple(int(x) for x in m.groups()[3:])
    bad, frames_ = collections.defaultdict(list), []
    ease, prev, prevd = None, None, (0, 0)
    start = None   # (a run that begins in a one-screen room: its first wide frames are a zoom out)
    for c in cams:
        F, area, ev, w, h, x, y, gx, gy, ask, rx, ry, leav, zx, zy = c
        if prev and prev[0] == F - 1 and prev[1] == area:
            p = prev
            cut = abs(gx - p[7]) > 24 or abs(gy - p[8]) > 24
            if (rx, ry) != (p[10], p[11]) or ask != p[9]:
                frames_.append([F, '%s x %s' % (p[10], p[11]), '%s x %s' % (rx, ry), '%dx%d' % (p[3], p[4]), F if cut else F + 24, x, y, cut])
            easing = frames_ and F <= frames_[-1][4] + 2 or F <= start + 26
            if (w, h) != (p[3], p[4]) and not easing and not cut: bad['zoom'].append((F, p[3:5], c[3:5]))
            dx, dy = (x + w / 2) - (p[5] + p[3] / 2), (y + h / 2) - (p[6] + p[4] / 2)
            if not cut and not easing:
                for i, (d, g) in enumerate(((dx, gx - p[7]), (dy, gy - p[8]))):
                    if abs(d) > abs(g) or d * g < 0: bad['camera'].append((F, 'xy'[i], d, g))
            if not cut and not ev and not p[2] and (w, h) == (p[3], p[4]):   # (scenes scroll them on their own)
                for k, b in bgs[F].items():
                    q = bgs[F - 1].get(k)
                    if not q or q[:2] != b[:2] or b[4]: continue
                    for i, v in enumerate((x - p[5], y - p[6])):
                        d, want = b[2 + i] - q[2 + i], v * b[i] / 256
                        if abs(d - want) > (0 if not v else 1): bad['against'].append((F, k, 'xy'[i], 'view %+d backdrop %+d want %+.1f' % (v, d, want)))
        elif prev and prev[0] != F - 1 and prev[1] == area:   # frames shown as the GBA picture between: only right when both sides are zoomed to it
            big = [q[4] for q in (prev, c) if q[4] > 176]
            if (rx, ry) != (prev[10], prev[11]): frames_.append([F, '%s x %s' % (prev[10], prev[11]), '%s x %s' % (rx, ry), '%dx%d' % (prev[3], prev[4]), F + 24, x, y, bool(big)])
            bad['flash' if big and not ev and not prev[2] else 'gap'].append((prev[0], F, prev[4], h))
        if start is None: start = F if h <= 176 else F - 99
        prev = c
    sizes = collections.Counter((c[1], '%dx%d' % (c[3], c[4])) for c in cams)
    print('%s: %d wide frames, camera %d..%d x %d..%d, sizes %s' % (name, len(cams), min(c[5] for c in cams), max(c[5] for c in cams), min(c[6] for c in cams), max(c[6] for c in cams),
          ', '.join('area %d %s' % k for k, n in sizes.items() if n > 5)) if cams else name + ': no wide frames')
    for f in frames_: print('  reframe F%d room %s -> %s from %s%s' % (f[0], f[1], f[2], f[3], ' (cut)' if f[7] else ''))
    for a, b in zip(frames_, frames_[1:]):
        if b[0] - a[0] < 60: bad['again'].append((a[0], b[0], b[2]))
    for k, v in bad.items(): print('  BAD %s: %d, e.g. %s' % (k, len(v), '; '.join(map(str, v[:verbose]))))
    return bool(set(bad) - {'gap'})

if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--bin', default='build_port/mmz'); ap.add_argument('--rom', default=os.environ.get('MMZ_ROM', 'baserom.gba'))
    ap.add_argument('--view', default='x3'); ap.add_argument('--frames', type=int, default=1200)
    ap.add_argument('--log', action='append', default=[]); ap.add_argument('--keep', help='folder for the logs')
    ap.add_argument('-v', type=int, default=4, metavar='N', help='examples of each'); ap.add_argument('routes', nargs='*')
    a = ap.parse_args()
    a.bin, a.rom = os.path.abspath(a.bin), os.path.abspath(a.rom)
    r = 0
    for f in a.log: r |= check(f, open(f, errors='replace').read(), a.v)
    for t in a.routes:
        n, _, route = t.partition('=')
        log = run(a, route)
        if a.keep: open(os.path.join(a.keep, n + '.log'), 'w').write(log)
        r |= check(n, log, a.v)
    sys.exit(r)
