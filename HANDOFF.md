# Handoff notes

State on 2026-12-16. Everything listed here is done, nothing is open. Delete this file once it is no longer
useful; the notes below are also in the git history.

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

## JPEG speed (done)

A 12 MP photo, one core, best of several runs on a shared 4 vCPU Xeon VM (times vary a lot there):

| file                         | before  | now     | libjpeg-turbo 2.1.5 |
|------------------------------|---------|---------|---------------------|
| baseline 4:2:0, quality 90   | ~140 ms | ~70 ms  | ~53 ms              |
| progressive 4:2:0            | ~230 ms | ~150 ms | ~145 ms             |
| baseline 4:4:4, quality 95   | ~280 ms | ~150 ms | ~125 ms             |

- Inverse DCT in 32-bit AVX2 lanes, 8 columns then 8 rows at a time. It is exact: every intermediate value
  is a linear combination of the inputs with coefficients up to 27431 (`scripts/idct_bound.py`), so a block
  whose sums of absolute inputs stay below the limits can't overflow. Blocks above them (only broken data
  makes those) take the old 64-bit transform. Blocks with only a DC coefficient are filled directly.
- Huffman: the bit reader loads 8 bytes at once when none of them is FF, and AC codes whose extra bits fit in
  10 bits together with the code come out of one table lookup with run and value.
- Upsampling (h2v1, h2v2 fancy) with SSE and YCbCr to ARGB with AVX2, the same integer math as jdcolor.c.
- About 14 ms of the 70 are page faults when the 48 MB of output pixels are first written; libjpeg-turbo pays
  them as well. Zero-initializing them in `pixels.resize()` costs only 2 to 4 ms of that.

Checked (scratch harness, not in the repo): 3000 random libjpeg files and 39,000 corrupted variants decode
exactly like the previous decoder, also under ASan/UBSan; the 3000 originals match libjpeg-turbo pixel for
pixel; 30 million random IDCT blocks, from tiny to extreme values and right at the limits, match the 64-bit
transform. The 64-bit fallback ran on about 2400 blocks of the corrupted files.

## GTK viewer with a textured model (done)

Tried under Xvfb: `models/textured_torus.obj` shows the brick and checker textures the right way round, `t`
cycles nearest, bilinear and trilinear and the window title shows the filter. Nearest aliases visibly on
the far side of the torus, trilinear doesn't.
