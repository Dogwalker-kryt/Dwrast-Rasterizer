/**
 * Tests for the parts that are easy to get subtly wrong: the fill rule, perspective correct
 * interpolation, clipping and the mesh build. Run with `make test`.
 */

#include "../src/rasterizer/simd/triangle_shaded_avx2.hpp"
#include "../src/render/camera.hpp"
#include "../src/render/mesh.hpp"
#include "../src/render/renderer.hpp"
#include "../src/render/shading.hpp"
#include "test_common.hpp"
#include <algorithm>
#include <cmath>
#include <memory>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

using openrast::simd::pixel_rect_t;
using openrast::simd::raster_triangle_t;

int g_checks = 0;
int g_failures = 0;

/**
 * @brief fills one flat triangle at depth 0, pixels it draws get counted in hits and the buffers cleared again
 */
static void fill_flat(buffers_t &buf, const float *x, const float *y, std::vector<int> &hits) {
    raster_triangle_t<0> tri{};
    for (int k = 0; k < 3; ++k) {
        tri.x[k] = openrast::simd::snap_to_subpixel(x[k]);
        tri.y[k] = openrast::simd::snap_to_subpixel(y[k]);
        tri.z[k] = 0.0f;
        tri.inv_w[k] = 1.0f;
    }

    const double area = openrast::simd::triangle_area_exact(tri.x[0], tri.y[0], tri.x[1], tri.y[1], tri.x[2], tri.y[2]);
    pixel_rect_t bounds;
    if (area == 0.0 || !openrast::simd::triangle_pixel_bounds(tri.x[0], tri.y[0], tri.x[1], tri.y[1], tri.x[2], tri.y[2], buf.rect(), &bounds)) return;

    const flat_shader_t shader{_mm256_set1_epi32(-1)};
    openrast::simd::fill_triangle_shaded(buf.fb, buf.db, tri, static_cast<float>(area), bounds, shader);

    // the fill never writes outside bounds, so only that part has to be counted and cleared
    for (int32_t py = bounds.min_y; py <= bounds.max_y; ++py) {
        for (int32_t px = bounds.min_x; px <= bounds.max_x; ++px) {
            const size_t i = static_cast<size_t>(py) * buf.fb->width + static_cast<size_t>(px);
            hits[i] += buf.fb->buffer[i] != 0;
            buf.fb->buffer[i] = 0;
            buf.db->buffer[i] = INFINITY;
        }
    }
}

/**
 * @brief rasterizes a jittered grid of triangles that covers more than the whole framebuffer,
 *        one triangle at a time, and checks that every pixel got hit by exactly one triangle
 * @param snap rounds every vertex to a multiple of snap pixels (0 = no rounding), with 0.5 lots of
 *        vertices and edges go exactly through pixel centers, which is where the top left rule matters
 */
static void test_watertight_grid(const char *name, const uint32_t W, const uint32_t H, const float snap, const uint32_t seed) {
    constexpr int CELLS = 9;
    const float CELL = static_cast<float>(std::max(W, H)) / (CELLS - 2);

    buffers_t buf(W, H);
    std::mt19937 rng(seed);
    // at most a fifth of a cell keeps every quad convex, so both diagonals split it into 2 triangles that don't overlap
    std::uniform_real_distribution<float> jitter(-0.2f * CELL, 0.2f * CELL);
    std::bernoulli_distribution coin(0.5);

    // grid points from -CELL to past the far edge, the border ones stay put so the grid covers everything
    float gx[CELLS + 1][CELLS + 1];
    float gy[CELLS + 1][CELLS + 1];
    for (int j = 0; j <= CELLS; ++j) {
        for (int i = 0; i <= CELLS; ++i) {
            const bool border = i == 0 || j == 0 || i == CELLS || j == CELLS;
            float x = -CELL + i * CELL + (border ? 0.0f : jitter(rng));
            float y = -CELL + j * CELL + (border ? 0.0f : jitter(rng));
            if (snap > 0.0f) {
                x = std::round(x / snap) * snap;
                y = std::round(y / snap) * snap;
            }
            gx[j][i] = x;
            gy[j][i] = y;
        }
    }

    std::vector<int> hits(W * H, 0);
    int triangles = 0;
    buf.clear();

    const auto add = [&](const int ja, const int ia, const int jb, const int ib, const int jc, const int ic) {
        float x[3] = {gx[ja][ia], gx[jb][ib], gx[jc][ic]};
        float y[3] = {gy[ja][ia], gy[jb][ib], gy[jc][ic]};
        // both windings have to work
        if (coin(rng)) {
            std::swap(x[1], x[2]);
            std::swap(y[1], y[2]);
        }

        fill_flat(buf, x, y, hits);
        ++triangles;
    };

    for (int j = 0; j < CELLS; ++j) {
        for (int i = 0; i < CELLS; ++i) {
            // split every cell along a random diagonal
            if (coin(rng)) {
                add(j, i, j, i + 1, j + 1, i + 1);
                add(j, i, j + 1, i + 1, j + 1, i);
            } else {
                add(j, i, j, i + 1, j + 1, i);
                add(j, i + 1, j + 1, i + 1, j + 1, i);
            }
        }
    }

    int holes = 0;
    int doubles = 0;
    for (const int h : hits) {
        holes += h == 0;
        doubles += h > 1;
    }

    CHECK(holes == 0 && doubles == 0, "%s: %d triangles, %d pixels never drawn, %d drawn more than once", name, triangles, holes, doubles);
}

