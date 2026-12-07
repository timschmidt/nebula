#!/usr/bin/env python3
"""Overscan calibration pattern for a WxH XRGB8888 framebuffer.

  overscan-pattern.py [W H] > pattern.raw     then: cat pattern.raw > /dev/fb0

Each label's outer edge sits exactly N pixels from its screen edge ("L24" starts
24 px from the left, "B12" ends 12 px above the bottom).  The first label on a
side that is fully visible gives that side's overscan margin.  Draw it with the
overscan inset off (meson_drm.overscan=1,1,1,1).
"""
import sys

FONT = {  # 5x7
    "0": ["01110", "10001", "10011", "10101", "11001", "10001", "01110"],
    "1": ["00100", "01100", "00100", "00100", "00100", "00100", "01110"],
    "2": ["01110", "10001", "00001", "00010", "00100", "01000", "11111"],
    "3": ["11110", "00001", "00001", "01110", "00001", "00001", "11110"],
    "4": ["00010", "00110", "01010", "10010", "11111", "00010", "00010"],
    "5": ["11111", "10000", "11110", "00001", "00001", "10001", "01110"],
    "6": ["00110", "01000", "10000", "11110", "10001", "10001", "01110"],
    "7": ["11111", "00001", "00010", "00100", "01000", "01000", "01000"],
    "8": ["01110", "10001", "10001", "01110", "10001", "10001", "01110"],
    "9": ["01110", "10001", "10001", "01111", "00001", "00010", "01100"],
    "L": ["10000"] * 6 + ["11111"],
    "R": ["11110", "10001", "10001", "11110", "10100", "10010", "10001"],
    "T": ["11111"] + ["00100"] * 6,
    "B": ["11110", "10001", "10001", "11110", "10001", "10001", "11110"],
}
S = 2                       # scale: glyphs are 10x14 px
GW, GH = 5 * S, 7 * S


def text_size(t):
    return len(t) * (GW + S) - S, GH


def main():
    w, h = (int(sys.argv[1]), int(sys.argv[2])) if len(sys.argv) > 2 else (1280, 720)
    fb = bytearray(w * h * 4)

    def px(x, y, c):
        if 0 <= x < w and 0 <= y < h:
            fb[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes(c)

    def text(t, x, y, c=(255, 255, 255, 0)):
        for i, ch in enumerate(t):
            for r, row in enumerate(FONT[ch]):
                for col, bit in enumerate(row):
                    if bit == "1":
                        for dy in range(S):
                            for dx in range(S):
                                px(x + i * (GW + S) + col * S + dx, y + r * S + dy, c)

    yellow = (0, 255, 255, 0)  # BGRX
    for x in range(w):
        px(x, 0, yellow); px(x, h - 1, yellow)
    for y in range(h):
        px(0, y, yellow); px(w - 1, y, yellow)
    for k, n in enumerate(range(10, 42, 2)):            # left and right
        y = 150 + k * 26
        text(f"L{n}", n, y)
        tw, _ = text_size(f"R{n}")
        text(f"R{n}", w - n - tw, y)
    for k, n in enumerate(range(6, 32, 2)):             # top and bottom
        x = 200 + k * 62
        text(f"T{n}", x, n)
        text(f"B{n}", x, h - n - GH)
    sys.stdout.buffer.write(fb)


if __name__ == "__main__":
    main()
