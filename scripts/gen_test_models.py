#!/usr/bin/env python3
"""
Generates test models for OpenRast.

usage: gen_test_models.py <out.obj> [<out.obj> ...]

The model is picked by the file name:
    torus.obj       ~2.3k triangles, quads with v/vt/vn and vertex colors
    cube.obj        8 vertices, negative indexes, v//vn, CRLF line endings
    knot_100k.obj   ~100k triangles, (2,3) torus knot, lots of self overlap
    knot_400k.obj   ~400k triangles, same knot but denser
    textured_torus.obj  torus with 3 materials: a png texture, an rle tga texture and a plain color,
                        writes textured_torus.mtl, checker.png and bricks.tga next to it
    checker_plane.obj   big plane with a repeating checker texture, shows what mip mapping is for
"""

import math
import os
import struct
import sys
import zlib


def torus(f, R=1.0, r=0.4, N=48, M=24):
    f.write("# test torus\no torus\n")
    for i in range(N):
        for j in range(M):
            u, v = 2 * math.pi * i / N, 2 * math.pi * j / M
            x = (R + r * math.cos(v)) * math.cos(u)
            y = r * math.sin(v)
            z = (R + r * math.cos(v)) * math.sin(u)
            f.write(f"v {x:.5f} {y:.5f} {z:.5f} 0.95 {0.55 + 0.4 * i / N:.2f} 0.25\n")
            f.write(f"vt {i / N:.4f} {j / M:.4f}\n")
            f.write(f"vn {math.cos(v) * math.cos(u):.4f} {math.sin(v):.4f} {math.cos(v) * math.sin(u):.4f}\n")
    for i in range(N):
        for j in range(M):
            a = i * M + j + 1
            b = ((i + 1) % N) * M + j + 1
            c = ((i + 1) % N) * M + (j + 1) % M + 1
            d = i * M + (j + 1) % M + 1
            f.write(f"f {a}/{a}/{a} {b}/{b}/{b} {c}/{c}/{c} {d}/{d}/{d}\n")


def cube(f):
    f.write("# cube\r\nmtllib cube.mtl\r\n")
    for x in (-1, 1):
        for y in (-1, 1):
            for z in (-1, 1):
                f.write(f"  v {x} {y} {z}\r\n")
    faces = [
        ((1, 2, 4, 3), (-1, 0, 0)),
        ((5, 7, 8, 6), (1, 0, 0)),
        ((1, 5, 6, 2), (0, -1, 0)),
        ((3, 4, 8, 7), (0, 1, 0)),
        ((1, 3, 7, 5), (0, 0, -1)),
        ((2, 6, 8, 4), (0, 0, 1)),
    ]
    for _, n in faces:
        f.write("vn {} {} {}\r\n".format(*n))
    # negative indexes count back from the end of what was read so far: 8 vertices, 6 normals
    for i, (face, _) in enumerate(faces):
        f.write("f " + " ".join(f"{k - 9}//{i - 6}" for k in face) + "  # quad\r\n")


def knot(f, N, M, p=2, q=3, r=0.35):
    def curve(t):
        return ((2 + math.cos(q * t)) * math.cos(p * t),
                (2 + math.cos(q * t)) * math.sin(p * t),
                math.sin(q * t))

    def normalize(v):
        length = math.sqrt(sum(x * x for x in v))
        return [x / length for x in v]

    def cross(a, b):
        return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]

    f.write(f"# ({p},{q}) torus knot\no knot\n")
    for i in range(N):
        t = 2 * math.pi * i / N
        P, Q = curve(t), curve(t + 1e-4)
        T = normalize([Q[k] - P[k] for k in range(3)])
        B = normalize(cross(T, P))
        Nn = cross(B, T)

        h = i / N
        color = [0.5 + 0.5 * math.cos(2 * math.pi * (h - k / 3)) for k in range(3)]

        for j in range(M):
            a = 2 * math.pi * j / M
            x, y, z = (P[k] + r * (math.cos(a) * Nn[k] + math.sin(a) * B[k]) for k in range(3))
            f.write(f"v {x:.5f} {y:.5f} {z:.5f} {color[0]:.3f} {color[1]:.3f} {color[2]:.3f}\n")

    for i in range(N):
        for j in range(M):
            a = i * M + j + 1
            b = ((i + 1) % N) * M + j + 1
            c = ((i + 1) % N) * M + (j + 1) % M + 1
            d = i * M + (j + 1) % M + 1
            # counter clockwise seen from outside the tube
            f.write(f"f {a} {d} {c} {b}\n")


# ---- textures, written without any image library ----

def write_png(path, width, height, pixel):
    """pixel(x, y) -> (r, g, b), 8 bit rgb, every row with filter type 1 (sub)"""
    raw = bytearray()
    for y in range(height):
        raw.append(1)
        prev = (0, 0, 0)
        for x in range(width):
            p = pixel(x, y)
            raw.extend((p[k] - prev[k]) & 255 for k in range(3))
            prev = p

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(bytes(raw), 9)))
        f.write(chunk(b"IEND", b""))