/**
 * @brief many thin triangles around one vertex that sits exactly on a pixel center
 */
/**
 * @brief thin triangles around one shared vertex, the pixel under it has to be drawn exactly once
 * @param radius small fans take the float path, big ones the double path
 */
static void test_watertight_fan(const char *name, const float cx, const float cy, const float radius) {
    constexpr uint32_t W = 40;
    constexpr uint32_t H = 40;
    constexpr int SLICES = 37;

    buffers_t buf(W, H);
    buf.clear();
    std::vector<int> hits(W * H, 0);

    // the outer corners are snapped once, so neighbouring slices really share them
    float rim_x[SLICES];
    float rim_y[SLICES];
    for (int s = 0; s < SLICES; ++s) {
        const float a = 6.28318530718f * s / SLICES;
        rim_x[s] = openrast::simd::snap_to_subpixel(cx + radius * std::cos(a));
        rim_y[s] = openrast::simd::snap_to_subpixel(cy + radius * std::sin(a));
    }

    for (int s = 0; s < SLICES; ++s) {
        const int n = (s + 1) % SLICES;
        const float x[3] = {cx, rim_x[s], rim_x[n]};
        const float y[3] = {cy, rim_y[s], rim_y[n]};

        fill_flat(buf, x, y, hits);
    }

    // only pixels well inside the fan count, the rim is a polygon and not a circle
    int bad = 0;
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const float dx = x + 0.5f - cx;
            const float dy = y + 0.5f - cy;
            if (dx * dx + dy * dy < 0.9f * radius * radius) bad += hits[y * W + x] != 1;
        }
    }

    const int center = hits[static_cast<int>(cy) * W + static_cast<int>(cx)];
    CHECK(bad == 0, "%s: %d pixels not hit exactly once, the pixel under the shared vertex was hit %d times", name, bad, center);
}

/**
 * @brief hands the first varying through as raw float bits, so the test can read back the exact value
 */
struct passthrough_shader_t {
    __m256i shade(const __m256 *var) const { return _mm256_castps_si256(var[0]); }
};

/**
 * @brief a triangle with a different w at every corner, the varying has to follow the perspective
 */
