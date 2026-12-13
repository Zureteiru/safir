#!/usr/bin/env python3
"""Lays Safir's overlay framebuffer (cmd file "shot" -> sdmc:/switch/safir/shot.fb) over a
console screenshot (Capture button, album JPEG), so the PC sees what the screen showed.

    python tools/compose_shot.py shot.fb album.jpg out.png
    python tools/compose_shot.py shot.fb - out.png      (overlay only, on a grey 1280x720)

shot.fb: "SFB1", then u16 fb width, fb height, layer x, y, w, h (vi units, 1920x1080), then
block-linear RGBA4444 pixels, swizzled as libtesla's Renderer::getPixelOffset().
"""
import struct
import sys

import numpy as np
from PIL import Image


def read_fb(path):
    data = open(path, "rb").read()
    if data[:4] != b"SFB1":
        sys.exit("not a shot.fb file")
    fw, fh, lx, ly, lw, lh = struct.unpack_from("<6H", data, 4)
    px = np.frombuffer(data, dtype="<u2", offset=16, count=fw * fh)
    y, x = np.mgrid[0:fh, 0:fw]
    pos = ((y & 127) // 16) + (x // 32 * 8) + ((y // 16 // 8) * ((fw // 2) // 16 * 8))
    pos = pos * (16 * 16 * 4)
    pos += ((y % 16) // 8) * 512 + ((x % 32) // 16) * 256 + ((y % 8) // 2) * 64 + ((x % 16) // 8) * 32
    pos += (y % 2) * 16 + (x % 8) * 2
    v = px[pos // 2].astype(np.uint16)
    rgba = np.stack([(v >> s) & 0xF for s in (0, 4, 8, 12)], axis=-1).astype(np.uint8) * 17
    return Image.fromarray(rgba, "RGBA"), (lx, ly, lw, lh)


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    layer, (lx, ly, lw, lh) = read_fb(sys.argv[1])
    base = Image.new("RGBA", (1280, 720), (64, 64, 64, 255)) if sys.argv[2] == "-" else \
        Image.open(sys.argv[2]).convert("RGBA").resize((1280, 720))
    # vi units are 1920x1080; the screenshot is 1280x720.
    size = (max(1, lw * 2 // 3), max(1, lh * 2 // 3))
    if layer.size != size:
        layer = layer.resize(size, Image.NEAREST)
    base.alpha_composite(layer, (lx * 2 // 3, ly * 2 // 3))
    base.convert("RGB").save(sys.argv[3])
    print(f"layer {layer.size[0]}x{layer.size[1]} at {lx * 2 // 3},{ly * 2 // 3} -> {sys.argv[3]}")


if __name__ == "__main__":
    main()
