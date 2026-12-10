# DwRast

**A small CPU software rasterizer built from scratch in C++17.**

DwRast is an in-progress graphics project for experimenting with the fundamentals of rasterization: turning triangle geometry into pixels, storing those pixels in a framebuffer, and viewing or exporting the result. It renders Wavefront OBJ models with a perspective camera, clipping, a depth buffer and flat, smooth (per-pixel Blinn-Phong) or normal-visualizing shading on all CPU cores, with an interactive GTK4 viewer and binary PPM image output.

> **Status: work in progress.** This is an experimental learning project, not a complete 3D renderer or a stable graphics library. Interfaces and features may change.

## Current features

- Edge-function rasterization, 8 pixels at a time with AVX2/FMA
- **Watertight**: vertices are snapped to 1/16 pixel and edge functions are computed exactly (float for triangles up to 255 px, double above), together with the top-left fill rule. Triangles sharing an edge or vertex never leave a gap or draw a pixel twice.
- Perspective-correct interpolation of normals and vertex colors, depth buffer with NDC depth
- Clipping in clip space against the near plane and a guard band; triangles fully outside the view are rejected early
- Shading modes: flat (per face), smooth (per-pixel Blinn-Phong with interpolated normals) and normals (view-space normals as colors); two-sided lighting, optional back-face culling
- **Multithreaded**: the screen is split into 32 or 64 px tiles; threads first sort ranges of triangles into the tiles they touch, then draw whole tiles, heaviest first. The image is bit-for-bit the same as single-threaded.
- Mesh preparation: fan triangulation of polygons, smooth normals with a 60° crease angle when the file has none, consistent winding (inconsistently wound faces get flipped to match their neighbours), vertex deduplication
- Wavefront OBJ loading (`v`, `vt`, `vn`, `f` with `v`, `v/vt`, `v//vn`, `v/vt/vn` and negative indices), including OBJ vertex colors (`v x y z r g b`)
- Interactive GTK4 viewer: orbit, pan, zoom, switch shading and culling live
- Headless benchmark mode and PPM (P6) output
- Unit tests for watertightness, interpolation, mesh building, clipping and multithreaded determinism

## Current limitations

Texture coordinates are parsed but not used yet, materials (`mtllib`/`usemtl`) are ignored, and there is one fixed light. Only one model can be shown at a time. The build needs GTK4 and an AVX2/FMA CPU. The rasterizer is still being developed, so output and performance may change.

## Build requirements

- Linux (GTK4 is currently required by the build)
- CMake 3.20 or newer
- Ninja
- A C++17-capable compiler, such as GCC or Clang
- GTK4 development headers and `pkg-config`
- A CPU with AVX2 and FMA3 support

On Debian or Ubuntu, install the build dependencies with:

```sh
sudo apt install build-essential cmake ninja-build pkg-config libgtk-4-dev
```

## Build

```sh
git clone https://github.com/Dogwalker-kryt/cpu-rasterizer.git
cd cpu-rasterizer
make
```

The Makefile is a thin wrapper around CMake. You can also call CMake directly:

```sh
cmake -S . -B build -G Ninja
cmake --build build
```

Useful `make` targets:

| Target | Description |
| --- | --- |
| `make` | Configure (if needed) and build into `build/`. |
| `make clean` | Delete `build/` and `build-asan/`. |
| `make rebuild` | Clean, then build. |
| `make gtk` | Open the real-time preview of `MODEL` with the depth buffer. |
| `make bench` | Run the headless benchmark on `MODEL`. |
| `make test` | Build and run the unit tests (`build/dwrast_tests`). |
| `make models` | Generate the test models (torus, cube, 100k and 400k triangle knots) into `models/`. |
| `make asan` | Build with AddressSanitizer and UBSan into `build-asan/`. |

`make gtk` and `make bench` generate their test model if it doesn't exist yet. Variables: `MODEL` (default `models/knot_100k.obj`), `FRAMES` (default 200), `W`/`H` for the framebuffer size, and `ARGS` for extra flags:

```sh
make bench MODEL=models/knot_400k.obj W=1920 H=1080 FRAMES=100
make gtk MODEL=path/to/your.obj
```

The executable is `build/dwrast_rasterizer`.

The project is compiled with AVX2, FMA3, and `-march=native`; the resulting binary requires AVX2/FMA3 and is tuned for the machine used to build it. It may not run on older or different CPUs. For portable release binaries, add runtime CPU-feature dispatch or build for a documented CPU baseline in `CMakeLists.txt`.

## Run

Open the interactive viewer for a model (`make gtk` does the same with a generated test model):

```sh
./build/dwrast_rasterizer -gtk -obj model.obj
```

The model spins until you drag it. The window title shows the shading mode, culling, FPS, the rasterizer's own time per frame and the triangle count. Close the window, press `q` or press Ctrl+C in the terminal to quit; a summary is printed on exit.