static void test_perspective_interpolation() {
    constexpr uint32_t W = 64;
    constexpr uint32_t H = 64;
    buffers_t buf(W, H);
    buf.clear();

    const float x[3] = {2.0f, 60.0f, 5.0f};
    const float y[3] = {3.0f, 10.0f, 61.0f};
    const float w[3] = {1.0f, 4.0f, 9.0f};
    const float v[3] = {10.0f, -20.0f, 70.0f};

    raster_triangle_t<1> tri{};
    for (int k = 0; k < 3; ++k) {
        tri.x[k] = x[k];
        tri.y[k] = y[k];
        tri.z[k] = 0.5f;
        tri.inv_w[k] = 1.0f / w[k];
        tri.var[k][0] = v[k];
    }

    const double area = openrast::simd::triangle_area_exact(x[0], y[0], x[1], y[1], x[2], y[2]);
    pixel_rect_t bounds;
    openrast::simd::triangle_pixel_bounds(x[0], y[0], x[1], y[1], x[2], y[2], buf.rect(), &bounds);
    openrast::simd::fill_triangle_shaded(buf.fb, buf.db, tri, static_cast<float>(area), bounds, passthrough_shader_t{});

    int checked = 0;
    double worst = 0.0;
    for (uint32_t py = 0; py < H; ++py) {
        for (uint32_t px = 0; px < W; ++px) {
            if (buf.db->buffer[py * W + px] == INFINITY) continue;

            // reference in double: screen space barycentrics, then weighted by 1 / w
            const double sx = px + 0.5;
            const double sy = py + 0.5;
            const double d = (double(x[1]) - x[0]) * (double(y[2]) - y[0]) - (double(y[1]) - y[0]) * (double(x[2]) - x[0]);
            const double b1 = ((sx - x[0]) * (double(y[2]) - y[0]) - (sy - y[0]) * (double(x[2]) - x[0])) / d;
            const double b2 = ((double(x[1]) - x[0]) * (sy - y[0]) - (double(y[1]) - y[0]) * (sx - x[0])) / d;
            const double b0 = 1.0 - b1 - b2;
            const double expected = (b0 * v[0] / w[0] + b1 * v[1] / w[1] + b2 * v[2] / w[2]) / (b0 / w[0] + b1 / w[1] + b2 / w[2]);

            float got;
            std::memcpy(&got, &buf.fb->buffer[py * W + px], sizeof(got));
            worst = std::max(worst, std::fabs(got - expected));
            ++checked;
        }
    }

    CHECK(checked > 1000, "perspective: only %d pixels were drawn", checked);
    CHECK(worst < 1e-3, "perspective: worst error %g over %d pixels", worst, checked);
}

static vec3f_t sub3(const vec3f_t a, const vec3f_t b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }

/**
 * @return how many triangles are wound against their vertex normals
 */
static int count_misoriented(const mesh_t &mesh) {
    int bad = 0;
    for (size_t t = 0; t < mesh.triangle_count(); ++t) {
        const uint32_t *i = &mesh.indexes[t * 3];
        const vec3f_t n = vec3f_cross(sub3(mesh.positions[i[1]], mesh.positions[i[0]]), sub3(mesh.positions[i[2]], mesh.positions[i[0]]));
        const vec3f_t s = {
            mesh.normals[i[0]].x + mesh.normals[i[1]].x + mesh.normals[i[2]].x,
            mesh.normals[i[0]].y + mesh.normals[i[1]].y + mesh.normals[i[2]].y,
            mesh.normals[i[0]].z + mesh.normals[i[1]].z + mesh.normals[i[2]].z,
        };
        bad += vec3f_dot(n, s) <= 0.0f;
    }
    return bad;
}

static const char *CUBE_POSITIONS = "v -1 -1 -1\nv -1 -1 1\nv -1 1 -1\nv -1 1 1\nv 1 -1 -1\nv 1 -1 1\nv 1 1 -1\nv 1 1 1\n";

static mesh_t build_mesh_from_text(const std::string &text, const char *name) {
    obj_model model{};
    CHECK(load_obj_text(text.c_str(), &model), "%s: parse failed", name);

    mesh_t mesh;
    CHECK(mesh_build(&model, nullptr, 1.0471976f, &mesh), "%s: build failed", name);
    obj_free(&model);
    return mesh;
}

static int count_outward(const mesh_t &mesh) {
    int outward = 0;
    for (size_t v = 0; v < mesh.vertex_count(); ++v) outward += vec3f_dot(mesh.normals[v], mesh.positions[v]) > 0.0f;
    return outward;
}

/**
 * @brief no normals in the file and 2 of the 6 faces wound the wrong way round
 */
