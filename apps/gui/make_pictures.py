#!/usr/bin/env python3
"""Draw the sample pictures shipped in /home/user/Pictures (needs Pillow)."""
import math, os, random, sys
from PIL import Image, ImageDraw, ImageFilter
out = sys.argv[1]
os.makedirs(out, exist_ok=True)

def vgrad(w, h, stops):
    im = Image.new("RGB", (1, h))
    for y in range(h):
        t = y / (h - 1) * (len(stops) - 1)
        i = min(int(t), len(stops) - 2); f = t - i
        im.putpixel((0, y), tuple(int(a + (b - a) * f) for a, b in zip(stops[i], stops[i + 1])))
    return im.resize((w, h))

def ridge(d, w, h, base, amp, col, rnd):
    ph = [rnd.uniform(0, 6.28) for _ in range(5)]
    pts = [(x, base - amp * sum(math.sin(x / w * 6.28 * (k + 1) * 0.9 + ph[k]) / (k + 1.3) for k in range(5)))
           for x in range(0, w + 8, 8)]
    d.polygon([(0, h)] + pts + [(w, h)], fill=col)

def mountains():
    rnd = random.Random(7); w, h = 1280, 800
    im = vgrad(w, h, [(24, 32, 72), (120, 78, 130), (244, 150, 110), (255, 214, 150)])
    d = ImageDraw.Draw(im)
    d.ellipse((820, 330, 940, 450), fill=(255, 240, 200))
    for i, c in enumerate([(120, 90, 130), (84, 66, 112), (52, 46, 88), (26, 28, 58)]):
        ridge(d, w, h, 480 + i * 80, 60 + i * 6, c, rnd)
    im.save(os.path.join(out, "mountains.jpg"), quality=88)

def night():
    rnd = random.Random(3); w, h = 1280, 800
    im = vgrad(w, h, [(6, 8, 22), (14, 22, 52), (20, 60, 84)])
    d = ImageDraw.Draw(im)
    for _ in range(420):
        x, y, s = rnd.randrange(w), rnd.randrange(600), rnd.choice([1, 1, 1, 2])
        c = rnd.randrange(130, 256); d.rectangle((x, y, x + s - 1, y + s - 1), fill=(c, c, min(255, c + 20)))
    d.ellipse((180, 110, 290, 220), fill=(236, 236, 220))
    x = 0
    while x < w:
        bw, bh = rnd.randrange(50, 110), rnd.randrange(120, 340)
        d.rectangle((x, h - bh, x + bw, h), fill=(10, 12, 26))
        for wy in range(h - bh + 12, h - 10, 20):
            for wx in range(x + 8, x + bw - 10, 16):
                if rnd.random() < 0.4: d.rectangle((wx, wy, wx + 6, wy + 9), fill=(250, 204, 110))
        x += bw + rnd.randrange(0, 8)
    im.save(os.path.join(out, "city.png"), optimize=True)

def shapes():
    w = h = 512
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    for i, c in enumerate([(61, 220, 151), (96, 165, 250), (251, 191, 36), (248, 113, 113)]):
        a = math.pi / 2 * i + 0.5
        l = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        x, y = w / 2 + 95 * math.cos(a), h / 2 + 95 * math.sin(a)
        ImageDraw.Draw(l).ellipse((x - 120, y - 120, x + 120, y + 120), fill=c + (170,))
        im = Image.alpha_composite(im, l)
    im.save(os.path.join(out, "transparent.png"), optimize=True)

mountains(); night(); shapes()
