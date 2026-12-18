#!/usr/bin/env python3
"""
Writes the starting inputs of the fuzzers from the test data, in the formats the targets expect:

  seeds/image/  one byte for the decoder (0 png, 1 jpeg, 2 tga, 3 pnm), then the file
  seeds/model/  a flag byte, the obj text, a NUL byte, the mtl text

usage: python3 tests/fuzz/make_seeds.py <out_dir>
"""

import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "..", "data")
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "seeds")

DECODER = {".png": 0, ".jpg": 1, ".tga": 2, ".ppm": 3, ".pgm": 3}

SMALL_MODELS = [
    b"v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n",
    b"mtllib m.mtl\nv 0 0 0 1 0 0\nv 1 0 0 0 1 0\nv 0 1 0 0 0 1\nv 1 1 1\nvt 0 0\nvt 1 0\nvt 0 1\nvn 0 0 1\n"
    b"usemtl a\nf 1/1/1 2/2/1 3/3/1 4/1/1\nusemtl b\nf -1 -2 -3\nf 1//1 3//1 4//1\n",
    b"v 0 0 3e38\nv 1 -3e38 0\nv 3e38 1 0\nv 0 0 -0.001\nf 1 2 3 4\nf 4 3 2\n",
]
SMALL_MTL = (b"newmtl a\nKd 1 0 0\nmap_Kd -s 2 2 1 -o 0.5 0 0 x.png\nbump -bm 2.5 h.png\n"
             b"newmtl b\nKd 0.2 1 1\nnorm n.png\n")


def main():
    os.makedirs(os.path.join(OUT, "image"), exist_ok=True)
    os.makedirs(os.path.join(OUT, "model"), exist_ok=True)

    images = 0
    for path in sorted(glob.glob(os.path.join(DATA, "**", "*"), recursive=True)):
        decoder = DECODER.get(os.path.splitext(path)[1].lower())
        if decoder is None:
            continue
        with open(path, "rb") as f:
            data = f.read()
        with open(os.path.join(OUT, "image", "%03d" % images), "wb") as f:
            f.write(bytes([decoder]) + data)
        images += 1

    models = 0
    mtl = b"\n".join(open(p, "rb").read() for p in sorted(glob.glob(os.path.join(DATA, "**", "*.mtl"), recursive=True)))
    inputs = [(open(p, "rb").read(), mtl) for p in sorted(glob.glob(os.path.join(DATA, "**", "*.obj"), recursive=True))]
    inputs += [(m, SMALL_MTL) for m in SMALL_MODELS]
    for obj, mtl_text in inputs:
        for flags in (0x00, 0x23, 0x5A, 0x81, 0xFF, 0x16, 0x87):  # 0x5A, 0x16 and 0x87 with shadows
            with open(os.path.join(OUT, "model", "%03d" % models), "wb") as f:
                f.write(bytes([flags]) + obj + b"\0" + mtl_text)
            models += 1

    print("wrote %d image and %d model seeds to %s" % (images, models, os.path.normpath(OUT)))


if __name__ == "__main__":
    main()