static void test_mesh_cube_mixed_winding() {
    const std::string text = std::string(CUBE_POSITIONS) +
        "f 1 2 4 3\nf 5 6 8 7\nf 1 5 6 2\nf 3 7 8 4\nf 1 3 7 5\nf 2 6 8 4\n";
    const mesh_t mesh = build_mesh_from_text(text, "mixed cube");

    CHECK(mesh.triangle_count() == 12, "mixed cube: %zu triangles", mesh.triangle_count());
    // 90 deg edges are sharper than the crease angle, every corner of every face needs its own normal
    CHECK(mesh.vertex_count() == 24, "mixed cube: %zu render vertices, expected 24", mesh.vertex_count());
    CHECK(mesh.reoriented_triangles == 4, "mixed cube: %zu triangles flipped, expected the 2 wrong quads", mesh.reoriented_triangles);
    CHECK(count_misoriented(mesh) == 0, "mixed cube: %d triangles wound against their normals", count_misoriented(mesh));
    CHECK(count_outward(mesh) == 24, "mixed cube: %d of 24 normals point out, the majority was outward", count_outward(mesh));
    CHECK(mesh.uniform_color, "mixed cube: should have one color");
}

/**
 * @brief consistently wound inside out, that is how the file wants it and has to stay that way
 */
static void test_mesh_cube_inside_out() {
    const std::string text = std::string(CUBE_POSITIONS) +
        "f 1 3 4 2\nf 5 6 8 7\nf 1 2 6 5\nf 3 7 8 4\nf 1 5 7 3\nf 2 4 8 6\n";
    const mesh_t mesh = build_mesh_from_text(text, "inside out cube");

    CHECK(mesh.reoriented_triangles == 0, "inside out cube: %zu triangles flipped, a consistent mesh must stay as it is", mesh.reoriented_triangles);
    CHECK(count_outward(mesh) == 0, "inside out cube: %d of 24 normals point out, expected all in", count_outward(mesh));
}

static void test_mesh_smooth_sphere() {
    // uv sphere with 24 x 12 segments and no normals, neighbouring faces are within the crease angle
    std::string text;
    constexpr int SEG = 24;
    constexpr int RINGS = 12;
    char line[128];
    for (int r = 1; r < RINGS; ++r) {
        for (int s = 0; s < SEG; ++s) {
            const float theta = 3.14159265f * r / RINGS;
            const float phi = 6.28318531f * s / SEG;
            snprintf(line, sizeof(line), "v %f %f %f\n", std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi));
            text += line;
        }
    }
    text += "v 0 1 0\nv 0 -1 0\n";
    const int top = (RINGS - 1) * SEG + 1;
    const int bottom = top + 1;
    for (int s = 0; s < SEG; ++s) {
        const int s1 = (s + 1) % SEG;
        snprintf(line, sizeof(line), "f %d %d %d\n", top, 1 + s1, 1 + s);
        text += line;
        for (int r = 0; r + 1 < RINGS - 1; ++r) {
            snprintf(line, sizeof(line), "f %d %d %d %d\n", 1 + r * SEG + s, 1 + r * SEG + s1, 1 + (r + 1) * SEG + s1, 1 + (r + 1) * SEG + s);
            text += line;
        }
        snprintf(line, sizeof(line), "f %d %d %d\n", bottom, 1 + (RINGS - 2) * SEG + s, 1 + (RINGS - 2) * SEG + s1);
        text += line;
    }

    obj_model model{};
    CHECK(load_obj_text(text.c_str(), &model), "sphere: parse failed");
    mesh_t mesh;
    CHECK(mesh_build(&model, nullptr, 1.0471976f, &mesh), "sphere: build failed");
    const size_t positions = model.vertex_count;
    obj_free(&model);

    CHECK(mesh.vertex_count() == positions, "sphere: %zu render vertices for %zu positions, smooth vertices should be shared", mesh.vertex_count(), positions);
    CHECK(count_misoriented(mesh) == 0, "sphere: %d triangles wound against their normals", count_misoriented(mesh));

    float worst = 0.0f;
    for (size_t v = 0; v < mesh.vertex_count(); ++v) {
        // on a unit sphere the smooth normal is close to the position
        worst = std::max(worst, 1.0f - vec3f_dot(mesh.normals[v], mesh.positions[v]));
    }
    CHECK(worst < 0.02f, "sphere: a smooth normal is off by 1 - cos = %f", worst);
}

/**
 * @brief a huge floor that reaches behind the camera, it has to be clipped at the near plane and the guard band
 */
