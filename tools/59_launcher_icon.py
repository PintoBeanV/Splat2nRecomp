# Splat2nRecomp tools/59_launcher_icon.py (2026-12-10, redrawn 2026-12-27): draws the Splat2nRecomp.exe icon. ORIGINAL art, no
# game files and no Nintendo font or logo (the exe is shipped): a gooey ink splash (shapes blurred then cut, so they merge like
# ink: streaks, drops, a shine) behind a chunky hand-lettered "2" drawn as a thick brush path with a dark outline and a lighter
# edge. At 256/64/48/32/16 px. Called by tools/59_make_launcher.ps1. Run: python -I tools\59_launcher_icon.py <out.ico>
import math, random, sys
from PIL import Image, ImageDraw, ImageFilter, ImageChops

S = 1024                                          # drawn big, scaled down (smooth edges)
PINK, PINK_HI, YELLOW, YELLOW_HI, DARK = (242, 36, 132), (255, 120, 186), (232, 255, 30), (250, 255, 170), (26, 8, 40)


def goo(draw_fn, blur, cut=128):
    """shapes drawn white on a mask, blurred and cut again: touching shapes melt together like ink"""
    m = Image.new('L', (S, S), 0); draw_fn(ImageDraw.Draw(m))
    m = m.filter(ImageFilter.GaussianBlur(blur))
    return m.point(lambda v: 255 if v >= cut else 0).filter(ImageFilter.GaussianBlur(1.2))


def splash_shapes(d, cx, cy, r, seed):
    rnd = random.Random(seed)
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=255)
    n = 14
    for k in range(n):
        a = k / n * 2 * math.pi + rnd.uniform(-0.18, 0.18)
        ca, sa = math.cos(a), math.sin(a)
        br = r * rnd.uniform(0.28, 0.42); dist = r * rnd.uniform(0.62, 0.9)       # lobes round the edge
        x, y = cx + ca * dist, cy + sa * dist; d.ellipse((x - br, y - br, x + br, y + br), fill=255)
        if k % 2 == 0:                                                              # a tapered streak out to a drop
            L = r * rnd.uniform(1.25, 1.55); w = r * rnd.uniform(0.09, 0.14)
            px, py = -sa, ca
            d.polygon([(cx + ca * r * 0.8 + px * w, cy + sa * r * 0.8 + py * w), (cx + ca * L, cy + sa * L),
                       (cx + ca * r * 0.8 - px * w, cy + sa * r * 0.8 - py * w)], fill=255)
            dr = w * rnd.uniform(1.0, 1.4); x, y = cx + ca * L, cy + sa * L
            d.ellipse((x - dr, y - dr, x + dr, y + dr), fill=255)
        if k % 3 == 1:                                                              # loose drops
            dd, dr = r * rnd.uniform(1.3, 1.5), r * rnd.uniform(0.05, 0.09)
            x, y = cx + math.cos(a + 0.2) * dd, cy + math.sin(a + 0.2) * dd
            d.ellipse((x - dr, y - dr, x + dr, y + dr), fill=255)


def two_path():
    """the "2": a fat top hook, a sweeping neck, a flat base, a little slanted; points in 0..1"""
    pts = []
    for i in range(26):                                                             # the hook: from the left, over the top
        t = math.pi * (1.08 - 1.28 * i / 25)
        pts.append((0.5 + 0.25 * math.cos(t), 0.33 - 0.2 * math.sin(t)))
    x0, y0 = pts[-1]
    for i in range(1, 16):                                                          # the neck down to the bottom left
        t = i / 15; pts.append((x0 + (0.22 - x0) * t - 0.05 * math.sin(t * math.pi), y0 + (0.8 - y0) * t))
    for i in range(1, 10): pts.append((0.22 + 0.58 * i / 9, 0.8 + 0.012 * math.sin(i / 9 * math.pi)))   # the base
    return pts


