# Splat2nRecomp tools/59_launcher_icon.py (2026-12-10): draws the Splat2nRecomp.exe icon (original art, no game files): a pink ink
# splat with a yellow "2", at 256/64/48/32/16 px. Called by tools/59_make_launcher.ps1. Run: python -I tools\59_launcher_icon.py <out.ico>
import math, random, sys
from PIL import Image, ImageDraw, ImageFont, ImageFilter

S = 1024                                          # drawn big, scaled down (smooth edges)
PINK, YELLOW, DARK = (240, 46, 126, 255), (235, 255, 40, 255), (30, 10, 45, 255)


def splat(d, cx, cy, r, col, seed):
    rnd = random.Random(seed)
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=col)
    for k in range(11):                           # blobs and drops around the edge
        a = k / 11 * 2 * math.pi + rnd.uniform(-0.2, 0.2)
        dist, br = r * rnd.uniform(0.75, 0.95), r * rnd.uniform(0.22, 0.36)
        x, y = cx + math.cos(a) * dist, cy + math.sin(a) * dist
        d.ellipse((x - br, y - br, x + br, y + br), fill=col)
        if k % 3 == 0:
            dd, dr = r * rnd.uniform(1.12, 1.25), r * rnd.uniform(0.07, 0.11)
            x, y = cx + math.cos(a) * dd, cy + math.sin(a) * dd
            d.ellipse((x - dr, y - dr, x + dr, y + dr), fill=col)


def main(out):
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    sh = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    splat(ImageDraw.Draw(sh), S / 2 + 18, S / 2 + 26, S * 0.34, (0, 0, 0, 120), 7)
    img.alpha_composite(sh.filter(ImageFilter.GaussianBlur(14)))
    d = ImageDraw.Draw(img)
    splat(d, S / 2, S / 2, S * 0.34, PINK, 7)
    font = None
    for name in ('ariblk.ttf', 'arialbd.ttf', 'segoeuib.ttf'):
        try: font = ImageFont.truetype(name, int(S * 0.62)); break
        except OSError: pass
    if font is None: font = ImageFont.load_default()
    box = d.textbbox((0, 0), '2', font=font)
    tx, ty = S / 2 - (box[0] + box[2]) / 2, S / 2 - (box[1] + box[3]) / 2
    for k in range(16):                           # dark outline, then the yellow 2
        a = k / 16 * 2 * math.pi
        d.text((tx + math.cos(a) * 22, ty + math.sin(a) * 22), '2', font=font, fill=DARK)
    d.text((tx, ty), '2', font=font, fill=YELLOW)
    img.save(out, sizes=[(256, 256), (64, 64), (48, 48), (32, 32), (16, 16)])
    img.resize((256, 256), Image.LANCZOS).save(out.replace('.ico', '.png'))
    print('icon:', out)


if __name__ == '__main__':
    main(sys.argv[1])