static void test_clipping_floor() {
    constexpr uint32_t W = 320;
    constexpr uint32_t H = 200;
    buffers_t buf(W, H);
    buf.clear();

    mesh_t floor;
    floor.positions = {{-1000.0f, -1.0f, -1000.0f}, {1000.0f, -1.0f, -1000.0f}, {1000.0f, -1.0f, 1000.0f}, {-1000.0f, -1.0f, 1000.0f}};
    floor.normals = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
    floor.colors = {{1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}};
    floor.indexes = {0, 2, 1, 0, 3, 2};
    floor.face_normals = {{0, 1, 0}, {0, 1, 0}};
    floor.face_colors = {{1, 1, 1}, {1, 1, 1}};

    camera_t camera;
    camera.distance = 0.0f;
    camera.yaw = 0.3f;
    camera.pitch = 0.3f; // looking down, the horizon is above the middle of the screen

    const mat4f_t model = mat4f_identity();
    render_settings_t settings;
    renderer_t renderer(1);
    renderer.render_mesh(buf.fb, buf.db, &floor, &model, &camera, &settings, nullptr);

    // horizon: tan(pitch) / tan(fov / 2) above the center
    const float horizon_y = (1.0f - std::tan(0.3f) / std::tan(camera.fov_y * 0.5f)) * H * 0.5f;
    int sky_drawn = 0;
    int floor_missing = 0;
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const bool drawn = buf.fb->buffer[y * W + x] != 0;
            if (y + 3 < horizon_y) sky_drawn += drawn;
            if (y > horizon_y + 3) floor_missing += !drawn;
        }
    }

    CHECK(sky_drawn == 0, "clipping: %d pixels drawn above the horizon (y %.1f)", sky_drawn, horizon_y);
    CHECK(floor_missing == 0, "clipping: %d floor pixels missing below the horizon (y %.1f)", floor_missing, horizon_y);
}

/**
 * @brief obj text of a scene with everything the binning has to get right: thousands of triangles over several
 *        chunks, exact duplicates in other colors much later in the mesh (whoever is drawn first has to win the
 *        depth tie), a floor running behind the camera that needs clipping, and triangles spanning many tiles
 */
static std::string soup_obj_text(const uint32_t seed, const bool textured = false) {
    constexpr int TRIANGLES = 2500;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> center(-1.2f, 1.2f);
    std::uniform_real_distribution<float> offset(-0.25f, 0.25f);
    std::uniform_real_distribution<float> big_offset(-1.5f, 1.5f);
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);

    std::string text;
    char line[160];
    float corners[TRIANGLES][3][3];
    for (int t = 0; t < TRIANGLES; ++t) {
        const bool big = t % 97 == 0;
        const float c[3] = {center(rng), center(rng), center(rng)};
        for (int k = 0; k < 3; ++k) {
            for (int a = 0; a < 3; ++a) corners[t][k][a] = c[a] + (big ? big_offset(rng) : offset(rng));
        }
    }
    // the same positions twice, the second copy in other colors
    for (int copy = 0; copy < 2; ++copy) {
        for (int t = 0; t < TRIANGLES; ++t) {
            for (int k = 0; k < 3; ++k) {
                snprintf(line, sizeof(line), "v %f %f %f %f %f %f\n", corners[t][k][0], corners[t][k][1], corners[t][k][2], unit(rng), unit(rng), unit(rng));
                text += line;
            }
        }
    }

    // textured: uvs past 0 and 1 so they wrap, three materials taking turns
    std::uniform_real_distribution<float> uv(-2.0f, 3.0f);
    const char *materials[3] = {"checker", "gradient", "plain"};
    if (textured) {
        for (int i = 0; i < 6 * TRIANGLES; ++i) {
            snprintf(line, sizeof(line), "vt %f %f\n", uv(rng), uv(rng));
            text += line;
        }
    }
    for (int t = 0; t < 2 * TRIANGLES; ++t) {
        if (textured) {
            snprintf(line, sizeof(line), "usemtl %s\nf %d/%d %d/%d %d/%d\n", materials[t % 3], 3 * t + 1, 3 * t + 1, 3 * t + 2, 3 * t + 2, 3 * t + 3, 3 * t + 3);
        } else {
            snprintf(line, sizeof(line), "f %d %d %d\n", 3 * t + 1, 3 * t + 2, 3 * t + 3);
        }
        text += line;
    }

    // floor far past the camera in every direction
    const int base = 6 * TRIANGLES;
    text += "v -60 -1.4 -60 0.8 0.8 0.8\nv 60 -1.4 -60 0.8 0.8 0.8\nv 60 -1.4 60 0.8 0.8 0.8\nv -60 -1.4 60 0.8 0.8 0.8\n";
    if (textured) {
        text += "vt 0 0\nvt 80 0\nvt 80 80\nvt 0 80\nusemtl floor\n";
        snprintf(line, sizeof(line), "f %d/%d %d/%d %d/%d %d/%d\n", base + 1, base + 1, base + 4, base + 4, base + 3, base + 3, base + 2, base + 2);
    } else {
        snprintf(line, sizeof(line), "f %d %d %d %d\n", base + 1, base + 4, base + 3, base + 2);
    }
    text += line;
    return text;
}

