#!/usr/bin/env python3
"""Generate the Clockwise launcher icon at every Android density.

The mark is a seven-segment "C" (Clockwise) in the app's cyan, with the
display's colon in the app's purple, on the dark navy the app uses for its
surfaces. Drawn rather than traced from an SVG so there's no external
rasteriser dependency -- the shape is only rounded rectangles and circles.

Everything is drawn at 8x and downsampled, which is what keeps the rounded
corners smooth at 48px where anti-aliasing actually matters.

Adaptive icons (Android 8+) get a separate foreground layer: the system masks
it to whatever shape the launcher wants and can crop up to ~25% on each edge,
so the mark is drawn smaller there, inside the guaranteed-safe centre.

    python tools/gen_icon.py

Writes into android/app/src/main/res/. Re-run after changing any constant
below; nothing else needs regenerating.
"""

from pathlib import Path
from PIL import Image, ImageDraw

BG      = (14, 18, 48, 255)      # #0E1230 dark navy -- matches the app's dark surface
CYAN    = (0, 229, 255, 255)     # #00E5FF -- app accent
PURPLE  = (124, 77, 255, 255)    # #7C4DFF -- app secondary, used for the colon

SS = 8            # supersample factor
BASE = 192.0      # design canvas the coordinates below are expressed in

RES = Path(__file__).resolve().parent.parent / "android/app/src/main/res"

# density -> launcher icon size in px
DENSITIES = {
    "mdpi":    48,
    "hdpi":    72,
    "xhdpi":   96,
    "xxhdpi": 144,
    "xxxhdpi":192,
}


def rrect(d, box, r, fill):
    d.rounded_rectangle(box, radius=r, fill=fill)


def draw_mark(d, size, scale=1.0, offset=(0.0, 0.0)):
    """Draw the seven-segment C and the colon.

    scale/offset let the adaptive foreground shrink the mark into the safe
    zone without duplicating any coordinates.
    """
    k = size / BASE
    cx, cy = size / 2, size / 2

    # The mark spans x=58..158 in design coordinates, so its own centre is 108
    # rather than the canvas centre of 96. Shifting by the difference is what
    # makes the C-plus-colon group sit optically centred in the tile.
    dx = BASE / 2 - (58 + 158) / 2

    def X(v):
        return cx + (v + dx - BASE / 2) * k * scale + offset[0] * size
    def Y(v):
        return cy + (v - BASE / 2) * k * scale + offset[1] * size
    def S(v):
        return v * k * scale

    # Seven-segment "C": top bar, two left bars, bottom bar.
    for x, y, w, h in ((72, 40, 60, 16),
                       (58, 50, 16, 42),
                       (58, 100, 16, 42),
                       (72, 136, 60, 16)):
        rrect(d, (X(x), Y(y), X(x + w), Y(y + h)), S(6), CYAN)

    # The colon, offset right the way it sits on a real display.
    for ccx, ccy in ((150, 66), (150, 126)):
        r = S(8)
        d.ellipse((X(ccx) - r, Y(ccy) - r, X(ccx) + r, Y(ccy) + r), fill=PURPLE)


def legacy_icon(size):
    """Square icon with its own rounded corners, for pre-Android-8 launchers."""
    img = Image.new("RGBA", (size * SS, size * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    rrect(d, (0, 0, size * SS - 1, size * SS - 1), 42 / BASE * size * SS, BG)
    draw_mark(d, size * SS)
    return img.resize((size, size), Image.LANCZOS)


def adaptive_foreground(size):
    """Transparent layer holding just the mark, shrunk into the safe zone."""
    img = Image.new("RGBA", (size * SS, size * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    draw_mark(d, size * SS, scale=0.62)
    return img.resize((size, size), Image.LANCZOS)


def adaptive_background(size):
    img = Image.new("RGBA", (size * SS, size * SS), BG)
    return img.resize((size, size), Image.LANCZOS)


def splash_mark(size):
    """The bare mark on transparency, for the launch screen.

    No rounded-square plate here -- the launch theme paints the navy behind it,
    so the mark sits on the window background rather than on a tile floating on
    another background.
    """
    img = Image.new("RGBA", (size * SS, size * SS), (0, 0, 0, 0))
    draw_mark(ImageDraw.Draw(img), size * SS)
    return img.resize((size, size), Image.LANCZOS)


def main():
    # Launch-screen mark, sized in dp (128dp) across the density buckets.
    for dens, mult in (("mdpi", 1), ("hdpi", 1.5), ("xhdpi", 2),
                       ("xxhdpi", 3), ("xxxhdpi", 4)):
        out = RES / f"drawable-{dens}"
        out.mkdir(parents=True, exist_ok=True)
        splash_mark(round(128 * mult)).save(out / "splash_mark.png")
    print("splash_mark.png written for 5 densities")

    for dens, size in DENSITIES.items():
        out = RES / f"mipmap-{dens}"
        out.mkdir(parents=True, exist_ok=True)
        legacy_icon(size).save(out / "ic_launcher.png")
        # Adaptive layers are 108dp where 48dp is the mdpi baseline.
        adp = round(size * 108 / 48)
        adaptive_foreground(adp).save(out / "ic_launcher_foreground.png")
        adaptive_background(adp).save(out / "ic_launcher_background.png")
        print(f"mipmap-{dens}: {size}px legacy, {adp}px adaptive")

    # Play Store listing asset, kept at the Flutter project root.
    store = Path(__file__).resolve().parent.parent / "store_icon_512.png"
    legacy_icon(512).save(store)
    print(f"store icon: {store}")


if __name__ == "__main__":
    main()
