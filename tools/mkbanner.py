#!/usr/bin/env python3
"""Make a 3DO BannerScreen file from a 320x240 picture.

    mkbanner.py banner.png BannerScreen
    mkbanner.py --raw banner.png banner.img     (pixels only, no header)
    mkbanner.py --black BannerScreen            (an all-black screen)

Layout (as the devkit's sample BannerScreen): a 24-byte header
(01 "APPSCRN" 00, the pixel data size as a 24-bit big-endian number,
height and width as 16-bit big-endian numbers, 16 bits per pixel, zeros),
then 320x240 big-endian 0RRRRRGGGGGBBBBB pixels in the 3DO frame-buffer
order: line pairs, each 32-bit word holding a pixel of the even row and
the one below it.
"""
import sys
from PIL import Image

W, H = 320, 240
args = sys.argv[1:]
raw = '--raw' in args
black = '--black' in args
args = [a for a in args if not a.startswith('--')]
if black:
    src, dst = None, args[0]
    im = Image.new('RGB', (W, H))
else:
    src, dst = args[0], args[1]
    im = Image.open(src).convert('RGB')
if im.size != (W, H):
    sys.exit('%s is %dx%d, need %dx%d' % (src, im.size[0], im.size[1], W, H))
p = im.load()
size = W * H * 2
out = bytearray(b'\x01APPSCRN\x00' + size.to_bytes(3, 'big') + H.to_bytes(2, 'big') +
                W.to_bytes(2, 'big') + b'\x10' + bytes(7))
assert len(out) == 24
for y in range(0, H, 2):
    for x in range(W):
        for yy in (y, y + 1):
            r, g, b = p[x, yy]
            v = ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)
            out += v.to_bytes(2, 'big')
open(dst, 'wb').write(out[24:] if raw else out)
