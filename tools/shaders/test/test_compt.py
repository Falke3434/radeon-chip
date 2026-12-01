# composite_t.s (0.58) against a reference: affine source mapping, triangle
# edges with the top-left rule, nearest/bilinear, mask, solid colour,
# colour-1 modulation, SrcAlpha, DestAlpha; 15 operators.
import random, struct, sys, os, math
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from emu import *
from test_comp import pd, fac, code
SH = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..') + '/'
prog = load(SH + 'composite_t.s')

SRC, MSK, DST, BLK = 0x1000, 0x3000, 0x8000, 0x20000
SP, MP, DP, N = 64, 16, 64, 16          # pitches, 16x16 surfaces


def block(op, A, solid, mask, mul, add, km, ka, kb, kd, kdb, dalpha, bil, edges, incl, sx0, sx1, sy0, sy1, mdx, mdy):
    w3 = (4 + 1) | ((4 + 2) << 3) | ((4 + 3) << 6) | ((4 + 0) << 9) | (10 << 15)   # A8R8G8B8
    ds = [1, 2, 3, 0]
    sel = (4 + ds[0]) | ((4 + ds[1]) << 3) | ((4 + ds[2]) << 6) | ((4 + ds[3] if dalpha else 1) << 9)
    codes = code(pd[op][0]) | (code(pd[op][1]) << 6)
    comb = 3 if op == 13 else 2 if op == 14 else 0
    b = [SRC, 0, 0 if solid else 0xffffffff, w3]
    b += [MSK, 0, 0xffffffff if mask else 0, (4 << 9) | (1 << 15)]
    b += [SP] + [f2u(x) for x in A[0]] + [f2u(x) for x in A[1]]
    b += [sx0 | (sx1 << 16), sy0 | (sy1 << 16), f2u(ka), f2u(kb)]
    b += [DST, (sel << 8) | (codes << 20), (DP // 4) | (comb << 16)]
    flags = 1 | (256 if bil else 0) | (512 if edges else 0) | sum(1024 << k for k in range(3) if incl[k])
    b += [MP, flags, mdx & 0xffffffff, mdy & 0xffffffff, N - 1, N - 1]
    b += [f2u(x) for x in mul] + [f2u(x) for x in add] + [f2u(km), f2u(kd), f2u(kdb)]
    for k in range(3):
        b += [f2u(x) for x in (edges[k] if edges else (0, 0, 1))]
    assert len(b) == 48
    return b


def ref(op, A, src, msk, dst, solid, mask, mul, add, km, ka, kb, kd, kdb, dalpha, bil, edges, incl,
        sx0, sx1, sy0, sy1, mdx, mdy, px, py):
    if edges:
        for k in range(3):
            a, b, c = [u2f(f2u(v)) for v in edges[k]]
            E = c + a * px + b * py
            if not (E >= 0 if incl[k] else E > 0):
                return None
    u = A[0][2] + A[0][0] * px + A[0][1] * py
    v = A[1][2] + A[1][0] * px + A[1][1] * py

    def P(x, y):
        x = min(max(x, sx0), sx1); y = min(max(y, sy0), sy1)
        t = [0.0] * 4 if solid else src[y][x][:]
        T = [t[i] * mul[i] + add[i] for i in range(4)]
        m = msk[min(max(y + mdy, 0), N - 1)][min(max(x + mdx, 0), N - 1)] if mask else 0.0
        a = T[3] + km * (m - T[3])
        Aa = a * ka + kb
        return [T[0] * Aa, T[1] * Aa, T[2] * Aa, Aa]
    if bil:
        u -= 0.5; v -= 0.5
        x0 = math.floor(u); y0 = math.floor(v); fx = u - x0; fy = v - y0
        p00, p10, p01, p11 = P(x0, y0), P(x0 + 1, y0), P(x0, y0 + 1), P(x0 + 1, y0 + 1)
        top = [p00[i] + fx * (p10[i] - p00[i]) for i in range(4)]
        bot = [p01[i] + fx * (p11[i] - p01[i]) for i in range(4)]
        s = [top[i] + fy * (bot[i] - top[i]) for i in range(4)]
    else:
        s = P(math.floor(u), math.floor(v))
    d0 = dst[int(py)][int(px)]
    da = (d0[3] if dalpha else 1.0) * kd + kdb
    d = [d0[0] * da, d0[1] * da, d0[2] * da, da]
    Fs = fac(pd[op][0], s[3], da); Fd = fac(pd[op][1], s[3], da)
    x = [p * Fs for p in s]; y = [q * Fd for q in d]
    if op == 13: return [max(i, j) for i, j in zip(x, y)]
    if op == 14: return [min(i, j) for i, j in zip(x, y)]
    return [min(1, max(0, i + j)) for i, j in zip(x, y)]


def edges_of(tri):
    """edge functions of a triangle (inside > 0), top-left rule flags"""
    (x0, y0), (x1, y1), (x2, y2) = tri
    area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)
    sg = 1 if area > 0 else -1
    out, incl = [], []
    for (ax, ay), (bx, by) in (((x0, y0), (x1, y1)), ((x1, y1), (x2, y2)), ((x2, y2), (x0, y0))):
        a = sg * (ay - by); b = sg * (bx - ax); c = sg * (ax * by - bx * ay)
        out.append((a, b, c))
        incl.append(a > 0 or (a == 0 and b > 0))     # left edge or top edge
    return out, incl


random.seed(7)
bad = n = 0
for case in range(220):
    op = case % 15
    mem = Mem(0x40000)
    q = lambda: random.randrange(256)
    src = [[None] * N for _ in range(N)]; dst = [[None] * N for _ in range(N)]; msk = [[0] * N for _ in range(N)]
    for y in range(N):
        for x in range(N):
            S = [q(), q(), q(), q()]                       # A R G B bytes
            mem.write(SRC + y * SP + 4 * x, bytes(S)); src[y][x] = [S[1] / 255, S[2] / 255, S[3] / 255, S[0] / 255]
            D = [q(), q(), q(), q()]
            mem.write(DST + y * DP + 4 * x, bytes(D)); dst[y][x] = [D[1] / 255, D[2] / 255, D[3] / 255, D[0] / 255]
            M = q(); mem.write(MSK + y * MP + x, bytes([M])); msk[y][x] = M / 255
    solid = case % 7 == 3
    mask = case % 5 == 1
    mod = case % 6 == 2
    bil = case % 4 == 1
    dalpha = case % 3 != 0
    mul = [0.0] * 4 if solid else ([random.random() for _ in range(4)] if mod else [1.0] * 4)
    add = [random.random() for _ in range(4)] if solid else [0.0] * 4
    km = 1.0 if mask else 0.0
    ka, kb = random.choice([(1.0, 0.0), (0.6, 0.0), (0.0, 0.7)])
    kd, kdb = random.choice([(1.0, 0.0), (0.5, 0.0), (0.0, 0.3)])
    # a random triangle in the 16x16 destination and a random affine map
    tri = [(random.uniform(0, 16), random.uniform(0, 16)) for _ in range(3)]
    if case % 9 == 0:   # axis-aligned rectangle half with integer corners
        tri = [(2, 2), (12, 2), (12, 10)]
    ed, inc = edges_of(tri)
    th = random.uniform(-3, 3); sc = random.uniform(0.4, 2.0)
    A = ((sc * math.cos(th), -sc * math.sin(th), random.uniform(-4, 20)),
         (sc * math.sin(th), sc * math.cos(th), random.uniform(-4, 20)))
    use_edges = case % 8 != 7
    sx0, sx1, sy0, sy1 = 1, 14, 0, 15
    mdx, mdy = random.randrange(-2, 3), random.randrange(-2, 3)
    blk = block(op, A, solid, mask, mul, add, km, ka, kb, kd, kdb, dalpha, bil, ed if use_edges else None, inc,
                sx0, sx1, sy0, sy1, mdx, mdy)
    for i, w in enumerate(blk):
        mem.write(BLK + 4 * i, struct.pack('<I', w))
    pts = [(x + 0.5, y + 0.5) for y in range(N) for x in range(N)]
    for c0 in range(0, len(pts), 32):
        chunk = pts[c0:c0 + 32]
        ex = run(prog, [BLK, 0], [{2: f2u(px), 3: f2u(py)} for px, py in chunk], mem, nlanes=len(chunk))
        for (px, py), got in zip(chunk, ex):
            want = ref(op, A, src, msk, dst, solid, mask, mul, add, km, ka, kb, kd, kdb, dalpha, bil,
                       ed if use_edges else None, inc, sx0, sx1, sy0, sy1, mdx, mdy, px, py)
            n += 1
            if (got is None) != (want is None) or (got is not None and max(abs(a - b) for a, b in zip(got, want)) > 1e-4):
                bad += 1
                if bad < 10:
                    print('case', case, 'op', op, 'pixel', px, py, 'got', got, 'want', want)
print('composite_t pixels', n, 'bad', bad)

# shared edge: two triangles of a quad cover every pixel exactly once
quad = [(1.0, 1.0), (13.0, 1.0), (13.0, 9.0), (1.0, 9.0)]
cnt = {}
for tri in ([quad[0], quad[1], quad[2]], [quad[2], quad[3], quad[0]]):
    ed, inc = edges_of(tri)
    for y in range(N):
        for x in range(N):
            px, py = x + 0.5, y + 0.5
            if all((c + a * px + b * py >= 0) if i else (c + a * px + b * py > 0) for (a, b, c), i in zip(ed, inc)):
                cnt[(x, y)] = cnt.get((x, y), 0) + 1
print('quad split: pixels', len(cnt), 'covered twice', sum(1 for v in cnt.values() if v > 1),
      'expected', 12 * 8)
