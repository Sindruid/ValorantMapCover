"""Draws the installer's icon and wizard pictures: the Map Cover mark (a ring with its top half covered).

    python tools/installer/make-art.py

Writes art/mapcover.ico, art/wizard-<w>.png (the picture on the first and last page) and
art/small-<w>.png (top right of the progress page), several sizes each so they stay sharp at any
Windows display scale. Drawn 8x larger and scaled down, so the edges are smooth; the backgrounds
are transparent, so they suit both the light and the dark look. Needs Pillow. The outputs are
committed, so packaging doesn't need Pillow; run this again only if the mark changes.
"""
import os

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "art")
ACCENT = (226, 75, 26, 255)     # #e24b1a, the site's and the settings page's accent
RING = (236, 236, 240, 255)
DISC = (22, 22, 26, 255)
SS = 8


def mark(size, ring_dark=False):
    """The logo on a dark disc (so it reads on light and dark), size x size."""
    n = size * SS
    im = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.ellipse((0, 0, n - 1, n - 1), fill=DISC)
    c, r = n / 2, n * 0.34
    w = max(SS, round(n * 0.075))
    d.ellipse((c - r, c - r, c + r, c + r), outline=RING, width=w)
    k = r * 0.64
    d.pieslice((c - k, c - k, c + k, c + k), 180, 360, fill=ACCENT)
    return im.resize((size, size), Image.LANCZOS)


def wizard(w, h, size):
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    m = mark(size)
    im.alpha_composite(m, ((w - size) // 2, int(h * 0.5) - size // 2))
    return im


def main():
    os.makedirs(OUT, exist_ok=True)
    # Modern wizard picture: 164x314 at 100%; 125, 150, 175 and 200%.
    for scale in (100, 125, 150, 175, 200):
        w, h = 164 * scale // 100, 314 * scale // 100
        wizard(w, h, 120 * scale // 100).save(os.path.join(OUT, f"wizard-{w}.png"))
    for scale in (100, 125, 150, 175, 200):
        n = 55 * scale // 100
        mark(n).save(os.path.join(OUT, f"small-{n}.png"))
    icons = [mark(n) for n in (16, 24, 32, 48, 64, 128, 256)]
    icons[-1].save(os.path.join(OUT, "mapcover.ico"), sizes=[(i.width, i.height) for i in icons],
                   append_images=icons[:-1])
    print("wrote", ", ".join(sorted(os.listdir(OUT))))


if __name__ == "__main__":
    main()
