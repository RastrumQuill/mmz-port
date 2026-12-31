#!/usr/bin/env python3
"""Simulation of the wide view's placement and zoom rule on the level's chunk maps (results: placement.md).
  place_sim.py map   [W H]        which chunks hold a W x H view that lies wholly on the map
  place_sim.py rules [W H]        the placement rules compared: off-map pixels, largest step, over every camera move
  place_sim.py path  [W H] [-v]   zoom changes along each mission's main path (walked there and back)
  place_sim.py trace [W H]        the chosen rule on camera tracks logged from the game (ps/traces.pkl)
All geometry on an 8 px lattice; camera = the centre of the GBA screen, as in the game."""
import sys, os, heapq, pickle, numpy as np
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
_a = sys.argv; sys.argv = _a[:1]
from rooms import load, pieces, u8, u32, s32
sys.argv = _a
G = 8; CW, CH = 240 // G, 160 // G; INF = 10 ** 6
# ---- tunables of the rule
SLOPE = 2         # the view moves at most this many px per px of GBA camera travel
LOOK = 96         # zoom in when the camera is going to a narrow part this near (24 frames at the game's 4 px/frame)
OUT = 240         # zoom out again only this far (camera travel) from any narrow part
ISLAND = 720      # a wide part must reach this far from the narrow parts, else it stays zoomed in (420..720: the same result)
EASE = 24; HOLD = 120
BOSSROOM = 12     # a room this small (chunks) with a boss's camera box in it is a boss room as a whole
AREAS = [(0,1),(0,2),(1,1),(1,2),(2,1),(2,2),(3,1),(3,2),(4,1),(4,2),(5,1),(5,2),(6,1),(7,1),(8,1),(9,0),(9,1)]
# the boxes the stage scripts lock the camera to (cutscene op 5 / camera templates): l, t, r, b px
ARENA = {(0,1):[(11280,4480,11520,4800)], (0,2):[(6928,3840,7408,4000)], (2,1):[(19776,1280,20016,1600)], (2,2):[(21600,1280,22080,1600)],
         (3,2):[(18000,320,18240,640)], (4,1):[(960,320,1376,640)], (4,2):[(896,320,1376,640)], (5,2):[(3600,1920,4080,2400)],
         (6,1):[(1920,7248,2400,7536),(1920,6768,2400,7024)], (9,1):[(9152,1920,9536,2080)]}