def write_tga_rle(path, width, height, pixel):
    """pixel(x, y) -> (r, g, b), run length encoded 24 bit, bottom row first like most tga files"""
    pixels = [bytes((pixel(x, y)[2], pixel(x, y)[1], pixel(x, y)[0])) for y in range(height - 1, -1, -1) for x in range(width)]
    out = bytearray(struct.pack("<BBBHHBHHHHBB", 0, 0, 10, 0, 0, 0, 0, 0, width, height, 24, 0))
    i = 0
    while i < len(pixels):
        run = 1
        while i + run < len(pixels) and run < 128 and pixels[i + run] == pixels[i]:
            run += 1
        if run > 1:
            out.append(0x80 | (run - 1))
            out += pixels[i]
        else:
            # raw packet up to the next repeat
            while i + run < len(pixels) and run < 128 and pixels[i + run] != pixels[i + run - 1]:
                run += 1
            if i + run < len(pixels) and run > 1 and pixels[i + run] == pixels[i + run - 1]:
                run -= 1
            out.append(run - 1)
            for p in pixels[i:i + run]:
                out += p
        i += run
    with open(path, "wb") as f:
        f.write(out)


def checker_pixel(x, y, size=256, squares=8):
    """light and dark squares, tinted across the image so you can see which way it is mapped, with grid lines"""
    cell = size // squares
    light = ((x // cell) + (y // cell)) % 2 == 0
    base = 235 if light else 70
    if x % cell == 0 or y % cell == 0:
        base = 25
    tint = (0.55 + 0.45 * x / size, 0.55 + 0.45 * (size - y) / size, 0.95)
    return tuple(int(base * t) for t in tint)


def brick_pixel(x, y):
    """128 x 64: 4 rows of bricks, every other row shifted by half a brick, grey mortar"""
    row = y // 16
    shifted = x + (16 if row % 2 else 0)
    if y % 16 < 2 or shifted % 32 < 2:
        return (150, 145, 140)
    noise = ((shifted // 32) * 37 + row * 59 + (x * 7 + y * 13) % 11) % 23
    return (160 + noise * 2, 60 + noise, 45 + noise // 2)


def textured_torus(f, R=1.0, r=0.4, N=64, M=32):
    directory = os.path.dirname(f.name)
    write_png(os.path.join(directory, "checker.png"), 256, 256, checker_pixel)
    write_tga_rle(os.path.join(directory, "bricks.tga"), 128, 64, brick_pixel)
    with open(os.path.join(directory, "textured_torus.mtl"), "w") as m:
        m.write("# made by gen_test_models.py\n")
        m.write("newmtl checker\nKd 1 1 1\nmap_Kd checker.png\n\n")
        m.write("newmtl bricks\nKd 1 0.9 0.85\nmap_Kd -s 1 1 1 bricks.tga\n\n")
        m.write("newmtl plain\nKd 0.2 0.45 0.9\n")

    f.write("# textured torus\nmtllib textured_torus.mtl\no torus\n")
    for i in range(N):
        for j in range(M):
            u, v = 2 * math.pi * i / N, 2 * math.pi * j / M
            x = (R + r * math.cos(v)) * math.cos(u)
            y = r * math.sin(v)
            z = (R + r * math.cos(v)) * math.sin(u)
            f.write(f"v {x:.5f} {y:.5f} {z:.5f}\n")
            f.write(f"vn {math.cos(v) * math.cos(u):.4f} {math.sin(v):.4f} {math.cos(v) * math.sin(u):.4f}\n")
    # one more row and column of uvs than vertices, so the seam goes from u = 1 back to u = 0 cleanly
    for i in range(N + 1):
        for j in range(M + 1):
            f.write(f"vt {6 * i / N:.5f} {2 * j / M:.5f}\n")

    current = None
    for i in range(N):
        for j in range(M):
            material = "checker" if i < N // 2 else ("bricks" if j < M // 2 else "plain")
            if material != current:
                f.write(f"usemtl {material}\n")
                current = material
            corners = [(i, j), (i + 1, j), (i + 1, j + 1), (i, j + 1)]
            refs = []
            for ci, cj in corners:
                vertex = (ci % N) * M + (cj % M) + 1
                uv = ci * (M + 1) + cj + 1
                refs.append(f"{vertex}/{uv}/{vertex}")
            f.write("f " + " ".join(refs) + "\n")


def checker_plane(f, size=20.0, repeats=12):
    directory = os.path.dirname(f.name)
    write_png(os.path.join(directory, "checker.png"), 256, 256, checker_pixel)
    with open(os.path.join(directory, "checker_plane.mtl"), "w") as m:
        m.write("newmtl floor\nKd 1 1 1\nmap_Kd checker.png\n")

    h = size / 2
    f.write("# checker plane\nmtllib checker_plane.mtl\nusemtl floor\n")
    f.write(f"v {-h} 0 {-h}\nv {h} 0 {-h}\nv {h} 0 {h}\nv {-h} 0 {h}\n")
    f.write(f"vt 0 0\nvt {repeats} 0\nvt {repeats} {repeats}\nvt 0 {repeats}\n")
    f.write("vn 0 1 0\n")
    f.write("f 1/1/1 4/4/1 3/3/1 2/2/1\n")


MODELS = {
    "torus.obj": torus,
    "cube.obj": cube,
    "knot_100k.obj": lambda f: knot(f, 800, 64),
    "knot_400k.obj": lambda f: knot(f, 1600, 128),
    "textured_torus.obj": textured_torus,
    "checker_plane.obj": checker_plane,
}


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip())
        return 1

    for path in sys.argv[1:]:
        name = os.path.basename(path)
        if name not in MODELS:
            print(f"[ERROR] unknown model {name}, known: {', '.join(MODELS)}")
            return 1

        os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
        # newline="" so the cube keeps its CRLF line endings
        with open(path, "w", newline="") as f:
            MODELS[name](f)
        print(f"[info] generated {path}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
