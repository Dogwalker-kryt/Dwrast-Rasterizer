# Changelog

Each version's section is also the text of its GitHub release.

## Unreleased

### Added

- PNG output: `-png <path>` writes the frame as a PNG, `png_write()` and `png_encode()` do it in the library. The
  encoder and its deflate are written from scratch; on rendered frames the files are about as small as with libpng and
  zlib's default level, and a 1080p frame takes about 100 ms
- `p` in the viewer saves a screenshot, `openrast-<date>-<time>.png` in the working directory
- `examples/render_obj` writes a PNG, or a PPM when the file name ends in `.ppm`
- Anisotropic texture filtering, `-filter anisotropic` or `t` in the viewer: up to 16 trilinear samples along the
  long axis of a pixel's footprint, so textures seen at a grazing angle stay sharp where trilinear blurs them

### Fixed

- `-ppm` said it wrote the file when it couldn't (a full disk, for example); it now reports the error, and writes a
  row at a time instead of a byte at a time
- Running out of memory (a huge `-w` and `-h`, a huge model) ends with a message instead of a crash

## 0.1.0 - 2026-12-18

The first release.

**Download** `openrast-0.1.0-linux-x86_64.zip` below, unpack it and run `./openrast -gtk -obj models/knot_100k.obj`.
It needs an x86-64 CPU with AVX2 and FMA (most from Intel since 2013 and from AMD since 2015), glibc 2.38 or newer and
GTK 4: Ubuntu 24.04 or newer, Debian 13, Fedora 39 or newer, Arch. `README.txt` in the zip has the controls; on
anything older, build from source with `make`.

### What OpenRast does

- Watertight edge-function rasterization, 8 pixels at a time with AVX2 and FMA: vertices snapped to 1/16 pixel, exact
  edge functions and the top-left fill rule, so neighbouring triangles never leave a gap or draw a pixel twice
- 4× MSAA, perspective-correct interpolation, clipping against the near plane and a guard band, a depth buffer
- Flat, smooth (per-pixel Blinn-Phong) and normals shading, up to 4 colored directional lights, shadow maps with
  percentage-closer filtering
- Wavefront OBJ and MTL with textures (mipmaps; nearest, bilinear or trilinear filtering) and normal or bump maps
- PNG, JPEG (baseline and progressive), TGA and PNM decoders written from scratch
- Multithreaded tile rendering whose image is the same bit for bit as with one thread
- A GTK 4 viewer, a benchmark mode and PPM output
- A library with one header, `openrast.hpp`, and everything in namespace `openrast`: CMake (`add_subdirectory()`,
  `FetchContent`, `find_package()`) or pkg-config
- Faster than Mesa's llvmpipe in 33 of 34 measured configurations, up to 7.9×:
  [bench/RESULTS.md](https://github.com/Dogwalker-kryt/OpenRast/blob/main/bench/RESULTS.md)

Until December 2026 the project was called DwRast.