class Area:
    def __init__(s, a, v):
        d, s.lev, _ = load(a, v); s.key = (a, v); s.name = f'{a}:{v}'; _, s.rm = pieces(s.lev)
        xs = [k[0] for k in s.rm]; ys = [k[1] for k in s.rm]
        s.X0, s.Y0 = min(xs) - 4, min(ys) - 4; s.NX, s.NY = max(xs) - s.X0 + 5, max(ys) - s.Y0 + 5
        room = np.zeros((s.NY, s.NX), int); level = np.full((s.NY, s.NX), 15); wall = np.zeros((s.NY, s.NX), bool)
        L = u32(d + 0xC); g = u32(d + 0x74)
        for (x, y), l in s.lev.items():
            i, j = y - s.Y0, x - s.X0
            if not (0 <= i < s.NY and 0 <= j < s.NX): continue
            level[i, j] = l; room[i, j] = s.rm.get((x, y), 0)
            # level-15 chunk of the area with a layout chunk of its own (not the fill chunk): real art, the camera never centres there
            if l == 15: wall[i, j] = u8(L + 4 + (y - s32(d + 0x70)) * u8(L) + x - s32(d + 0x6c)) != u8(L + 1)
        # skirt: next to the area, not in its grid, but its layout has a chunk of its own there (the desert's sand under the ruins):
        # what the GBA screen itself shows when the camera dips into a pit from the chunk above or below it
        skirt = np.zeros((s.NY, s.NX), bool)
        for i in range(s.NY):
            for j in range(s.NX):
                c, q = j + s.X0 - s32(d + 0x6c), i + s.Y0 - s32(d + 0x70)
                if (j + s.X0, i + s.Y0) not in s.lev and 0 <= c < u8(g + 2) and 0 <= q < u8(g + 3): skirt[i, j] = u8(L + 4 + q * u8(L) + c) != u8(L + 1)
        up = lambda q: np.repeat(np.repeat(q, CH, 0), CW, 1)
        s.room, s.R, s.wall, s.skirt, Lv = room, up(room), up(wall), up(skirt), up(level); s.H, s.W = s.R.shape
        s.size = {r: int((room == r).sum()) for r in set(s.rm.values())}
        def far(dy, dx): return Lv[np.ix_(np.clip(np.arange(s.H) + dy, 0, s.H - 1), np.clip(np.arange(s.W) + dx, 0, s.W - 1))]
        near = lambda q: (q != 15) & (abs(q - Lv) <= 1)
        # where the camera rests: no level step > 1 half a screen away (sub_080066F8)
        s.valid = (s.R > 0) & near(far(0, -CW // 2)) & near(far(0, CW // 2 - 1)) & near(far(-CH // 2, 0)) & near(far(CH // 2 - 1, 0))
        s.arena = np.zeros(s.R.shape, bool)
        for l, t, r, b in ARENA.get(s.key, []):
            y0, y1, x0, x1 = (t + 80) // G - s.Y0 * CH, (b - 80) // G - s.Y0 * CH, (l + 120) // G - s.X0 * CW, (r - 120) // G - s.X0 * CW
            m = np.zeros(s.R.shape, bool); m[y0:max(y1, y0) + 1, x0:max(x1, x0) + 1] = 1; s.arena |= m
            for r in set(s.R[m & s.valid]): 
                if r and s.size[r] <= BOSSROOM: s.arena |= s.R == r
        # the hall's chunk at the end of a shaft (one chunk wide, two or more high): zoomed before the drop, not in it
        s.mouths = []
        for y, x in zip(*np.nonzero(room)):
            one = lambda yy: 0 < yy < s.NY - 1 and room[yy, x] == room[y, x] and room[yy, x - 1] != room[y, x] and room[yy, x + 1] != room[y, x]
            if not one(y) and (one(y + 1) and one(y + 2) or one(y - 1) and one(y - 2)):
                s.mouths.append((x + s.X0, y + s.Y0)); s.arena[y * CH:y * CH + CH, x * CW:x * CW + CW] = 1
    def cum(s, o): return np.pad(o.astype(np.int32).cumsum(0).cumsum(1), ((1, 0), (1, 0)))
    def box(s, C, y, x, h, w):
        y0, y1, x0, x1 = np.clip(y, 0, s.H), np.clip(y + h, 0, s.H), np.clip(x, 0, s.W), np.clip(x + w, 0, s.W)
        return C[y1, x1] - C[y0, x1] - C[y1, x0] + C[y0, x0] + (h * w - (y1 - y0) * (x1 - x0))
    def clear(s, L, T, W, H, r, gl, gt):
        for y in range(T // 160, (T + H - 1) // 160 + 1):
            for x in range(L // 240, (L + W - 1) // 240 + 1):
                if s.room[y, x] == r or s.wall[y * CH, x * CW] or s.skirt[y * CH, x * CW]: continue
                x0, x1, y0, y1 = max(L, x * 240), min(L + W, x * 240 + 240), max(T, y * 160), min(T + H, y * 160 + 160)
                if not (gl <= x0 and x1 <= gl + 240 and gt <= y0 and y1 <= gt + 160): return False
        return True
    def feas(s, r, W, H):
        """nodes (ys, xs) of room r and F[j][i][node]: the view at gba - (i, j) has no off-map cell outside the GBA screen"""
        w, h = W // G, H // G; ys, xs = np.nonzero(s.valid & (s.R == r)); l, t = xs - CW // 2, ys - CH // 2; F = None
        for walls in (0, 1, 2):     # the room; with its level-15 chunks where that finds no place; with the skirt in a dip
            C = s.cum((s.R != r) & ~(s.wall & (walls > 0)) & ~(s.skirt & (walls == 2))); g = s.box(C, t, l, CH, CW)
            m = np.ones(len(ys), bool) if F is None else ~F.any((0, 1))
            C1 = s.cum((s.R != r) & ~s.wall)
            if walls == 2:          # a dip: beside the GBA screen's rows only; the camera still in a chunk that is wide otherwise
                c = (ys // CH) * s.NX + xs // CW; n = np.bincount(c, minlength=s.NX * s.NY); m &= np.bincount(c, ~m, minlength=n.size)[c] >= .45 * n[c]
            if F is None: F = np.zeros((h - CH + 1, w - CW + 1, len(ys)), bool)
            if m.any():
                for j in range(h - CH + 1):
                    for i in range(w - CW + 1): 
                        f = s.box(C, t[m] - j, l[m] - i, h, w) == g[m]
                        if walls == 2: f &= s.box(C1, t[m] - j, l[m] - i, h, w) == s.box(C1, t[m], l[m] - i, CH, w)
                        F[j, i, m] = f
        return ys, xs, F
def run_of(F1, c):
    """per node: is anything feasible; the feasible index nearest the centred one c; the run of indices around it"""
    n, N = F1.shape; idx = np.arange(n)[:, None]; P = np.arange(N)
    b = np.where(F1, abs(idx - c) * 2 + (idx > c), INF).argmin(0); lo, hi = b.copy(), b.copy()
    for _ in range(n):
        q = np.maximum(lo - 1, 0); lo = np.where(F1[q, P] & (lo > 0), q, lo)
        q = np.minimum(hi + 1, n - 1); hi = np.where(F1[q, P] & (hi < n - 1), q, hi)
    return b, lo, hi
def spread(s, ys, xs, val, k):
    """max over the wide nodes q of val(q) - k * (camera travel from q)"""
    A = np.full((s.H + 2, s.W + 2), -np.inf); A[ys + 1, xs + 1] = val; M = np.zeros(A.shape, bool); M[ys + 1, xs + 1] = 1
    while 1:
        B = np.where(M[1:-1, 1:-1], np.maximum(A[1:-1, 1:-1], np.maximum.reduce([A[:-2, 1:-1], A[2:, 1:-1], A[1:-1, :-2], A[1:-1, 2:]]) - k), -np.inf)
        if (B == A[1:-1, 1:-1]).all(): return A[ys + 1, xs + 1]
        A[1:-1, 1:-1] = B
def axis_field(s, ys, xs, pos, F1, k):
    """one axis of the view's place: centred, inside the limits; the limits are softened so that they change by at most k per step"""
    c = (F1.shape[0] - 1) / 2; b, lo, hi = run_of(F1, c)
    if k is None: return np.clip(c, lo, hi), 0
    L, U = spread(s, ys, xs, pos - hi, k), -spread(s, ys, xs, -(pos - lo).astype(float), k)
    bad = L > U + 1e-9; v = np.where(bad, (L + U) / 2, np.clip(pos - c, np.minimum(L, U), np.maximum(L, U)))
    return pos - np.clip(v, pos - hi, pos - lo), int(bad.sum())
def place(s, ys, xs, F, k, order):
    """view offsets (i, j) from the GBA screen's corner (lattice cells, float), and the number of nodes with contradicting limits"""
    N = len(ys); P = np.arange(N); nj, ni = F.shape[:2]
    if order == 'near':       # A: the feasible placement nearest to centred
        c = (abs(np.arange(ni) - (ni - 1) / 2)[None, :] ** 2 + abs(np.arange(nj) - (nj - 1) / 2)[:, None] ** 2).ravel()
        o = np.argsort(c, kind='stable'); f = F.reshape(-1, N)[o].argmax(0); q = o[f]; return q % ni, q // ni, 0
    def snap(Fa, i):          # to the lattice, on the feasible side
        a = np.clip(np.floor(i), 0, len(Fa) - 1).astype(int); b = np.clip(np.ceil(i), 0, len(Fa) - 1).astype(int)
        return np.where(Fa[a, P], a, b)
    if order == 'xy':
        Fa = F.any(0); i, c1 = axis_field(s, ys, xs, xs - CW // 2, Fa, k); i = snap(Fa, i)
        j, c2 = axis_field(s, ys, xs, ys - CH // 2, F[:, i, P], k); return i, snap(F[:, i, P], j), c1 + c2
    Fa = F.any(1); j, c1 = axis_field(s, ys, xs, ys - CH // 2, Fa, k); j = snap(Fa, j)
    Fb = F[j, :, P].T; i, c2 = axis_field(s, ys, xs, xs - CW // 2, Fb, k); return snap(Fb, i), j, c1 + c2
def report_map(W, H):
    for a, v in AREAS:
        s = Area(a, v); m = np.full((s.NY, s.NX), ' ', object)
        for r in s.size:
            ys, xs, F = s.feas(r, W, H); ok = F.any((0, 1))
            for cy, cx in {(y // CH, x // CW) for y, x in zip(ys, xs)}:
                f = ok[(ys // CH == cy) & (xs // CW == cx)].mean(); m[cy, cx] = '#' if f == 1 else '.' if f == 0 else 'o'
        print(f'== area {s.name} x{s.X0}  # wide  o partly  . narrow')
        for y in range(s.NY):
            if ''.join(m[y]).strip(): print('%3d %s' % (y + s.Y0, ''.join(m[y])))
def report_rules(W, H):
    tot = {}
    print(f'view {W}x{H}: per 8 px camera move: largest view move, moves over 24 px, contradictions, off-map cells')
    for a, v in AREAS:
        s = Area(a, v)
        for r, n in sorted(s.size.items(), key=lambda q: -q[1]):
            if n < 3: continue
            ys, xs, F = s.feas(r, W, H); ok = F.any((0, 1)); ys, xs, F = ys[ok], xs[ok], F[:, :, ok]
            if len(ys) < 60: continue
            C = s.cum((s.R != r) & ~s.wall & ~s.skirt); g = s.box(C, ys - CH // 2, xs - CW // 2, CH, CW); out = []
            for name, k, o in (('A nearest', None, 'near'), ('B limits x,y', None, 'xy'), ('B limits y,x', None, 'yx'), ('C soft x,y', SLOPE, 'xy'), ('C soft y,x', SLOPE, 'yx')):
                i, j, bad = place(s, ys, xs, F, k, o); vx, vy = xs - CW // 2 - i, ys - CH // 2 - j; st = []; big = 0
                for q in (vx, vy):
                    A = np.full((s.H, s.W), np.nan); A[ys, xs] = q
                    for ax in (0, 1): D = abs(np.diff(A, axis=ax)); st.append(np.nanmax(D)); big += int((D > 3).sum())
                off = int((s.box(C, vy, vx, H // G, W // G) - g).sum())
                out.append((name, int(max(st)) * G, big, bad, off)); t = tot.setdefault(name, [0, 0, 0, 0]); t[0] = max(t[0], out[-1][1])
                for z in (1, 2, 3): t[z] += out[-1][z + 1]
            print(f'{s.name:5} {n:3} chunks {len(ys):6} pos | ' + ' | '.join('%s %d/%d/%d/%d' % (q[0], *q[1:]) for q in out), flush=True)
    for n, t in tot.items(): print(f'TOTAL {n:13} largest {t[0]:3} px  over 24 px: {t[1]:5}  contradictions {t[2]:5}  off-map cells {t[3]}')
class Rule:
    """the chosen rule for one area variant and size: V(camera node), zoom classes"""
    def __init__(s, A, W, H, k=SLOPE, order='yx', island=ISLAND):
        s.A, s.W, s.H = A, W, H; a = A
        s.wide = np.zeros((a.H, a.W), bool); s.vi = np.full((a.H, a.W), (W // G - CW) / 2); s.vj = np.full((a.H, a.W), (H // G - CH) / 2); s.jumps = 0
        for r in a.size:
            ys, xs, F = a.feas(r, W, H); ok = F.any((0, 1)); ys, xs, F = ys[ok], xs[ok], F[:, :, ok]
            if not len(ys): continue
            i, j, bad = place(a, ys, xs, F, k, order); s.vi[ys, xs], s.vj[ys, xs] = i, j; s.wide[ys, xs] = 1
        s.fits = s.wide.copy(); s.wide &= ~a.arena
        # where the place still jumps (two wide parts that share no view): narrow
        for q, off in ((s.vi, np.arange(a.W)[None, :]), (s.vj, np.arange(a.H)[:, None])):
            p = off - q
            for ax in (0, 1):
                D = abs(np.diff(p, axis=ax)) > 3 * k; w = s.wide
                D &= (w[1:] & w[:-1]) if ax == 0 else (w[:, 1:] & w[:, :-1]); s.jumps += int(D.sum())
                if ax == 0: w[1:] &= ~D; w[:-1] &= ~D
                else: w[:, 1:] &= ~D; w[:, :-1] &= ~D
        s.raw = s.wide.copy()
        s.d = s.dist(); s.dropped = []
        lab = s.label(); 
        for n in range(1, lab.max() + 1):
            m = lab == n
            if s.d[m].max() * G < island: s.dropped.append((int(s.d[m].max()) * G, s.chunks(m))); s.wide[m] = 0
        s.d = s.dist(); s.cell = np.zeros(a.room.shape, int)    # 1: a chunk with mostly narrow positions, 2: wide
        for cy, cx in zip(*np.nonzero(a.room)):
            q = np.s_[cy * CH:cy * CH + CH, cx * CW:cx * CW + CW]; n = a.valid[q].sum(); s.cell[cy, cx] = 2 if n and (s.wide[q] & a.valid[q]).sum() * 2 >= n else 1
        # V outside the wide nodes: the nearest wide node's place (only used while the zoom goes)
        s.near = s.nearest()
    def chunks(s, m):
        y, x = np.nonzero(m); return '%d-%d,%d-%d' % (x.min() // CW + s.A.X0, x.max() // CW + s.A.X0, y.min() // CH + s.A.Y0, y.max() // CH + s.A.Y0)
    def dist(s):
        """camera travel (cells) from the narrow positions; a room's border with another room counts as narrow"""
        v = s.A.valid; D = np.where(v & ~s.wide, 0, INF); R = s.A.R
        for ax in (0, 1):
            a, b = (R[1:], R[:-1]) if ax == 0 else (R[:, 1:], R[:, :-1])
            e = (a != b) & (a > 0) & (b > 0)          # doors: seen from half a screen away
            for y, x in zip(*np.nonzero(e)):
                if ax == 1:
                    for c in (x - CW // 2 + 1, x + CW // 2 + 1):
                        if 0 <= c < s.A.W and v[y, c]: D[y, c] = 0
        while 1:
            P = np.pad(D, 1, constant_values=INF); n = np.where(v, np.minimum(D, np.minimum.reduce([P[:-2, 1:-1], P[2:, 1:-1], P[1:-1, :-2], P[1:-1, 2:]]) + 1), INF)
            if (n == D).all(): return D
            D = n
    def label(s):
        L = np.where(s.wide, np.arange(1, s.wide.size + 1).reshape(s.wide.shape), 0)
        while 1:
            P = np.pad(L, 1); n = np.where(s.wide, np.maximum.reduce([L, P[:-2, 1:-1], P[2:, 1:-1], P[1:-1, :-2], P[1:-1, 2:]]), 0)
            if (n == L).all(): break
            L = n
        u = np.unique(L[L > 0]); return np.searchsorted(u, L) + (L > 0) if len(u) else L
    def nearest(s):
        idx = np.where(s.fits, np.arange(s.fits.size).reshape(s.fits.shape), -1)
        for _ in range(60):
            P = np.pad(idx, 1, constant_values=-1); n = idx
            for q in (P[:-2, 1:-1], P[2:, 1:-1], P[1:-1, :-2], P[1:-1, 2:]): n = np.where(n < 0, q, n)
            if (n == idx).all(): break
            idx = n
        return idx
class Zoom:
    """the state: the zoom wanted (1 wide, 0 the GBA's height) and the change under way"""
    def __init__(s, R): s.R = R; s.on = None; s.t = EASE; s.since = 999; s.hist = []
    def step(s, y, x, event=0, cut=0, zero=None):
        R = s.R; A = R.A; y = min(max(y, 0), A.H - 1); x = min(max(x, 0), A.W - 1); v = A.valid[y, x]; ch = 0; s.since += 1
        s.hist = [] if cut else s.hist[-7:] + [(y, x)]
        if s.on is None or cut:
            n = int(v and R.wide[y, x]); ch = 2 if s.on is not None and n != s.on else 0; s.on = n; s.t = EASE; s.since = 999
        elif s.on:
            go = v and not R.wide[y, x]
            if not go and not event:
                dy, dx = np.sign(y - s.hist[0][0]), np.sign(x - s.hist[0][1])
                if zero is None: zero = (y + 3, x)        # (Zero stands about 24 px below the camera)
                if abs(y - s.hist[0][0]) > abs(x - s.hist[0][1]):
                    dx = 0; cy, cx = min(zero[0] // CH, A.NY - 1), min(max(zero[1] // CW, 0), A.NX - 1)
                    if not (R.cell[cy, cx] == 1): dy = 0      # going down past a pit is not going into it
                else: dy = 0
                for q in range(1, LOOK // G + 1) if dy or dx else ():
                    yy, xx = y + dy * q, x + dx * q
                    if not (0 <= yy < A.H and 0 <= xx < A.W and A.valid[yy, xx]): break
                    if not R.wide[yy, xx]: go = 1; break
                if not go and zero:     # Zero himself is in a narrow chunk already (a pit, a door)
                    zy, zx = zero[0], zero[1]
                    if 0 <= zy < A.H and 0 <= zx < A.W and A.R[zy, zx] and A.R[zy, zx] != A.R[y, x] : go = 1
            if go: s.on = 0; s.t = 0; s.since = 0; ch = 1
        elif v and not event and s.since >= HOLD and R.wide[y, x] and R.d[y, x] * G > OUT: s.on = 1; s.t = 0; s.since = 0; ch = 1
        if s.t < EASE: s.t += 1
        return ch
# main paths: the GBA camera's way points, px (checkpoints, doors, scripted places)
PATH = {'base':((9,0),[(10920,1520),(10680,1520),(10200,1680),(9720,1680),(9240,1200),(10320,1100)]), 'base2':((9,0),[(10200,1680),(9240,1840),(9240,2000)]),
 'm1':((0,1),[(7080,3920),(8000,3920),(9500,3960),(10920,3960),(10920,4720),(11400,4720)]), 'm2':((0,2),[(11640,4720),(10920,4720),(10920,4000),(9500,3920),(7560,3920),(7040,3920)]),
 'm3':((1,1),[(10520,711),(13320,700),(16920,400),(17160,560),(17640,560)]), 'm4':((1,2),[(17400,560),(16680,560),(12000,560),(8120,720)]),
 'm5':((2,1),[(12672,1239),(15240,1520)]), 'm5t':((2,1),[(17008,1520),(19080,1400),(19320,1520),(19896,1520)]), 'm6':((2,2),[(17472,1520),(20000,1400),(21720,1520),(21960,1520)]),
 'm7':((3,1),[(17968,583),(19800,560),(21240,240),(21700,240)]), 'm8':((3,2),[(17960,583),(18272,560),(22680,560)]),
 'm9':((4,1),[(7120,720),(5000,580),(1256,560),(1100,560)]), 'm10':((4,2),[(7072,720),(5000,580),(1256,560),(1100,560)]),
 'm11':((5,1),[(3872,1680),(2040,1360),(1700,1360)]), 'm12':((5,2),[(3872,1680),(3768,2160)]), 'm13':((9,1),[(10672,1415),(10320,1680),(9240,1840),(9272,2000)]),
 'm14':((6,1),[(3960,6640),(3480,6480),(3000,7000),(2160,7400)]), 'm15a':((7,1),[(4992,6480),(5400,6400),(5400,2960)]), 'm15b':((7,1),[(5640,2960),(6100,2960)]),
 'm16':((8,1),[(6880,2960),(7800,2960),(8520,2960),(10440,2960),(12720,2960)])}
def route(A, a, b):
    """a camera path between two points: resting places cheap, others dear, other rooms dearer"""
    f = lambda p: ((p[1] // G) - A.Y0 * CH, (p[0] // G) - A.X0 * CW); a, b = f(a), f(b); Q = [(0, a, None)]; D = {}
    while Q:
        c, p, q = heapq.heappop(Q)
        if p in D: continue
        D[p] = q
        if p == b: break
        for i in range(4):
            n = (p[0] + (0, 0, 1, -1)[i], p[1] + (1, -1, 0, 0)[i])
            if n in D or not (0 <= n[0] < A.H and 0 <= n[1] < A.W): continue
            w = 1 if A.valid[n] else 6 if A.R[n] else 60
            if A.valid[n] and (n[0] % CH) != CH // 2: w += .2
            if A.R[n] != A.R[p]: w += 30
            heapq.heappush(Q, (c + w, n, p))
    p, o = b, []
    while p: o.append(p); p = D.get(p)
    return o[::-1]
def report_path(W, H, verbose):
    R = {}; tot = 0; print(f'view {W}x{H}: zoom changes on the main paths (camera at 4 px/frame there and back)')
    for m, (key, pts) in PATH.items():
        if key not in R: R[key] = Rule(Area(*key), W, H)
        r = R[key]; A = r.A; p = []
        for a, b in zip(pts, pts[1:]): p += route(A, a, b)
        for leg, q in (('->', p), ('<-', p[::-1])):
            z = Zoom(r); ev = []; run = 0; z.step(*q[0]); first = z.on; wide = 0
            for n, (y, x) in enumerate(q):
                for sub in (0, 1):
                    if z.step(y, x): ev.append((n * G, 'out' if z.on else 'in', x // CW + A.X0, y // CH + A.Y0))
                wide += z.on; run = max(run, 0)
            gaps = [b[0] - a[0] for a, b in zip(ev, ev[1:])]; tot += len(ev) if leg == '->' else 0
            if leg == '->' or verbose: print(f"{m:5}{leg} {len(p) * G:5} px  starts {'wide' if first else 'near'}  wide {100 * wide // len(q):3}%  changes {len(ev)}: " + ' '.join('%s@%d,%d(%d px)' % (e[1], e[2], e[3], e[0]) for e in ev) + (f'  nearest two {min(gaps)} px' if gaps else ''))
    for k, r in R.items():
        if r.dropped: print('   small wide parts kept zoomed in, area %d:%d:' % k, '; '.join('%s (%d px)' % (c, d) for d, c in r.dropped))
        if r.jumps: print('   area %d:%d: %d steps between wide parts that share no view -> narrow' % (*k, r.jumps))
    print('TOTAL', tot, 'changes one way')
def report_trace(W, H):
    T = pickle.load(open(HERE + '/ps/traces.pkl', 'rb')); R = {}; n = 0; offp = []; crop = []; mv = []; ch = {}; evch = 0; nudged = 0; skp = []; gap = []; bad = 0
    for p, m, v, seg in T:
        z = prev = pv = None; last = None
        for F, a, ev, x, y, zx, zy in seg:
            if (a, v) not in R:
                try: R[a, v] = Rule(Area(a, v), W, H)
                except Exception: R[a, v] = None
            r = R[a, v]
            if not r: prev = None; continue
            A = r.A; cx, cy = x + 120 - A.X0 * 240, y + 80 - A.Y0 * 160; gx, gy = cx // G, cy // G
            if not (0 <= gx < A.W and 0 <= gy < A.H): prev = None; continue
            cut = not prev or prev[0] != F - 1 or prev[1] != (a, v) or abs(x - prev[2]) > 24 or abs(y - prev[3]) > 24
            if cut: z = Zoom(r) if not z or z.R is not r else z
            Z = ((zy - A.Y0 * 160) // G, (zx - A.X0 * 240) // G); c = z.step(gy, gx, ev, cut, Z)
            if c == 1:
                ch.setdefault((m, a, v, x // 240 + 0, y // 160, 'out' if z.on else 'in'), 0); ch[m, a, v, x // 240, y // 160, 'out' if z.on else 'in'] += 1; evch += ev
                if last is not None: gap.append(F - last)
                last = F
            if cut: last = None
            # the picture: V(p) between the lattice nodes, then towards the GBA screen by the zoom
            t = z.t / EASE; t = t * t * (3 - 2 * t); k = t if not z.on else 1 - t   # k: 1 = the GBA screen
            q = r.near[gy, gx]; ok = A.valid[gy, gx]
            if ok and q >= 0:
                fx, fy = cx / G - gx, cy / G - gy; vx = vy = ws = 0
                for iy, ix, w in ((gy, gx, (1 - fx) * (1 - fy)), (gy, gx + 1, fx * (1 - fy)), (gy + 1, gx, (1 - fx) * fy), (gy + 1, gx + 1, fx * fy)):
                    if iy < A.H and ix < A.W and r.fits[iy, ix]: vx += w * (ix - r.vi[iy, ix]); vy += w * (iy - r.vj[iy, ix]); ws += w
                if ws > 0: vx, vy = (vx / ws - CW // 2) * G, (vy / ws - CH // 2) * G
                else: qy, qx = divmod(int(q), A.W); vx, vy = (qx - r.vi[qy, qx] - CW // 2) * G, (qy - r.vj[qy, qx] - CH // 2) * G
                gl, gt = cx - 120, cy - 80; l, t_, rr, b = vx + (gl - vx) * k, vy + (gt - vy) * k, vx + W + (gl + 240 - vx - W) * k, vy + H + (gt + 160 - vy - H) * k
                L, T_, RR, B = (int(round(e)) for e in (l, t_, rr, b)); n += 1
                if k == 0 and not A.clear(L, T_, W, H, A.R[gy, gx], gl, gt):     # between the nodes, at a corner: a few px back onto the map
                    L, T_ = min(((L + i, T_ + j) for i in range(-8, 9) for j in range(-8, 9) if L + i <= gl + 4 and L + i + W >= gl + 236 and T_ + j <= gt + 4 and T_ + j + H >= gt + 156 and A.clear(L + i, T_ + j, W, H, A.R[gy, gx], gl, gt)), key=lambda q: abs(q[0] - L) + abs(q[1] - T_) + 99 * (q[0] > gl or q[1] > gt or q[0] + W < gl + 240 or q[1] + H < gt + 160), default=(L, T_)); RR, B = L + W, T_ + H; nudged += 1
                c2 = max(L - gl, gl + 240 - RR, T_ - gt, gt + 160 - B, 0)
                if c2 > 1: crop.append((c2, m, x // 240, y // 160, F, p))
                o = so = 0
                for iy in range(max(T_, 0) // 160, max(B - 1, 0) // 160 + 1):
                    for ix in range(max(L, 0) // 240, max(RR - 1, 0) // 240 + 1):
                        if iy >= A.NY or ix >= A.NX: continue
                        if A.room[iy, ix] == A.R[gy, gx] or A.wall[iy * CH, ix * CW]: continue
                        x0, x1, y0, y1 = max(L, ix * 240), min(RR, ix * 240 + 240), max(T_, iy * 160), min(B, iy * 160 + 160)
                        ar = (x1 - x0) * (y1 - y0)
                        sk = A.skirt[iy * CH, ix * CW]; gg = max(0, min(x1, gl + 240) - max(x0, gl)) * max(0, min(y1, gt + 160) - max(y0, gt)); 
                        if sk: so += ar - gg
                        else: o += ar - gg
                if so > 0: skp.append((so, m, x // 240, y // 160, z.on, round(k, 2), F))
                if o > 0: offp.append((o, m, x // 240, y // 160, z.on, round(k, 2), F))
                if pv and not cut and k == pv[2] and k == 0: mv.append((max(abs(L - pv[0]), abs(T_ - pv[1])), max(abs(x - prev[2]), abs(y - prev[3])), m, x // 240, y // 160))
                pv = (L, T_, k)
            else: pv = None; bad += not ok
            prev = (F, (a, v), x, y)
    print(f'view {W}x{H}: {n} logged frames ({bad} more with the camera off its resting places)')
    print('off-map frames at rest', sum(q[5] == 0 for q in offp), 'worst', max([q for q in offp if q[5] == 0] or [0]), '; places', sorted({q[1:4] for q in offp if q[5] == 0}))
    print('off-map frames during a change', len({q[1:] for q in offp if q[5] > 0}), 'places', sorted({q[1:4] for q in offp if q[5] > 0}), 'worst', sorted(offp, reverse=1)[:6])
    print('GBA screen cut by the view over 4 px, frames', sum(q[0] > 4 for q in crop), sorted({(q[1:4]) for q in crop if q[0] > 4}), ' any', len(crop), 'places', sorted({q[1:4] for q in crop}), 'worst', sorted(crop, reverse=1)[:4])
    print('largest view move a frame at full zoom', sorted(mv, reverse=1)[:4], ' moves while the camera stands still:', sum(a > 0 and b == 0 for a, b, *_ in mv))
    print('frames with the layout chunks beside the map in view (dips)', len(skp), 'places', sorted({q[1:4] for q in skp}), 'worst', max(skp or [0]))
    print('nudged onto the map at a corner, frames', nudged)
    print('zoom changes', sum(ch.values()), 'in events', evch, ' shortest gap', sorted(gap)[:5], 'frames'); 
    for k, c in sorted(ch.items()): print('  m%s'.replace('m%s', '%s') % k[0], 'area %d:%d chunk %d,%d %s' % k[1:], 'x%d' % c)
if __name__ == '__main__':
    c = _a[1] if len(_a) > 1 else 'map'; W, H = (int(_a[2]), int(_a[3])) if len(_a) > 3 else (480, 320)
    {'map': report_map, 'rules': report_rules, 'trace': report_trace}.get(c, lambda W, H: report_path(W, H, '-v' in _a))(W, H)
