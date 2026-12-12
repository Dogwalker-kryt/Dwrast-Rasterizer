# Handoff notes

State on 2026-12-12, written by the Claude session that did the texture and JPEG work, for whoever continues.
Delete this file once it is no longer useful.

## Done

- `93acaaf` textures: MTL materials, own PNG/TGA/PNM decoders, mipmapped nearest/bilinear/trilinear sampling.
  841 test checks pass, also under ASan/UBSan and TSan.
- The commit after it: JPEG decoder in `src/image/jpeg.cpp` (Huffman baseline, extended and progressive;
  gray, YCbCr, RGB, CMYK, YCCK; any whole-number subsampling; restart markers).

## How the JPEG decoder was checked (not yet in the repo tests)

Compared against the system libjpeg-turbo 2.1.5 (what Pillow uses), all in a scratch directory:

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

## Still to do for JPEG

1. Repo fixtures: extend `scripts/gen_image_fixtures.py` to compile `scripts/jpeg_fixture_tool.c`
   (`cc jpeg_fixture_tool.c -ljpeg`, needs libjpeg-turbo headers), encode a set of small JPEGs with it
   (the variants above, ~23x19 px, plus a 100x75 progressive one), decode them with the same tool for the
   `.argb` reference (4 components: rgb = k - muldiv255(255 - c, k), Pillow's formula), tolerance 0.
2. Add a few JPEG names to `test_corrupt_files` in `tests/test_image.cpp`, and byte-patched failure
   tests (SOF9 arithmetic, SOF3 lossless, 12-bit precision, 2 components, fractional subsampling,
   height 0, over-subscribed Huffman table, more than 10 blocks per MCU).
3. Run `make asan` and the tests under it; README test paragraph and fixture count.
4. Optional: speed. A 12 MP baseline file takes ~190 ms (libjpeg-turbo with SIMD ~50 ms). Candidates:
   AVX2 IDCT in 32-bit lanes, combined run/size/value Huffman lookup for AC codes.

## Other open items

- Nobody has tried the GTK viewer with a textured model yet (`make gtk MODEL=models/textured_torus.obj`,
  `t` cycles the texture filter, the title shows it).