/**
 * @brief the soup with its materials: two textures (one with odd sizes), a plain color and a repeating floor
 */
static mesh_t build_textured_soup(const std::string &text) {
    obj_model model{};
    CHECK(load_obj_text(text.c_str(), &model), "textured soup: parse failed");

    material_library_t library;
    library.materials.resize(model.material_name_count);
    for (size_t i = 0; i < model.material_name_count; ++i) {
        const std::string name = model.material_names[i];
        material_t &m = library.materials[i];
        if (name == "checker") {
            m.image = 0;
        } else if (name == "gradient") {
            m.image = 1;
            m.diffuse = {1.0f, 0.8f, 0.6f};
        } else if (name == "floor") {
            m.image = 0;
            m.uv_scale = {0.5f, 0.5f};
            m.uv_offset = {0.25f, 0.0f};
        } else {
            m.diffuse = {0.3f, 0.6f, 0.9f};
        }
    }

    image_t checker;
    checker.width = 16;
    checker.height = 16;
    for (uint32_t i = 0; i < 256; ++i) checker.pixels.push_back(((i / 16 + i % 16) / 2) % 2 ? 0xFFF0E0D0u : 0xFF203040u);
    image_t gradient;
    gradient.width = 37;
    gradient.height = 23;
    for (uint32_t i = 0; i < 37 * 23; ++i) gradient.pixels.push_back(0xFF000000u | (i % 37 * 7) << 16 | (i / 37 * 11) << 8 | (i * 13 & 0xFF));
    library.images = {checker, gradient};

    mesh_t mesh;
    CHECK(mesh_build(&model, &library, 1.0471976f, &mesh), "textured soup: build failed");
    obj_free(&model);
    return mesh;
}

/**
 * @brief every thread count has to give the bit for bit same color and depth as one thread
 */
/**
 * @brief renders mesh with every settings in a few sizes and views, single threaded and with several thread counts
 * @return how many threaded renders differ from the single threaded one
 */
static int compare_threads(const mesh_t &mesh, const char *name, const std::vector<render_settings_t> &settings_list, int *cases) {
    const mat4f_t model = mat4f_identity();
    const color_t background = 0xFF203040;
    // 1100 x 1000 is big enough for 64 px tiles, the others get 32 px ones
    const uint32_t sizes[][2] = {{333, 217}, {64, 64}, {1, 1}, {130, 7}, {1100, 1000}};
    const unsigned thread_counts[] = {3, 8, 0};

    struct view_t {
        float distance, yaw, pitch;
    };
    // outside, close up, and inside the soup with the floor behind the camera
    const view_t views[] = {{4.0f, 0.4f, 0.3f}, {1.6f, 2.0f, -0.2f}, {0.0f, 1.0f, 0.15f}};

    renderer_t single(1);
    std::vector<std::unique_ptr<renderer_t>> threaded;
    for (const unsigned n : thread_counts) threaded.push_back(std::make_unique<renderer_t>(n));

    int mismatched = 0;
    for (const auto &size : sizes) {
        buffers_t expected(size[0], size[1]);
        buffers_t actual(size[0], size[1]);
        const size_t pixels = static_cast<size_t>(size[0]) * size[1];

        for (const view_t &view : views) {
            camera_t camera;
            camera.distance = view.distance;
            camera.yaw = view.yaw;
            camera.pitch = view.pitch;

            for (const render_settings_t &settings : settings_list) {
                single.render_mesh(expected.fb, expected.db, &mesh, &model, &camera, &settings, &background);

                for (const auto &renderer : threaded) {
                    // garbage first, the clear has to reach every pixel
                    std::fill_n(actual.fb->buffer, pixels, 0xDEADBEEFu);
                    std::fill_n(actual.db->buffer, pixels, -1.0f);
                    renderer->render_mesh(actual.fb, actual.db, &mesh, &model, &camera, &settings, &background);

                    ++*cases;
                    const bool same = std::memcmp(expected.fb->buffer, actual.fb->buffer, pixels * sizeof(uint32_t)) == 0 &&
                                      std::memcmp(expected.db->buffer, actual.db->buffer, pixels * sizeof(float)) == 0;
                    if (!same && mismatched++ < 5) {
                        printf("    differs: %s, %ux%u, %u threads, view %d, %s, %s, cull %d\n", name, size[0], size[1], renderer->threads(),
                               static_cast<int>(&view - views), shade_mode_name(settings.shade), texture_filter_name(settings.filter),
                               settings.cull_backfaces);
                    }
                }
            }
        }
    }
    return mismatched;
}

