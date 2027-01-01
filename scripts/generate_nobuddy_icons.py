#!/usr/bin/env python3
"""Generate Connected{High,Low,Not}NoBuddy.ico, the globe for "Kad firewalled, no buddy".

Takes MFC's Connected{High,Low,Not}Low.ico and turns the yellow Kad arrow (top right)
blue; the eD2K arrow and the globe stay as they are.

Usage: python3 scripts/generate_nobuddy_icons.py
"""

import sys
from pathlib import Path

from icon_tools import report, write_ico

try:
    from PIL import Image
except ImportError:
    sys.exit("Pillow is required: uv sync (or pip3 install Pillow)")

ROOT = Path(__file__).resolve().parent.parent
ICONS = ROOT / "resources" / "icons"

# the Kad arrow's corner
ARROW_LEFT, ARROW_BOTTOM = 10, 8


def blue(r, g, b):
    """A yellow shade as blue: dark edge, body and highlight keep their steps."""
    light = max(r, g) / 255
    if b > 0x60:   # highlight
        t = b / 255
        return round(0x58 + 0xA0 * t), round(0x88 + 0x70 * t), 255
    return round(0x40 * light), round(0x80 * light), round(0xFF * min(1.0, light * 1.08))


def best_frame(path):
    """The true colour frame; Pillow opens the 16 colour one of the same size."""
    ico = Image.open(path).ico
    i = max(range(len(ico.entry)), key=lambda n: ico.entry[n].bpp)
    return ico.frame(i).convert("RGBA")


def main():
    for ed2k in ("High", "Low", "Not"):
        img = best_frame(ICONS / f"Connected{ed2k}Low.ico")
        px = img.load()
        for y in range(ARROW_BOTTOM):
            for x in range(ARROW_LEFT, img.width):
                r, g, b, a = px[x, y]
                if a and r > b and g > b and r > 0x40:   # yellow only, not the globe
                    px[x, y] = (*blue(r, g, b), a)
        out = ICONS / f"Connected{ed2k}NoBuddy.ico"
        write_ico(out, [img], png_from=256)
        report(ROOT, out, (img.width,))


if __name__ == "__main__":
    main()
