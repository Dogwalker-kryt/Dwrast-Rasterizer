# Handoff notes

State on 2026-12-12, written by the Claude session that did the texture and JPEG work, for whoever continues.
Delete this file once it is no longer useful.

## Done

- `93acaaf` textures: MTL materials, own PNG/TGA/PNM decoders, mipmapped nearest/bilinear/trilinear sampling.
  841 test checks pass, also under ASan/UBSan and TSan.
- The commit after it: JPEG decoder in `src/image/jpeg.cpp` (Huffman baseline, extended and progressive;
  gray, YCbCr, RGB, CMYK, YCCK; any whole-number subsampling; restart markers).

## How the JPEG decoder was checked

Compared against the system libjpeg-turbo 2.1.5 (what Pillow uses), in a scratch directory:

- 576 files written by Pillow and ImageMagick (quality, subsampling 4:4:4/4:2:2/4:2:0/4:4:0/4:1:1/3x1/1x4,
  progressive, restart intervals, 16-bit quantization tables, gray, CMYK, YCCK, RGB): all bit-identical.
- 1900 random files from libjpeg's own encoder via `scripts/jpeg_fixture_tool.c` (random sampling
  factors, scan scripts, multi-scan sequential, restarts, markers, component ids): all bit-identical.
- 2600 files with corrupted scan data and damaged restart markers: DCT coefficients identical to
  libjpeg's (`jpeg_read_coefficients`) in every case. Pixels differ only where libjpeg-turbo's AVX2 IDCT
  overflows on garbage coefficients, or where libjpeg block-smooths an incomplete progressive image.

Deliberate differences from libjpeg: no block smoothing for progressive files that never send some
coefficients; data cut off by the end of the file inside a scan is an error (Pillow also refuses);
every 4-component file is treated as inverted (Adobe) CMYK, like Pillow, Chromium and Firefox.

Now also in the repo tests:

- 29 `jpeg_*.jpg` fixtures from `scripts/gen_image_fixtures.py` (it compiles `jpeg_fixture_tool.c`, needs
  `libjpeg-turbo8-dev`), reference pixels from libjpeg-turbo, tolerance 0. All 97 fixtures pass.
- Six JPEGs in `test_corrupt_files`, and `test_jpeg_rejects` with byte-patched files (SOF9, SOF3, SOF5,
  12 bit, 2 components, height/width 0, fractional subsampling, sampling factor 5, 14 blocks per MCU,
  over-subscribed Huffman table, bad table class, no SOI, cut off before the scan).
- 994 checks pass, also under `make asan` (ASan/UBSan).

## Still to do for JPEG

- Optional: speed. A 12 MP baseline file takes ~190 ms (libjpeg-turbo with SIMD ~50 ms). Candidates:
  AVX2 IDCT in 32-bit lanes, combined run/size/value Huffman lookup for AC codes.

## Other open items

- Nobody has tried the GTK viewer with a textured model yet (`make gtk MODEL=models/textured_torus.obj`,
  `t` cycles the texture filter, the title shows it).