def brush(i, n):
    t = i / (n - 1)                                     # 0..1 along the path: hook 1.15, neck 0.72, base 1.0
    return 1.15 - 0.43 * math.sin(min(1, max(0, (t - 0.35) / 0.4)) * math.pi / 2) if t < 0.75 else 0.72 + 0.28 * min(1, (t - 0.75) / 0.08)


def stroke(d, pts, w, fill, ox=0, oy=0, extra=0):
    n = len(pts); dense = []
    for i in range(n - 1):                              # filled circles every few px = a brush stroke of changing width
        (x1, y1), (x2, y2) = pts[i], pts[i + 1]; steps = max(1, int(math.hypot(x2 - x1, y2 - y1) / 3))
        for s in range(steps):
            u = s / steps; dense.append((x1 + (x2 - x1) * u, y1 + (y2 - y1) * u, brush(i + u, n)))
    dense.append(pts[-1] + (brush(n - 1, n),))
    for x, y, k in dense:
        h = (w * k + extra) / 2; d.ellipse((x + ox - h, y + oy - h, x + ox + h, y + oy + h), fill=fill)


def main(out):
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    cx, cy, r = S * 0.5, S * 0.5, S * 0.3
    ink = goo(lambda d: splash_shapes(d, cx, cy, r, 11), 18)
    shadow = Image.new('RGBA', (S, S), (0, 0, 0, 0)); shadow.putalpha(ink.point(lambda v: v * 110 // 255))
    img.alpha_composite(shadow.transform((S, S), Image.AFFINE, (1, 0, -16, 0, 1, -22)).filter(ImageFilter.GaussianBlur(16)))
    layer = Image.new('RGBA', (S, S), PINK + (255,)); layer.putalpha(ink); img.alpha_composite(layer)
    shine = goo(lambda d: (d.ellipse((cx - r * 0.62, cy - r * 0.72, cx - r * 0.12, cy - r * 0.42), fill=255),
                           d.ellipse((cx - r * 0.78, cy - r * 0.38, cx - r * 0.56, cy - r * 0.16), fill=255)), 10)
    shine = ImageChops.multiply(shine, ink)
    hl = Image.new('RGBA', (S, S), PINK_HI + (255,)); hl.putalpha(shine.point(lambda v: v * 200 // 255)); img.alpha_composite(hl)

    # the "2": slanted brush path, outline, body, lighter top edge
    sl = 0.16; P = [((x - 0.5) * S * 0.62 + S * 0.5 - (y - 0.5) * S * sl, (y - 0.5) * S * 0.7 + S * 0.53) for x, y in two_path()]
    W = S * 0.11
    lay = Image.new('RGBA', (S, S), (0, 0, 0, 0)); d = ImageDraw.Draw(lay)
    stroke(d, P, W, DARK + (255,), 8, 12, S * 0.07)                               # drop outline
    stroke(d, P, W, DARK + (255,), 0, 0, S * 0.055)
    stroke(d, P, W, YELLOW + (255,))
    hi = Image.new('L', (S, S), 0); stroke(ImageDraw.Draw(hi), P, W * 0.42, 255, -W * 0.16, -W * 0.2)
    body = Image.new('L', (S, S), 0); stroke(ImageDraw.Draw(body), P, W * 0.86, 255)
    hi = ImageChops.multiply(hi.filter(ImageFilter.GaussianBlur(4)), body)
    hy = Image.new('RGBA', (S, S), YELLOW_HI + (255,)); hy.putalpha(hi.point(lambda v: v * 170 // 255)); lay.alpha_composite(hy)
    img.alpha_composite(lay)

    sizes = [256, 64, 48, 32, 16]
    img.save(out, sizes=[(s, s) for s in sizes])
    img.resize((256, 256), Image.LANCZOS).save(out.replace('.ico', '.png'))
    for s in (128, 512):                                # RecompLauncher listing icon sizes
        img.resize((s, s), Image.LANCZOS).save(out.replace('.ico', '_%d.png' % s))
    print('icon:', out)


if __name__ == '__main__':
    main(sys.argv[1])