| Input | Action |
| --- | --- |
| Left drag | Orbit around the model |
| Right or middle drag | Pan |
| Scroll | Zoom |
| `Space` | Start or stop spinning |
| `1` `2` `3` | Flat, smooth or normals shading |
| `m` | Next shading mode |
| `c` | Toggle back-face culling |
| `r` | Reset the camera |
| `q`, `Esc` | Quit |

Render a single frame to a PPM file without a window:

```sh
./build/dwrast_rasterizer -obj model.obj -w 1920 -h 1080 -shade flat -ppm model.ppm
```

Benchmark without a window. This renders N frames during one full camera turn and prints average, median, min, max and p99 frame times plus triangles per second:

```sh
./build/dwrast_rasterizer -obj model.obj -bench 200
./build/dwrast_rasterizer -obj model.obj -w 1920 -h 1080 -threads 1 -bench 100
```

Without `-obj` the built-in triangle demo is drawn instead.

### Command-line options

| Option | Alias | Description |
| --- | --- | --- |
| `-obj <path>` | — | Load and render a Wavefront .obj model instead of the demo. |
| `-gtk` | — | Open the interactive window. |
| `-ppm <path>` | — | Write the rendered framebuffer to a PPM file (after the window closes, with `-gtk`). |
| `-width <pixels>` | `-w <pixels>` | Framebuffer width (default 1000). |
| `-height <pixels>` | `-h <pixels>` | Framebuffer height (default 500). |
| `-shade <mode>` | — | `flat`, `smooth` or `normals` (default `smooth`). |
| `-cull` | — | Skip triangles facing away. Faster, but only correct for closed models. |
| `-threads <n>` | — | Render threads, 0 = one per CPU core (default 0). |
| `-bench <frames>` | — | Render the given number of frames headlessly while the camera turns once, then print frame-time statistics. |
| `-depth` | `-z` | Depth buffer for the demo triangles; models always use one. |
| `-help` | — | Print the options and window controls. |

The GTK window requires a graphical session. PPM output can be generated without opening a window. The output is a binary P6 pixmap and can be opened or converted with standard image utilities.

### Performance

Average frame times of `make bench` on an AMD Ryzen AI 9 HX 370 (12 cores, 24 threads), smooth shading, including clearing the buffers:

| Model | Size | 1 thread | 12 threads |
| --- | --- | --- | --- |
| knot, 102k triangles | 1000 × 500 | 3.9 ms | 0.9 ms |
| knot, 410k triangles | 1000 × 500 | 10.2 ms | 2.1 ms |
| knot, 410k triangles | 1920 × 1080 | 16.3 ms | 4.0 ms |

## Tests

```sh
make test
```

The tests check, among other things, that randomly jittered triangle grids and fans around a shared vertex cover every pixel exactly once (on both the float and the double path), that interpolation is perspective-correct, that mesh building fixes mixed winding and keeps inside-out meshes inside out, that a floor reaching behind the camera is clipped correctly, and that every thread count renders bit-for-bit the same color and depth as one thread.

## Project layout

```text
scripts/
└── gen_test_models.py              # Generates the test OBJ models
tests/
└── test_main.cpp                   # Unit tests (make test)
src/
├── application.hpp                 # Application state, model loading, frame rendering, benchmark
├── main.cpp                        # CLI parsing and application startup
├── gtkui/                          # GTK4 window, input handling and real-time loop
├── obj_parser/                     # Wavefront OBJ loader
├── render/
│   ├── mesh.*                      # OBJ -> render mesh: triangulation, normals, winding, dedupe
│   ├── camera.hpp                  # Orbit camera, view and projection matrices
│   ├── shading.hpp                 # Light and the per-pixel shaders
│   ├── renderer.*                  # Vertex stage, clipping, tile binning and drawing
│   └── thread_pool.*               # Persistent worker threads
└── rasterizer/
    ├── Framebuffer/                # Framebuffer, depth buffer and PPM writing
    ├── simd/                       # AVX2 triangle fill (exact edge functions, depth, varyings)
    ├── boundingbox/                # Triangle bounds
    ├── math/                       # Small math helpers and 4x4 matrices
    ├── vector/                     # Vector and triangle types/utilities
    └── dwrast_rasterizer.hpp       # Line and demo triangle rasterization
```

## Development direction

Possible next steps: texture mapping with perspective-correct UVs, MTL materials, several lights, loading more than one model, and runtime CPU-feature dispatch for portable binaries. These are ideas for future work, not features available in the current build.

## Contributing

Bug reports, focused fixes, and small feature contributions are welcome. Please open an issue to discuss larger changes before submitting a pull request. Include build steps and a concise description of how a rendering change was tested.

## License

It's licensed under the GPL-3.0 licence

## Project links

- [Source repository](https://github.com/Dogwalker-kryt/dwrast-rasterizer)
- [Report a bug or request a feature](https://github.com/Dogwalker-kryt/dwrast-rasterizer/issues)