static void test_threads_match_single() {
    const mesh_t mesh = build_mesh_from_text(soup_obj_text(7), "soup");
    CHECK(mesh.triangle_count() > 4000, "soup: only %zu triangles, needs several binning chunks", mesh.triangle_count());

    std::vector<render_settings_t> settings_list;
    for (int shade = 0; shade < SHADE_MODE_COUNT; ++shade) {
        for (const bool cull : {false, true}) {
            render_settings_t settings;
            settings.shade = static_cast<shade_mode_t>(shade);
            settings.cull_backfaces = cull;
            settings_list.push_back(settings);
        }
    }
    int cases = 0;
    const int mismatched = compare_threads(mesh, "soup", settings_list, &cases);
    CHECK(mismatched == 0, "threads: %d of %d renders differ from the single threaded one", mismatched, cases);

    // the soup has to actually show up, else the comparison proves nothing
    const mat4f_t model = mat4f_identity();
    const color_t background = 0xFF203040;
    renderer_t single(1);
    buffers_t buf(200, 150);
    camera_t camera;
    camera.distance = 4.0f;
    render_settings_t settings;
    single.render_mesh(buf.fb, buf.db, &mesh, &model, &camera, &settings, &background);
    int drawn = 0;
    for (size_t p = 0; p < 200 * 150; ++p) drawn += buf.fb->buffer[p] != background;
    CHECK(drawn > 200 * 150 / 4, "threads: only %d pixels of the soup drawn", drawn);
}

/**
 * @brief the textured policies through the bins: clipped triangles carry the most varyings (normal, uv, color),
 *        every filter, uniform and per vertex colors
 */
static void test_threads_match_single_textured() {
    const mesh_t mesh = build_textured_soup(soup_obj_text(8, true));
    CHECK(mesh.textured() && mesh.textures.size() == 3 && !mesh.uniform_color, "textured soup: isn't textured");

    std::vector<render_settings_t> settings_list;
    for (const shade_mode_t shade : {SHADE_FLAT, SHADE_SMOOTH}) {
        for (int filter = 0; filter < FILTER_COUNT; ++filter) {
            for (const bool cull : {false, true}) {
                render_settings_t settings;
                settings.shade = shade;
                settings.filter = static_cast<texture_filter_t>(filter);
                settings.cull_backfaces = cull;
                settings_list.push_back(settings);
            }
        }
    }
    int cases = 0;
    const int mismatched = compare_threads(mesh, "textured soup", settings_list, &cases);
    CHECK(mismatched == 0, "threads: %d of %d textured renders differ from the single threaded one", mismatched, cases);

    // a white mesh has uniform colors and takes the other policies
    mesh_t white = mesh;
    std::fill(white.colors.begin(), white.colors.end(), vec3f_t{1.0f, 1.0f, 1.0f});
    white.uniform_color = true;
    cases = 0;
    const int white_mismatched = compare_threads(white, "white textured soup", settings_list, &cases);
    CHECK(white_mismatched == 0, "threads: %d of %d uniform textured renders differ from the single threaded one", white_mismatched, cases);
}

/**
 * @brief inputs the fuzzer found undefined behavior with (the asan build has ubsan, which reports it)
 */
