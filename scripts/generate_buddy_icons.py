#!/usr/bin/env python3
"""Generate BuddyServed.ico, BuddyOurs.ico and Forwarding.ico.

BuddyServed -- two green busts: a LowID client (eD2K) or leaf (ed3k) we are the buddy of.
BuddyOurs   -- a red and white lifebuoy: the buddy or relay that keeps us reachable.
Forwarding  -- a node between two others: the Transfers list of forwarded ed3k hop traffic.

The two buddy icons differ in shape, not only in colour: they stand beside each other in
the client lists at 16 px.

Usage: python3 scripts/generate_buddy_icons.py
"""

import sys
from pathlib import Path

from icon_tools import SIZES, SS, report, write_ico

try:
    from PIL import Image, ImageDraw
except ImportError:
    sys.exit("Pillow is required: uv sync (or pip3 install Pillow)")

ROOT = Path(__file__).resolve().parent.parent
ICONS = ROOT / "resources" / "icons"


def canvas(size):
    s = size * SS
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    return img, ImageDraw.Draw(img), s


def done(img, size):
    return img.resize((size, size), Image.LANCZOS)


def bust(d, s, cx, top, r, fill, edge):
    """Head and shoulders; cx, top, r as fractions of the icon."""
    w = max(1, round(s * 0.045))
    body = (cx - r * 1.75, top + r * 1.9, cx + r * 1.75, top + r * 5.4)
    d.pieslice([v * s for v in body], 180, 360, fill=fill, outline=edge, width=w)
    d.ellipse([v * s for v in (cx - r, top, cx + r, top + r * 2)], fill=fill, outline=edge, width=w)


def served(size):
    img, d, s = canvas(size)
    bust(d, s, 0.68, 0.10, 0.145, (0x9B, 0xDB, 0x8C, 255), (0x2E, 0x7A, 0x2A, 255))
    bust(d, s, 0.38, 0.20, 0.19, (0x3F, 0xB5, 0x3A, 255), (0x1B, 0x5E, 0x1A, 255))
    return done(img, size)


def ours(size):
    img, d, s = canvas(size)
    box = [v * s for v in (0.04, 0.04, 0.96, 0.96)]
    red, white, edge = (0xE0, 0x2B, 0x20, 255), (255, 255, 255, 255), (0x8A, 0x14, 0x0C, 255)
    d.ellipse(box, fill=white)
    for a in (22.5, 112.5, 202.5, 292.5):
        d.pieslice(box, a, a + 45, fill=red)
    w = max(1, round(s * 0.05))
    d.ellipse(box, outline=edge, width=w)
    hole = [v * s for v in (0.31, 0.31, 0.69, 0.69)]
    # the hole is see-through
    mask = Image.new("L", (s, s), 0)
    ImageDraw.Draw(mask).ellipse(hole, fill=255)
    img.paste((0, 0, 0, 0), (0, 0), mask)
    d.ellipse(hole, outline=edge, width=w)
    return done(img, size)


def forwarding(size):
    img, d, s = canvas(size)
    grey, red, edge = (0x7C, 0x8A, 0x99, 255), (0xC9, 0x3A, 0x1E, 255), (0x55, 0x1A, 0x0C, 255)
    w = max(1, round(s * (0.10 if size <= 16 else 0.08)))
    y = 0.60
    d.line([0.10 * s, y * s, 0.90 * s, y * s], fill=grey, width=w)
    for cx in (0.13, 0.87):
        d.ellipse([v * s for v in (cx - 0.13, y - 0.13, cx + 0.13, y + 0.13)], fill=grey)
    d.ellipse([v * s for v in (0.31, y - 0.19, 0.69, y + 0.19)], fill=red, outline=edge, width=max(1, round(s * 0.04)))
    # an arrow over the node: passed on
    ay = 0.20
    d.line([0.18 * s, ay * s, 0.72 * s, ay * s], fill=(0x2B, 0x7D, 0xD1, 255), width=w)
    d.polygon([(0.66 * s, 0.04 * s), (0.92 * s, ay * s), (0.66 * s, 0.36 * s)], fill=(0x2B, 0x7D, 0xD1, 255))
    return done(img, size)


def main():
    for name, render in (("BuddyServed", served), ("BuddyOurs", ours), ("Forwarding", forwarding)):
        out = ICONS / f"{name}.ico"
        write_ico(out, [render(size) for size in SIZES])
        report(ROOT, out)


if __name__ == "__main__":
    main()