static void test_hostile_input() {
    // nan, -inf and inf colors: clamped like pack_rgb() does, nan becomes 0 instead of an undefined conversion
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const color_t color = rgb_to_color({nan, -INFINITY, INFINITY});
    CHECK(color == 0xFF0000FFu, "hostile: rgb_to_color(nan, -inf, inf) is %08x, expected ff0000ff", color);

    // face indexes at the ends of long: -LONG_MIN overflows, they have to be rejected like any index out of range
    const char *triangle = "v 0 0 0\nv 1 0 0\nv 0 1 0\n";
    for (const char *face : {"f -9223372036854775808 1 2\n", "f 9223372036854775807 1 2\n", "f 1 2 -99999999999999999999\n"}) {
        obj_model model{};
        const std::string text = std::string(triangle) + face;
        CHECK(!load_obj_text(text.c_str(), &model), "hostile: \"%.30s\" was accepted", face);
        obj_free(&model);
    }
    obj_model ok{};
    CHECK(load_obj_text((std::string(triangle) + "f -3 -2 -1\n").c_str(), &ok) && ok.face_count == 1, "hostile: negative indexes broke");
    obj_free(&ok);

    // the parser refuses nan and inf, but finite values near FLT_MAX overflow to inf in sums and give nan in the
    // model matrix, the normals and the colors: such a model draws something or nothing, but never crashes
    obj_model model{};
    const char *text =
        "v 0 0 0 3e38 0.5 1\nv 1 0 0 3e38 3e38 0\nv 0 1 0 -3e38 1 3e38\nv 3e38 3e38 0\nv -3e38 0 3e38\nv 0 0 -3e38\n"
        "f 1 2 3\nf 1 2 4\nf 1 4 5\nf 2 3 6\nf 4 5 6\n";
    CHECK(load_obj_text(text, &model), "hostile: the huge model did not parse");
    mesh_t mesh;
    CHECK(mesh_build(&model, nullptr, 1.0471976f, &mesh), "hostile: mesh_build failed");
    obj_free(&model);
    buffers_t buffers(64, 48);
    renderer_t renderer(2);
    const mat4f_t matrix = fit_model_matrix(&mesh);
    for (int shade = 0; shade < SHADE_MODE_COUNT; ++shade) {
        for (const float distance : {0.3f, 3.0f}) {
            camera_t camera;
            camera.distance = distance;
            render_settings_t settings;
            settings.shade = static_cast<shade_mode_t>(shade);
            const color_t clear = 0xFF000000u;
            renderer.render_mesh(buffers.fb, buffers.db, &mesh, &matrix, &camera, &settings, &clear);
        }
    }
}

int main() {
    printf("openrast tests\n");

    for (uint32_t seed = 1; seed <= 20; ++seed) {
        test_watertight_grid("small grid, random", 61, 47, 0.0f, seed);
        test_watertight_grid("small grid, half pixel corners", 61, 47, 0.5f, 100 + seed);
        test_watertight_grid("small grid, whole pixel corners", 61, 47, 1.0f, 200 + seed);
    }
    // ~200 px cells stay on the float path, ~290 px cells are past EXACT_FLOAT_EXTENT and take the double path
    for (uint32_t seed = 1; seed <= 4; ++seed) {
        test_watertight_grid("big grid, random", 1400, 900, 0.0f, 300 + seed);
        test_watertight_grid("big grid, half pixel corners", 1400, 900, 0.5f, 400 + seed);
        test_watertight_grid("huge grid, random", 2000, 1500, 0.0f, 500 + seed);
    }
    test_watertight_fan("small fan around a pixel center", 20.5f, 19.5f, 30.0f);
    test_watertight_fan("small fan around a pixel corner", 20.0f, 19.0f, 30.0f);
    // spokes this long have products far past 2^24 subpixel units, a float only rasterizer gets the center wrong
    test_watertight_fan("huge fan around a pixel center", 20.5f, 19.5f, 1000.0f);
    test_watertight_fan("huge fan around a pixel corner", 20.0f, 19.0f, 1000.0f);
    test_perspective_interpolation();
    test_mesh_cube_mixed_winding();
    test_mesh_cube_inside_out();
    test_mesh_smooth_sphere();
    test_clipping_floor();
    test_threads_match_single();
    test_threads_match_single_textured();
    test_hostile_input();
    run_image_tests();
    run_texture_tests();

    printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
