/**
 * Tests for textures and materials: the pixel derivatives the fill loop gives textured shaders, mip levels,
 * the samplers and level selection, mtl and usemtl parsing, loading materials from disk, the mesh build with
 * materials and which way up a texture ends up on screen.
 */

#include "../src/render/material.hpp"
#include "../src/render/mesh.hpp"
#include "../src/render/renderer.hpp"
#include "../src/render/texture_sample.hpp"
#include "test_common.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using openrast::simd::pixel_rect_t;
using openrast::simd::raster_triangle_t;

namespace {

constexpr float CREASE = 1.0471976f;

float lane(const __m256 v, const int i) {
    alignas(32) float out[8];
    _mm256_store_ps(out, v);
    return out[i];
}

uint32_t channel(const uint32_t texel, const int c) { return (texel >> (c * 8)) & 0xFF; }

bool contains(const std::vector<std::string> &lines, const char *part) {
    for (const std::string &line : lines) {
        if (line.find(part) != std::string::npos) return true;
    }
    return false;
}

image_t random_image(const uint32_t w, const uint32_t h, const uint32_t seed) {
    std::mt19937 rng(seed);
    image_t image;
    image.width = w;
    image.height = h;
    image.pixels.resize(static_cast<size_t>(w) * h);
    for (uint32_t &p : image.pixels) p = rng();
    return image;
}

// ---- derivatives ----

/**
 * @brief writes one float per pixel: a varying or its derivative along x or y.
 *        varying 0 is a decoy, the derivatives are asked for 1 and 2
 */
struct derivative_probe_t {
    static constexpr int VARYINGS = 3;
    static constexpr int DERIVATIVE_FIRST = 1;
    static constexpr int DERIVATIVES = 2;
    int varying; // 0 or 1, counted from DERIVATIVE_FIRST
    int what;    // 0 the value, 1 d/dx, 2 d/dy

    __m256i shade(const __m256 *var, const __m256 *ddx, const __m256 *ddy) const {
        const __m256 out = what == 0 ? var[DERIVATIVE_FIRST + varying] : (what == 1 ? ddx[varying] : ddy[varying]);
        return _mm256_castps_si256(out);
    }
};

/**
 * @brief perspective correct value at screen position (sx, sy) in double: screen space barycentrics weighted by 1 / w
 */
double reference_varying(const float *x, const float *y, const float *w, const float *v, const double sx, const double sy) {
    const double d = (double(x[1]) - x[0]) * (double(y[2]) - y[0]) - (double(y[1]) - y[0]) * (double(x[2]) - x[0]);
    const double b1 = ((sx - x[0]) * (double(y[2]) - y[0]) - (sy - y[0]) * (double(x[2]) - x[0])) / d;
    const double b2 = ((double(x[1]) - x[0]) * (sy - y[0]) - (double(y[1]) - y[0]) * (sx - x[0])) / d;
    const double b0 = 1.0 - b1 - b2;
    return (b0 * v[0] / w[0] + b1 * v[1] / w[1] + b2 * v[2] / w[2]) / (b0 / w[0] + b1 / w[1] + b2 / w[2]);
}

/**
 * @brief the analytic derivatives of the fill loop against central differences of the exact interpolation
 */
void test_derivatives(const char *name, const uint32_t W, const uint32_t H, const float (&px)[3], const float (&py)[3], const float (&w)[3]) {
    buffers_t buf(W, H);
    const float u[3] = {0.1f, 2.5f, -1.0f};
    const float v[3] = {7.0f, 3.0f, 11.0f};

    float x[3], y[3];
    raster_triangle_t<derivative_probe_t::VARYINGS> tri{};
    for (int k = 0; k < 3; ++k) {
        x[k] = openrast::simd::snap_to_subpixel(px[k]);
        y[k] = openrast::simd::snap_to_subpixel(py[k]);
        tri.x[k] = x[k];
        tri.y[k] = y[k];
        tri.z[k] = 0.5f;
        tri.inv_w[k] = 1.0f / w[k];
        tri.var[k][0] = 1000.0f * static_cast<float>(k + 1); // changes fast, taking its derivative by mistake shows
        tri.var[k][1] = u[k];
        tri.var[k][2] = v[k];
    }

    const double area = openrast::simd::triangle_area_exact(x[0], y[0], x[1], y[1], x[2], y[2]);
    pixel_rect_t bounds;
    openrast::simd::triangle_pixel_bounds(x[0], y[0], x[1], y[1], x[2], y[2], buf.rect(), &bounds);

    const char *what_names[3] = {"value", "d/dx", "d/dy"};
    const double h = 1e-3;
    for (int varying = 0; varying < 2; ++varying) {
        const float *values = varying == 0 ? u : v;
        for (int what = 0; what < 3; ++what) {
            buf.clear();
            openrast::simd::fill_triangle_shaded(buf.fb, buf.db, tri, static_cast<float>(area), bounds, derivative_probe_t{varying, what});

            int checked = 0;
            double worst = 0.0;
            double largest = 0.0;
            for (uint32_t row = 0; row < H; ++row) {
                for (uint32_t col = 0; col < W; ++col) {
                    if (buf.db->buffer[row * W + col] == INFINITY) continue;
                    const double sx = col + 0.5;
                    const double sy = row + 0.5;
                    double expected = reference_varying(x, y, w, values, sx, sy);
                    if (what == 1) {
                        expected = (reference_varying(x, y, w, values, sx + h, sy) - reference_varying(x, y, w, values, sx - h, sy)) / (2.0 * h);
                    } else if (what == 2) {
                        expected = (reference_varying(x, y, w, values, sx, sy + h) - reference_varying(x, y, w, values, sx, sy - h)) / (2.0 * h);
                    }

                    float got;
                    std::memcpy(&got, &buf.fb->buffer[row * W + col], sizeof(got));
                    worst = std::max(worst, std::fabs(got - expected));
                    largest = std::max(largest, std::fabs(expected));
                    ++checked;
                }
            }

            CHECK(checked > 1000, "%s: only %d pixels drawn", name, checked);
            CHECK(largest > 1e-3, "%s: %s of varying %d is 0 everywhere, the test proves nothing", name, what_names[what], varying);
            CHECK(worst <= 1e-5 * largest, "%s: %s of varying %d off by %g, largest value %g", name, what_names[what], varying, worst, largest);
        }
    }
}

// ---- level selection ----

void test_fast_log2() {
    float worst_power = 0.0f;
    for (int e = -120; e <= 120; ++e) {
        worst_power = std::max(worst_power, std::fabs(lane(fast_log2(_mm256_set1_ps(std::ldexp(1.0f, e))), 0) - static_cast<float>(e)));
    }
    CHECK(worst_power == 0.0f, "fast_log2: off by %g for a power of two", worst_power);

    double worst = 0.0;
    for (int i = 0; i < 300000; ++i) {
        const float x = std::ldexp(1.0f + static_cast<float>(i) / 300000.0f, i % 61 - 30);
        worst = std::max(worst, std::fabs(lane(fast_log2(_mm256_set1_ps(x)), 0) - std::log2(static_cast<double>(x))));
    }
    CHECK(worst < 0.001, "fast_log2: off by up to %g", worst);
}

void test_lod() {
    texture_t t;
    t.width = 256;
    t.height = 128;

    struct lod_case_t {
        float dudx, dvdx, dudy, dvdy;
        double expected;
    };
    const lod_case_t cases[8] = {
        {1.0f / 256, 0.0f, 0.0f, 1.0f / 128, 0.0},        // one texel per pixel
        {4.0f / 256, 0.0f, 0.0f, 1.0f / 128, 2.0},        // 4 texels per pixel along x
        {1.0f / 256, 0.0f, 0.0f, 8.0f / 128, 3.0},        // the axis with more texels counts
        {3.0f / 256, 4.0f / 128, 0.0f, 0.0f, std::log2(5.0)}, // 3 and 4 texels diagonally are 5
        {-2.0f / 256, 0.0f, 0.0f, -2.0f / 128, 1.0},      // the direction doesn't matter
        {0.5f / 256, 0.0f, 0.0f, 0.25f / 128, -1.0},      // magnified
        {0.0f, 1.0f / 128, 1.0f / 256, 0.0f, 0.0},        // texture turned by 90 degrees
        {0.0f, 0.0f, 0.0f, 0.0f, -1000.0},                // no change at all, far below level 0
    };

    alignas(32) float dudx[8], dvdx[8], dudy[8], dvdy[8];
    for (int i = 0; i < 8; ++i) {
        dudx[i] = cases[i].dudx;
        dvdx[i] = cases[i].dvdx;
        dudy[i] = cases[i].dudy;
        dvdy[i] = cases[i].dvdy;
    }
    const __m256 lod = texture_lod(t, _mm256_load_ps(dudx), _mm256_load_ps(dvdx), _mm256_load_ps(dudy), _mm256_load_ps(dvdy));
    for (int i = 0; i < 7; ++i) {
        CHECK(std::fabs(lane(lod, i) - cases[i].expected) < 0.001, "lod: case %d is %g, expected %g", i, lane(lod, i), cases[i].expected);
    }
    CHECK(lane(lod, 7) < -50.0f, "lod: no change gives %g", lane(lod, 7));
}

// ---- mip levels ----

/**
 * @brief texel (x, y) of a level made from src, the area weighted average of what it covers, in double
 */
double reference_box(const uint32_t *src, const uint32_t sw, const uint32_t sh, const uint32_t dw, const uint32_t dh,
                     const uint32_t x, const uint32_t y, const int c) {
    const double x0 = static_cast<double>(x) * sw / dw;
    const double x1 = static_cast<double>(x + 1) * sw / dw;
    const double y0 = static_cast<double>(y) * sh / dh;
    const double y1 = static_cast<double>(y + 1) * sh / dh;
    double sum = 0.0;
    double area = 0.0;
    for (uint32_t j = static_cast<uint32_t>(y0); j < std::ceil(y1); ++j) {
        for (uint32_t i = static_cast<uint32_t>(x0); i < std::ceil(x1); ++i) {
            const double weight = (std::min(x1, i + 1.0) - std::max(x0, static_cast<double>(i))) *
                                  (std::min(y1, j + 1.0) - std::max(y0, static_cast<double>(j)));
            sum += weight * channel(src[static_cast<size_t>(j) * sw + i], c);
            area += weight;
        }
    }
    return sum / area;
}

void test_mip_levels() {
    struct size_case_t {
        uint32_t w, h;
        int levels;
    };
    const size_case_t sizes[] = {{1, 1, 1}, {2, 1, 2}, {5, 3, 3}, {8, 4, 4}, {37, 23, 6}, {3, 1, 2}, {1, 7, 3}, {64, 2, 7}, {6, 10, 4}};

    for (const size_case_t &size : sizes) {
        const image_t image = random_image(size.w, size.h, size.w * 1000 + size.h);
        const texture_t t = texture_build(image);

        CHECK(t.levels == size.levels, "mips %ux%u: %d levels, expected %d", size.w, size.h, t.levels, size.levels);
        CHECK(t.width == size.w && t.height == size.h, "mips %ux%u: size %ux%u", size.w, size.h, t.width, t.height);
        CHECK(std::equal(image.pixels.begin(), image.pixels.end(), t.texels.begin()), "mips %ux%u: level 0 isn't the image", size.w, size.h);

        size_t offset = 0;
        int wrong = 0;
        for (int level = 0; level < t.levels; ++level) {
            const uint32_t lw = level == 0 ? size.w : std::max(1, t.level_width[level - 1] / 2);
            const uint32_t lh = level == 0 ? size.h : std::max(1, t.level_height[level - 1] / 2);
            CHECK(t.level_width[level] == static_cast<int32_t>(lw) && t.level_height[level] == static_cast<int32_t>(lh) &&
                      t.level_offset[level] == static_cast<int32_t>(offset),
                  "mips %ux%u: level %d is %dx%d at %d, expected %ux%u at %zu", size.w, size.h, level, t.level_width[level],
                  t.level_height[level], t.level_offset[level], lw, lh, offset);
            offset += static_cast<size_t>(lw) * lh;
            if (level == 0) continue;

            // every level from the one before it
            const uint32_t *src = &t.texels[static_cast<size_t>(t.level_offset[level - 1])];
            const uint32_t *dst = &t.texels[static_cast<size_t>(t.level_offset[level])];
            const uint32_t sw = static_cast<uint32_t>(t.level_width[level - 1]);
            const uint32_t sh = static_cast<uint32_t>(t.level_height[level - 1]);
            for (uint32_t y = 0; y < lh; ++y) {
                for (uint32_t x = 0; x < lw; ++x) {
                    for (int c = 0; c < 4; ++c) {
                        const double expected = reference_box(src, sw, sh, lw, lh, x, y, c);
                        const double got = channel(dst[static_cast<size_t>(y) * lw + x], c);
                        // rounding can go either way when the exact value is right at .5
                        const bool tie = std::fabs(expected - std::floor(expected) - 0.5) < 1e-4;
                        wrong += tie ? std::fabs(got - expected) > 0.5001 : got != std::floor(expected + 0.5);
                    }
                }
            }
        }
        CHECK(offset == t.texels.size(), "mips %ux%u: %zu texels, the levels need %zu", size.w, size.h, t.texels.size(), offset);
        CHECK(wrong == 0, "mips %ux%u: %d channels differ from the area average", size.w, size.h, wrong);
    }

    // white last column: the old 2 x 2 average dropped it
    image_t edge;
    edge.width = 5;
    edge.height = 1;
    edge.pixels = {0, 0, 0, 0, 0xFFFFFFFFu};
    const texture_t t = texture_build(edge);
    CHECK(t.texels[6] == 0x66666666u, "mips: texel covering the white column is %08x, expected 66666666", t.texels[6]);

    const texture_t white = texture_white();
    CHECK(white.levels == 1 && white.width == 1 && white.texels.size() == 1 && white.texels[0] == 0xFFFFFFFFu, "mips: white texture is wrong");
    const texture_t empty = texture_build(image_t{});
    CHECK(empty.levels == 1 && empty.texels.size() == 1, "mips: an empty image has to give a usable texture");

    image_t wide;
    wide.width = 16384;
    wide.height = 1;
    wide.pixels.assign(16384, 0xFF102030u);
    const texture_t big = texture_build(wide);
    CHECK(big.levels == 15 && big.level_width[14] == 1 && big.texels.back() == 0xFF102030u,
          "mips: 16384 x 1 has %d levels, last texel %08x", big.levels, big.texels.back());
}

// ---- samplers ----

/**
 * @brief bilinear filtering of one channel as the sampler should do it, in double
 */
double reference_bilinear(const texture_t &t, const int level, const double u, const double v, const int c) {
    const int w = t.level_width[level];
    const int h = t.level_height[level];
    const uint32_t *texels = &t.texels[static_cast<size_t>(t.level_offset[level])];
    const double x = u * w - 0.5;
    const double y = v * h - 0.5;
    const double x_floor = std::floor(x);
    const double y_floor = std::floor(y);
    const int x0 = static_cast<int>(x_floor);
    const int y0 = static_cast<int>(y_floor);
    const double fx = x - x_floor;
    const double fy = y - y_floor;

    const auto at = [&](int i, int j) {
        i = ((i % w) + w) % w;
        j = ((j % h) + h) % h;
        return static_cast<double>(channel(texels[static_cast<size_t>(j) * w + i], c));
    };
    const double top = at(x0, y0) * (1.0 - fx) + at(x0 + 1, y0) * fx;
    const double bottom = at(x0, y0 + 1) * (1.0 - fx) + at(x0 + 1, y0 + 1) * fx;
    return top * (1.0 - fy) + bottom * fy;
}

double texel_channel(const texel8_t &t, const int lane_index, const int c) {
    return lane(c == 2 ? t.r : (c == 1 ? t.g : t.b), lane_index);
}

void test_wrap() {
    alignas(32) const float in[8] = {0.25f, 1.0f, -0.25f, -1e-9f, 7.5f, NAN, INFINITY, -INFINITY};
    const float expected[8] = {0.25f, 0.0f, 0.75f, 1.0f, 0.5f, 0.0f, 0.0f, 0.0f};
    const __m256 out = texture_wrap(_mm256_load_ps(in));
    for (int i = 0; i < 8; ++i) {
        CHECK(lane(out, i) == expected[i], "wrap: %g gives %g, expected %g", in[i], lane(out, i), expected[i]);
    }
}

void test_samplers() {
    const texture_t t = texture_build(random_image(37, 23, 99));
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> coord(-3.0f, 4.0f);
    std::uniform_real_distribution<float> lod_dist(-1.0f, static_cast<float>(t.levels) + 0.5f);

    // the edges and texel centers of level 0 show up on purpose
    const float special[] = {0.0f, 1.0f, -1e-9f, 0.5f / 37.0f, 1.0f - 0.5f / 37.0f, 0.5f / 23.0f, 18.0f / 37.0f, -0.0f};

    int nearest_wrong = 0;
    double worst_bilinear = 0.0;
    double worst_trilinear = 0.0;
    for (int round = 0; round < 3000; ++round) {
        alignas(32) float us[8], vs[8], lods[8];
        alignas(32) int32_t levels[8];
        for (int i = 0; i < 8; ++i) {
            us[i] = round % 3 == 0 ? special[(i + round / 3) % 8] : coord(rng);
            vs[i] = round % 5 == 0 ? special[(i * 3 + round / 5) % 8] : coord(rng);
            levels[i] = static_cast<int32_t>(rng() % static_cast<uint32_t>(t.levels));
            lods[i] = lod_dist(rng);
        }
        const __m256 u = texture_wrap(_mm256_load_ps(us));
        const __m256 v = texture_wrap(_mm256_load_ps(vs));

        const texel8_t nearest = texture_sample_nearest(t, u, v);
        const texel8_t bilinear = texture_sample_bilinear(t, u, v, _mm256_load_si256(reinterpret_cast<const __m256i *>(levels)));
        const texel8_t trilinear = texture_sample_trilinear(t, u, v, _mm256_load_ps(lods));

        for (int i = 0; i < 8; ++i) {
            const float uw = lane(u, i);
            const float vw = lane(v, i);
            // same float products as the sampler, the texel borders are exact there
            const int x = std::min(static_cast<int>(uw * 37.0f), 36);
            const int y = std::min(static_cast<int>(vw * 23.0f), 22);
            const uint32_t texel = t.texels[static_cast<size_t>(y) * 37 + x];

            const float lod = std::min(std::max(lods[i], 0.0f), static_cast<float>(t.levels - 1));
            const int level0 = static_cast<int>(lod);
            const int level1 = std::min(level0 + 1, t.levels - 1);
            const double fraction = lod - level0;

            for (int c = 0; c < 3; ++c) {
                nearest_wrong += texel_channel(nearest, i, c) != channel(texel, c);
                worst_bilinear = std::max(worst_bilinear, std::fabs(texel_channel(bilinear, i, c) - reference_bilinear(t, levels[i], uw, vw, c)));

                const double near = reference_bilinear(t, level0, uw, vw, c);
                const double far = reference_bilinear(t, level1, uw, vw, c);
                worst_trilinear = std::max(worst_trilinear, std::fabs(texel_channel(trilinear, i, c) - (near + (far - near) * fraction)));
            }
        }
    }
    CHECK(nearest_wrong == 0, "nearest: %d channels wrong", nearest_wrong);
    CHECK(worst_bilinear < 0.01, "bilinear: off by %g", worst_bilinear);
    CHECK(worst_trilinear < 0.01, "trilinear: off by %g", worst_trilinear);
}

/**
 * @brief trilinear filtering of one channel in double, the lod clamped like the sampler does it
 */
double reference_trilinear(const texture_t &t, double lod, const double u, const double v, const int c) {
    lod = std::min(std::max(lod, 0.0), static_cast<double>(t.levels - 1));
    const int level0 = static_cast<int>(lod);
    const int level1 = std::min(level0 + 1, t.levels - 1);
    const double near = reference_bilinear(t, level0, u, v, c);
    return near + (reference_bilinear(t, level1, u, v, c) - near) * (lod - level0);
}

/**
 * @brief anisotropic filtering: how many samples, from which level and along which axis, for footprints of known
 *        shape; the samples against trilinear ones in double; one sample is exactly trilinear; and derivatives that
 *        are 0, nan or infinite get one sample and a color that makes sense
 */
void test_anisotropic() {
    const texture_t t = texture_build(random_image(64, 64, 7));
    std::mt19937 rng(5);
    std::uniform_real_distribution<double> angle_dist(0.0, 6.283185307179586);
    std::uniform_real_distribution<float> coord(-2.0f, 3.0f);
    // long axis / short axis, away from whole numbers so that rounding errors can't change the count
    const double ratios[] = {1.3, 1.9, 3.3, 3.9, 7.2, 7.8, 15.4, 40.0};

    int wrong_counts = 0;
    int wrong_axes = 0;
    double worst_lod = 0.0;
    double worst_color = 0.0;
    for (int round = 0; round < 400; ++round) {
        alignas(32) float us[8], vs[8], dudx[8], dvdx[8], dudy[8], dvdy[8];
        int expected_count[8];
        double expected_lod[8];
        bool x_is_major[8];
        for (int i = 0; i < 8; ++i) {
            const double ratio = ratios[(round + i) % 8];
            const double length = std::ldexp(0.75, static_cast<int>(rng() % 7)); // the long axis, 0.75 to 48 texels
            const double angle = angle_dist(rng);
            // the long axis at angle, the short one across it, as steps of u and v of the 64 x 64 texture
            const float long_u = static_cast<float>(length * std::cos(angle) / 64.0);
            const float long_v = static_cast<float>(length * std::sin(angle) / 64.0);
            const float short_u = static_cast<float>(-length / ratio * std::sin(angle) / 64.0);
            const float short_v = static_cast<float>(length / ratio * std::cos(angle) / 64.0);
            x_is_major[i] = rng() % 2 == 0;
            dudx[i] = x_is_major[i] ? long_u : short_u;
            dvdx[i] = x_is_major[i] ? long_v : short_v;
            dudy[i] = x_is_major[i] ? short_u : long_u;
            dvdy[i] = x_is_major[i] ? short_v : long_v;
            expected_count[i] = std::min(static_cast<int>(std::ceil(ratio)), TEXTURE_MAX_ANISOTROPY);
            expected_lod[i] = std::log2(std::max(length / expected_count[i], length / ratio));
            us[i] = coord(rng);
            vs[i] = coord(rng);
        }
        const __m256 u = texture_wrap(_mm256_load_ps(us));
        const __m256 v = texture_wrap(_mm256_load_ps(vs));
        const anisotropy8_t a = texture_anisotropy(t, _mm256_load_ps(dudx), _mm256_load_ps(dvdx), _mm256_load_ps(dudy), _mm256_load_ps(dvdy));
        const texel8_t s = texture_sample_anisotropic(t, u, v, _mm256_load_ps(dudx), _mm256_load_ps(dvdx), _mm256_load_ps(dudy), _mm256_load_ps(dvdy));

        for (int i = 0; i < 8; ++i) {
            const int count = static_cast<int>(lane(a.count, i));
            wrong_counts += count != expected_count[i];
            wrong_axes += lane(a.axis_u, i) != (x_is_major[i] ? dudx[i] : dudy[i]) || lane(a.axis_v, i) != (x_is_major[i] ? dvdx[i] : dvdy[i]);
            worst_lod = std::max(worst_lod, std::fabs(lane(a.lod, i) - expected_lod[i]));
            // the samples it should have taken with that count, level and axis, in double
            for (int c = 0; c < 3; ++c) {
                double sum = 0.0;
                for (int k = 0; k < count; ++k) {
                    const double offset = (k + 0.5) / count - 0.5;
                    double su = lane(u, i) + offset * lane(a.axis_u, i);
                    double sv = lane(v, i) + offset * lane(a.axis_v, i);
                    su -= std::floor(su);
                    sv -= std::floor(sv);
                    sum += reference_trilinear(t, lane(a.lod, i), su, sv, c);
                }
                worst_color = std::max(worst_color, std::fabs(texel_channel(s, i, c) - sum / count));
            }
        }
    }
    CHECK(wrong_counts == 0, "anisotropic: %d footprints got the wrong number of samples", wrong_counts);
    CHECK(wrong_axes == 0, "anisotropic: %d footprints got the wrong axis", wrong_axes);
    CHECK(worst_lod < 0.002, "anisotropic: lod off by %g", worst_lod);
    CHECK(worst_color < 0.02, "anisotropic: samples off by %g", worst_color);

    // a round footprint, both axes the same length: one sample, bit for bit what trilinear gives
    int different = 0;
    for (int round = 0; round < 200; ++round) {
        alignas(32) float us[8], vs[8], steps[8];
        for (int i = 0; i < 8; ++i) {
            steps[i] = std::ldexp(1.0f + static_cast<float>(rng() % 1000) / 1000.0f, static_cast<int>(rng() % 10) - 10);
            us[i] = coord(rng);
            vs[i] = coord(rng);
        }
        const __m256 u = texture_wrap(_mm256_load_ps(us));
        const __m256 v = texture_wrap(_mm256_load_ps(vs));
        const __m256 step = _mm256_load_ps(steps);
        const __m256 zero = _mm256_setzero_ps();
        const texel8_t aniso = texture_sample_anisotropic(t, u, v, step, zero, zero, step);
        const texel8_t tri = texture_sample_trilinear(t, u, v, texture_lod(t, step, zero, zero, step));
        for (int i = 0; i < 8; ++i) {
            for (int c = 0; c < 3; ++c) different += texel_channel(aniso, i, c) != texel_channel(tri, i, c);
        }
    }
    CHECK(different == 0, "anisotropic: %d channels of round footprints differ from trilinear", different);

    // nothing, nan, infinite, too big to square, too small to square: one sample. only u changing: a line, as many
    // samples as there can be
    alignas(32) const float odd_dudx[8] = {0.0f, NAN, INFINITY, -INFINITY, 1e30f, -1e-30f, 0.0f, 3.0f};
    alignas(32) const float odd_dvdy[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, NAN, 0.0f};
    const __m256 zero = _mm256_setzero_ps();
    const __m256 u = _mm256_set1_ps(0.3f);
    const __m256 v = _mm256_set1_ps(0.7f);
    const anisotropy8_t a = texture_anisotropy(t, _mm256_load_ps(odd_dudx), zero, zero, _mm256_load_ps(odd_dvdy));
    const texel8_t s = texture_sample_anisotropic(t, u, v, _mm256_load_ps(odd_dudx), zero, zero, _mm256_load_ps(odd_dvdy));
    for (int i = 0; i < 8; ++i) {
        const float expected = i == 7 ? static_cast<float>(TEXTURE_MAX_ANISOTROPY) : 1.0f;
        CHECK(lane(a.count, i) == expected, "anisotropic: du/dx %g, dv/dy %g gives %g samples, expected %g", odd_dudx[i], odd_dvdy[i],
              lane(a.count, i), expected);
        for (int c = 0; c < 3; ++c) {
            const double value = texel_channel(s, i, c);
            CHECK(value >= 0.0 && value <= 255.0, "anisotropic: du/dx %g, dv/dy %g gives channel %d = %g", odd_dudx[i], odd_dvdy[i], c, value);
        }
    }
}

/**
 * @brief every level a different gray, so the result tells which levels got used and how much of each.
 *        10 levels, the ones past 7 come from the second half of the level tables
 */
void test_level_lookup() {
    image_t image;
    image.width = 512;
    image.height = 2;
    image.pixels.assign(1024, 0);
    texture_t t = texture_build(image);
    CHECK(t.levels == 10, "level lookup: %d levels", t.levels);
    for (int level = 0; level < t.levels; ++level) {
        const uint32_t gray = 20u * static_cast<uint32_t>(level);
        const size_t count = static_cast<size_t>(t.level_width[level]) * t.level_height[level];
        std::fill_n(t.texels.begin() + t.level_offset[level], count, 0xFF000000u | gray << 16 | gray << 8 | gray);
    }

    alignas(32) const float lods[8] = {0.0f, 1.5f, 7.25f, 8.0f, 8.5f, 9.0f, 30.0f, NAN};
    const float expected[8] = {0.0f, 30.0f, 145.0f, 160.0f, 170.0f, 180.0f, 180.0f, 0.0f};
    const texel8_t s = texture_sample_trilinear(t, _mm256_set1_ps(0.3f), _mm256_set1_ps(0.6f), _mm256_load_ps(lods));
    for (int i = 0; i < 8; ++i) {
        CHECK(std::fabs(lane(s.r, i) - expected[i]) < 1e-3f && lane(s.r, i) == lane(s.g, i) && lane(s.g, i) == lane(s.b, i),
              "level lookup: lod %g gives %g, expected %g", lods[i], lane(s.r, i), expected[i]);
    }

    for (int first = 0; first < t.levels; first += 8) {
        alignas(32) int32_t levels[8];
        for (int i = 0; i < 8; ++i) levels[i] = std::min(first + i, t.levels - 1);
        const texel8_t b = texture_sample_bilinear(t, _mm256_set1_ps(0.9f), _mm256_set1_ps(0.1f), _mm256_load_si256(reinterpret_cast<const __m256i *>(levels)));
        for (int i = 0; i < 8; ++i) {
            CHECK(lane(b.g, i) == 20.0f * static_cast<float>(levels[i]), "level lookup: bilinear on level %d gives %g", levels[i], lane(b.g, i));
        }
    }
}

// ---- mtl and obj ----

void test_mtl_parse() {
    const std::vector<mtl_material_t> m = mtl_parse(
        "Kd 0 0 0\n" // before any newmtl, ignored
        "# materials\n"
        "newmtl  Red Paint  \n"
        "Ka 1 1 1\n"
        "Kd 0.8 0.1 0.05\n"
        "map_Kd -s 2 3 1 -o 0.5 -0.25 -clamp on -bm 0.2 textures\\Red Wood.png\n"
        "\n"
        "newmtl plain\r\n"
        "Kd 0.5 0.5 0.5 # gray\r\n"
        "map_Ka other.png\n"
        "newmtl empty\n"
        "Kd 1 2\n"
        "map_Kd\n");

    CHECK(m.size() == 3, "mtl: %zu materials", m.size());
    if (m.size() != 3) return;
    CHECK(m[0].name == "Red Paint", "mtl: name '%s'", m[0].name.c_str());
    CHECK(m[0].diffuse.x == 0.8f && m[0].diffuse.y == 0.1f && m[0].diffuse.z == 0.05f, "mtl: Kd %g %g %g", m[0].diffuse.x, m[0].diffuse.y, m[0].diffuse.z);
    CHECK(m[0].diffuse_map == "textures/Red Wood.png", "mtl: map '%s'", m[0].diffuse_map.c_str());
    CHECK(m[0].uv_scale.x == 2.0f && m[0].uv_scale.y == 3.0f, "mtl: -s %g %g", m[0].uv_scale.x, m[0].uv_scale.y);
    CHECK(m[0].uv_offset.x == 0.5f && m[0].uv_offset.y == -0.25f, "mtl: -o %g %g", m[0].uv_offset.x, m[0].uv_offset.y);
    CHECK(m[1].name == "plain" && m[1].diffuse.y == 0.5f && m[1].diffuse_map.empty(), "mtl: plain is '%s' map '%s'", m[1].name.c_str(), m[1].diffuse_map.c_str());
    CHECK(m[2].name == "empty" && m[2].diffuse.x == 1.0f && m[2].diffuse_map.empty() && m[2].uv_scale.x == 1.0f,
          "mtl: empty got Kd %g map '%s'", m[2].diffuse.x, m[2].diffuse_map.c_str());
}

void test_obj_materials() {
    obj_model model{};
    const bool ok = load_obj_text(
        "mtllib a.mtl  b b.mtl \n"
        "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
        "f 1 2 3\n"
        "usemtl  stone wall \n"
        "f 1 2 3\n"
        "usemtl wood\n"
        "f 1 2 3\n"
        "usemtl stone wall\n"
        "f 1 2 3\n"
        "usemtl\n"
        "f 1 2 3\n"
        "usemtlx wood\n"
        "mtllib c.mtl\n", &model);

    CHECK(ok, "obj materials: parse failed");
    CHECK(model.material_name_count == 2 && std::strcmp(model.material_names[0], "stone wall") == 0 &&
              std::strcmp(model.material_names[1], "wood") == 0,
          "obj materials: %zu names", model.material_name_count);
    CHECK(model.material_lib_count == 2 && std::strcmp(model.material_libs[0], "a.mtl  b b.mtl") == 0 &&
              std::strcmp(model.material_libs[1], "c.mtl") == 0,
          "obj materials: %zu libraries", model.material_lib_count);

    const uint32_t expected[5] = {OBJ_IDX_NONE, 0, 1, 0, OBJ_IDX_NONE};
    CHECK(model.face_count == 5, "obj materials: %zu faces", model.face_count);
    for (size_t f = 0; f < 5 && f < model.face_count; ++f) {
        CHECK(model.faces[f].material == expected[f], "obj materials: face %zu has material %u, expected %u", f, model.faces[f].material, expected[f]);
    }
    obj_free(&model);
}

void test_materials_load() {
    const std::string path = std::string(OPENRAST_TEST_DATA_DIR) + "/materials/scene.obj";
    obj_model model{};
    CHECK(obj_load(path.c_str(), &model), "materials: can't read %s", path.c_str());

    material_library_t library;
    std::vector<std::string> warnings;
    CHECK(materials_load(path.c_str(), &model, &library, &warnings), "materials: load failed");

    // wood, shared, no texture file, not defined, plain, broken
    CHECK(library.materials.size() == 6 && model.material_name_count == 6, "materials: %zu materials", library.materials.size());
    if (library.materials.size() == 6) {
        const material_t *m = library.materials.data();
        CHECK(m[0].image == 0 && m[0].diffuse.y == 0.5f && m[0].uv_scale.x == 2.0f, "materials: wood has image %d", m[0].image);
        CHECK(m[1].image == 0, "materials: shared has image %d, should reuse the one of wood", m[1].image);
        CHECK(m[2].image == -1 && m[3].image == -1 && m[5].image == -1, "materials: images %d %d %d for missing ones", m[2].image, m[3].image, m[5].image);
        CHECK(m[4].image == -1 && m[4].diffuse.x == 0.2f && m[4].diffuse.z == 0.6f, "materials: plain is wrong");
        CHECK(m[3].diffuse.x == 1.0f && m[3].diffuse.y == 1.0f, "materials: undefined material isn't white");
    }
    CHECK(library.images.size() == 1 && library.images[0].width == 37 && library.images[0].height == 23,
          "materials: %zu images", library.images.size());

    CHECK(warnings.size() == 4, "materials: %zu warnings", warnings.size());
    CHECK(contains(warnings, "missing.mtl"), "materials: no warning for the missing library");
    CHECK(contains(warnings, "nothere.png"), "materials: no warning for the missing texture");
    CHECK(contains(warnings, "not defined"), "materials: no warning for the undefined material");
    CHECK(contains(warnings, "broken.png"), "materials: no warning for the broken texture");
    for (const std::string &w : warnings) printf("    (expected) %s\n", w.c_str());

    mesh_t mesh;
    CHECK(mesh_build(&model, &library, CREASE, &mesh), "materials: mesh build failed");
    const std::vector<uint32_t> expected = {1, 1, 0, 0, 0, 0};
    CHECK(mesh.textured() && mesh.textures.size() == 2 && mesh.triangle_textures == expected, "materials: textures of the triangles are wrong");
    obj_free(&model);

    CHECK(find_file("").empty(), "find_file: empty path");
    CHECK(find_file(std::string(OPENRAST_TEST_DATA_DIR) + "/MATERIALS/Textures/Wood.png") == std::string(OPENRAST_TEST_DATA_DIR) + "/materials/textures/wood.png",
          "find_file: case insensitive lookup failed");
    CHECK(find_file(std::string(OPENRAST_TEST_DATA_DIR) + "/materials/textures").empty(), "find_file: a directory isn't a file");
    CHECK(find_file(std::string(OPENRAST_TEST_DATA_DIR) + "/materials/textures/nothere.png").empty(), "find_file: found a missing file");
}

// ---- mesh build ----

void test_mesh_materials() {
    // two quads side by side sharing an edge, each in its own material, and a third quad with a plain color
    const char *text =
        "v -1 -1 0\nv 1 -1 0\nv 1 1 0\nv -1 1 0\nv 3 -1 0\nv 3 1 0\nv 5 -1 0\nv 5 1 0\n"
        "vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
        "vn 0 0 1\n"
        "usemtl left\nf 1/1/1 2/2/1 3/3/1 4/4/1\n"
        "usemtl right\nf 2/1/1 5/2/1 6/3/1 3/4/1\n"
        "usemtl plain\nf 5/1/1 7/2/1 8/3/1 6/4/1\n"
        "usemtl left\nf 1//1 2//1 3//1\n";
    obj_model model{};
    CHECK(load_obj_text(text, &model), "mesh materials: parse failed");

    material_library_t library;
    library.materials.resize(3);
    library.materials[0].image = 1;
    library.materials[1].image = 0;
    library.materials[1].diffuse = {0.5f, 0.25f, 1.0f};
    library.materials[1].uv_scale = {2.0f, 2.0f};
    library.materials[1].uv_offset = {0.5f, 0.25f};
    library.materials[2].diffuse = {0.1f, 0.2f, 0.3f};
    library.images.push_back(random_image(4, 4, 1));
    library.images.push_back(random_image(8, 2, 2));

    mesh_t mesh;
    CHECK(mesh_build(&model, &library, CREASE, &mesh), "mesh materials: build failed");
    CHECK(mesh.textured() && mesh.textures.size() == 3 && mesh.uvs.size() == mesh.vertex_count(), "mesh materials: not textured");
    // 4 per quad, the shared edges split, plus 3 for the triangle without uvs (they are (0, 0), unlike the quad corners)
    CHECK(mesh.vertex_count() == 15, "mesh materials: %zu vertices, expected 15", mesh.vertex_count());
    const std::vector<uint32_t> textures = {2, 2, 1, 1, 0, 0, 2};
    CHECK(mesh.triangle_textures == textures, "mesh materials: wrong textures per triangle");
    // textures[i + 1] is images[i]
    CHECK(mesh.textures[1].width == 4 && mesh.textures[2].width == 8 && mesh.textures[0].width == 1, "mesh materials: textures in the wrong order");
    CHECK(!mesh.uniform_color, "mesh materials: the colors differ, can't be uniform");

    int wrong = 0;
    for (size_t t = 0; t < mesh.triangle_count(); ++t) {
        for (int k = 0; k < 3; ++k) {
            const uint32_t i = mesh.indexes[t * 3 + k];
            const vec3f_t p = mesh.positions[i];
            const vec2f_t uv = mesh.uvs[i];
            const vec3f_t c = mesh.colors[i];
            if (t == 6) {
                wrong += uv.x != 0.0f || uv.y != 0.0f;
            } else if (t < 2) {
                // left: vt = (p + 1) / 2, v flipped
                wrong += uv.x != (p.x + 1.0f) * 0.5f || uv.y != 1.0f - (p.y + 1.0f) * 0.5f || c.x != 1.0f;
            } else if (t < 4) {
                // right: vt = ((p.x - 1) / 2, (p.y + 1) / 2) scaled by 2 and moved by (0.5, 0.25)
                const float s = (p.x - 1.0f) * 0.5f;
                const float r = (p.y + 1.0f) * 0.5f;
                wrong += uv.x != s * 2.0f + 0.5f || uv.y != 1.0f - (r * 2.0f + 0.25f) || c.x != 0.5f || c.y != 0.25f || c.z != 1.0f;
            } else {
                wrong += c.x != 0.1f || c.y != 0.2f || c.z != 0.3f;
            }
        }
    }
    CHECK(wrong == 0, "mesh materials: %d corners with the wrong uv or color", wrong);

    // the same materials without images: no textures at all, colors still from Kd
    library.materials[0].image = -1;
    library.materials[1].image = -1;
    mesh_t plain;
    CHECK(mesh_build(&model, &library, CREASE, &plain), "mesh materials: plain build failed");
    CHECK(!plain.textured() && plain.uvs.empty() && plain.triangle_textures.empty(), "mesh materials: textured without images");
    // still split by material (their colors differ), the triangle without uvs now shares the corners of the left quad
    CHECK(plain.vertex_count() == 12, "mesh materials: %zu vertices without textures, expected 12", plain.vertex_count());

    // an image number past the images of the library is like no image
    library.materials[1].image = 5;
    mesh_t bad_image;
    CHECK(mesh_build(&model, &library, CREASE, &bad_image), "mesh materials: bad image build failed");
    CHECK(!bad_image.textured(), "mesh materials: textured by an image that doesn't exist");

    // a library with fewer materials than the model names can't crash, the rest is like no material
    library.materials.resize(1);
    mesh_t short_library;
    CHECK(mesh_build(&model, &library, CREASE, &short_library), "mesh materials: short library build failed");
    CHECK(short_library.triangle_count() == 7, "mesh materials: short library lost triangles");
    obj_free(&model);
}

// ---- rendering ----

/**
 * @brief a quad facing the camera with vt (0, 0) bottom left and (1, 1) top right shows the image upright:
 *        its first row at the top, its first column on the left. from behind it is mirrored and just as bright,
 *        the normals turn around with the side that is seen
 */
void test_texture_orientation(const int uv_shift) {
    // the texture repeats, whole numbers added to the uvs change nothing
    char text[512];
    snprintf(text, sizeof(text), "v -1 -1 0\nv 1 -1 0\nv 1 1 0\nv -1 1 0\nvt %d %d\nvt %d %d\nvt %d %d\nvt %d %d\nvn 0 0 1\n"
             "usemtl quad\nf 1/1/1 2/2/1 3/3/1 4/4/1\n", uv_shift, uv_shift, uv_shift + 1, uv_shift, uv_shift + 1, uv_shift + 1, uv_shift, uv_shift + 1);
    obj_model model{};
    CHECK(load_obj_text(text, &model), "orientation: parse failed");

    material_library_t library;
    library.materials.resize(1);
    library.materials[0].image = 0;
    image_t image;
    image.width = 2;
    image.height = 2;
    image.pixels = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu}; // red green / blue white
    library.images.push_back(image);

    mesh_t mesh;
    CHECK(mesh_build(&model, &library, CREASE, &mesh), "orientation: build failed");
    obj_free(&model);

    const mat4f_t identity = mat4f_identity();
    renderer_t renderer(1);
    buffers_t buf(64, 64);

    // the quad covers about 13 to 51 px, its quarters are around 22 and 41
    struct probe_t {
        int x, y;
        const char *name;
        bool r, g, b;
    };
    const probe_t front[4] = {{22, 22, "top left red", true, false, false}, {41, 22, "top right green", false, true, false},
                              {22, 41, "bottom left blue", false, false, true}, {41, 41, "bottom right white", true, true, true}};
    const probe_t back[4] = {{22, 22, "top left green", false, true, false}, {41, 22, "top right red", true, false, false},
                             {22, 41, "bottom left white", true, true, true}, {41, 41, "bottom right blue", false, false, true}};

    for (const bool from_behind : {false, true}) {
        camera_t camera;
        camera.distance = 3.0f;
        camera.yaw = from_behind ? 3.14159265f : 0.0f;
        camera.pitch = 0.0f;
        const probe_t *probes = from_behind ? back : front;

        for (const shade_mode_t shade : {SHADE_FLAT, SHADE_SMOOTH}) {
            for (int filter = 0; filter < FILTER_COUNT; ++filter) {
                render_settings_t settings;
                settings.shade = shade;
                settings.filter = static_cast<texture_filter_t>(filter);
                buf.clear();
                renderer.render_mesh(buf.fb, buf.db, &mesh, &identity, &camera, &settings, nullptr);

                for (int i = 0; i < 4; ++i) {
                    const probe_t &p = probes[i];
                    const uint32_t color = buf.fb->buffer[p.y * 64 + p.x];
                    const bool bright[3] = {channel(color, 2) > 150, channel(color, 1) > 150, channel(color, 0) > 150};
                    const bool dark[3] = {channel(color, 2) < 60, channel(color, 1) < 60, channel(color, 0) < 60};
                    const bool want[3] = {p.r, p.g, p.b};
                    bool ok = true;
                    for (int c = 0; c < 3; ++c) ok = ok && (want[c] ? bright[c] : dark[c]);
                    CHECK(ok, "orientation: uvs + %d, %s, %s, %s: %s pixel is %06x", uv_shift, from_behind ? "behind" : "front",
                          shade_mode_name(shade), texture_filter_name(settings.filter), p.name, color & 0xFFFFFF);
                }
            }
        }
    }
}

/**
 * @brief a checkerboard of single texels shrunk to a third of its size: nearest shows only black and white texels,
 *        bilinear blends some of them, trilinear takes levels 1 and 2 where the board is an even gray
 */
void test_filters_differ() {
    obj_model model{};
    CHECK(load_obj_text("v -1 -1 0\nv 1 -1 0\nv 1 1 0\nv -1 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\nvn 0 0 1\n"
                        "usemtl board\nf 1/1/1 2/2/1 3/3/1 4/4/1\n", &model),
          "filters: parse failed");
    material_library_t library;
    library.materials.resize(1);
    library.materials[0].image = 0;
    image_t board;
    board.width = 64;
    board.height = 64;
    for (uint32_t i = 0; i < 64 * 64; ++i) board.pixels.push_back((i / 64 + i % 64) % 2 ? 0xFFFFFFFFu : 0xFF000000u);
    library.images.push_back(board);
    mesh_t mesh;
    CHECK(mesh_build(&model, &library, CREASE, &mesh), "filters: build failed");
    obj_free(&model);

    // the quad is about 20 px wide, 3 texels per pixel
    camera_t camera;
    camera.distance = 5.5f;
    camera.yaw = 0.0f;
    camera.pitch = 0.0f;
    const mat4f_t identity = mat4f_identity();
    renderer_t renderer(1);
    buffers_t buf(64, 64);

    for (int filter = 0; filter < FILTER_COUNT; ++filter) {
        render_settings_t settings;
        settings.shade = SHADE_FLAT;
        settings.filter = static_cast<texture_filter_t>(filter);
        buf.clear();
        renderer.render_mesh(buf.fb, buf.db, &mesh, &identity, &camera, &settings, nullptr);

        // the inner part of the quad, black texels come out around 18, white ones around 232
        int lowest = 255;
        int highest = 0;
        int between = 0;
        int count = 0;
        for (int y = 25; y < 39; ++y) {
            for (int x = 25; x < 39; ++x) {
                const int g = static_cast<int>(channel(buf.fb->buffer[y * 64 + x], 1));
                lowest = std::min(lowest, g);
                highest = std::max(highest, g);
                between += g > 40 && g < 210;
                ++count;
            }
        }

        const char *name = texture_filter_name(settings.filter);
        if (filter == FILTER_NEAREST) {
            CHECK(between == 0 && highest - lowest > 150, "filters: %s has %d blended pixels, range %d to %d", name, between, lowest, highest);
        } else if (filter == FILTER_BILINEAR) {
            CHECK(between > count / 10 && highest - lowest > 100, "filters: %s has %d of %d blended pixels, range %d to %d", name, between, count, lowest, highest);
        } else {
            CHECK(highest - lowest <= 2 && lowest > 110 && highest < 140, "filters: %s ranges from %d to %d, should be an even gray", name, lowest, highest);
        }
    }
}

/**
 * @brief a triangle reaching from right in front of the camera far into the scene. with the near plane at 0.5 the
 *        clipper cuts off its front, at 0.01 it is drawn whole. x, y and w don't depend on the near plane, so where
 *        both draw, every varying has to come out the same: the clipped corners must carry them like the real ones
 */
void test_clipped_varyings() {
    // corners with different normals, colors and uvs, a texture with odd sizes
    const char *text =
        "v 0 -0.1 -0.2 1 0.2 0.1\nv -3 -1 -6 0.1 1 0.3\nv 3 -1.2 -6 0.2 0.3 1\n"
        "vt 0.1 0.2\nvt 4.5 -1\nvt -2 3.5\n"
        "vn 0 1 0.3\nvn -0.5 1 0\nvn 0.6 0.8 0.2\n"
        "usemtl m\nf 1/1/1 2/2/2 3/3/3\n";
    const char *backwards = // the same seen from its back side
        "v 0 -0.1 -0.2 1 0.2 0.1\nv -3 -1 -6 0.1 1 0.3\nv 3 -1.2 -6 0.2 0.3 1\n"
        "vt 0.1 0.2\nvt 4.5 -1\nvt -2 3.5\n"
        "vn 0 -1 -0.3\nvn 0.5 -1 0\nvn -0.6 -0.8 -0.2\n"
        "usemtl m\nf 1/1/1 3/3/3 2/2/2\n";

    material_library_t textured;
    textured.materials.resize(1);
    textured.materials[0].image = 0;
    textured.images.push_back(random_image(37, 23, 3));
    material_library_t plain;
    plain.materials.resize(1);

    struct case_t {
        const char *name;
        const char *text;
        const material_library_t *library;
        bool white;
    };
    const case_t cases[] = {
        {"vertex colors", text, &plain, false},
        {"vertex colors, back side", backwards, &plain, false},
        {"textured", text, &textured, false},
        {"textured, back side", backwards, &textured, false},
        {"textured white", text, &textured, true},
        {"textured white, back side", backwards, &textured, true},
    };

    constexpr uint32_t W = 320;
    constexpr uint32_t H = 240;
    buffers_t clipped(W, H);
    buffers_t whole(W, H);
    const mat4f_t identity = mat4f_identity();
    renderer_t renderer(1);

    for (const case_t &c : cases) {
        obj_model model{};
        CHECK(load_obj_text(c.text, &model), "clipped varyings: parse failed");
        mesh_t mesh;
        CHECK(mesh_build(&model, c.library, CREASE, &mesh), "clipped varyings: build failed");
        obj_free(&model);
        if (c.white) {
            std::fill(mesh.colors.begin(), mesh.colors.end(), vec3f_t{1.0f, 1.0f, 1.0f});
            mesh.uniform_color = true;
        }

        for (int shade = 0; shade < SHADE_MODE_COUNT; ++shade) {
            render_settings_t settings;
            settings.shade = static_cast<shade_mode_t>(shade);
            camera_t camera;
            camera.distance = 0.0f;
            camera.yaw = 0.0f;
            camera.pitch = 0.0f;

            camera.near = 0.5f;
            clipped.clear();
            renderer.render_mesh(clipped.fb, clipped.db, &mesh, &identity, &camera, &settings, nullptr);
            camera.near = 0.01f;
            whole.clear();
            renderer.render_mesh(whole.fb, whole.db, &mesh, &identity, &camera, &settings, nullptr);

            int both = 0;
            int only_whole = 0;
            int only_clipped = 0;
            int differ = 0;
            int worst = 0;
            for (uint32_t p = 0; p < W * H; ++p) {
                const bool in_clipped = clipped.db->buffer[p] != INFINITY;
                const bool in_whole = whole.db->buffer[p] != INFINITY;
                only_whole += in_whole && !in_clipped;
                only_clipped += in_clipped && !in_whole;
                if (!in_clipped || !in_whole) continue;
                ++both;
                int d = 0;
                for (int ch = 0; ch < 3; ++ch) d = std::max(d, std::abs(static_cast<int>(channel(clipped.fb->buffer[p], ch)) - static_cast<int>(channel(whole.fb->buffer[p], ch))));
                worst = std::max(worst, d);
                differ += d > 2;
            }

            // the new edge along the near plane moves a little, a few pixels on the other edges may too
            CHECK(only_whole > 2000 && both > 3000 && only_clipped < 20, "clipped varyings: %s, %s: %d pixels only clipped, %d only whole, %d both",
                  c.name, shade_mode_name(settings.shade), only_clipped, only_whole, both);
            CHECK(differ <= both / 1000, "clipped varyings: %s, %s: %d of %d pixels differ, by up to %d", c.name,
                  shade_mode_name(settings.shade), differ, both, worst);
        }
    }
}

/**
 * @brief white vertex colors through the per vertex color policies have to look exactly like the uniform color ones
 */
void test_vertex_color_scale() {
    obj_model model{};
    CHECK(load_obj_text("v -1 -1 0 1 1 1\nv 1 -1 0 1 1 1\nv 0 1 0 1 1 1\nvt 0 0\nvt 3 0\nvt 0 2\nvn 0 0 1\nusemtl m\nf 1/1/1 2/2/1 3/3/1\n", &model),
          "vertex color scale: parse failed");
    material_library_t library;
    library.materials.resize(1);
    library.materials[0].image = 0;
    library.images.push_back(random_image(16, 16, 4));
    mesh_t uniform;
    CHECK(mesh_build(&model, &library, CREASE, &uniform), "vertex color scale: build failed");
    obj_free(&model);
    CHECK(uniform.uniform_color, "vertex color scale: white corners should be uniform");
    mesh_t per_vertex = uniform;
    per_vertex.uniform_color = false;

    buffers_t a(96, 96);
    buffers_t b(96, 96);
    const mat4f_t identity = mat4f_identity();
    renderer_t renderer(1);
    camera_t camera;
    camera.distance = 2.5f;
    for (const shade_mode_t shade : {SHADE_FLAT, SHADE_SMOOTH}) {
        render_settings_t settings;
        settings.shade = shade;
        a.clear();
        b.clear();
        renderer.render_mesh(a.fb, a.db, &uniform, &identity, &camera, &settings, nullptr);
        renderer.render_mesh(b.fb, b.db, &per_vertex, &identity, &camera, &settings, nullptr);
        int drawn = 0;
        for (uint32_t p = 0; p < 96 * 96; ++p) drawn += a.fb->buffer[p] != 0;
        CHECK(drawn > 1000 && std::memcmp(a.fb->buffer, b.fb->buffer, 96 * 96 * sizeof(uint32_t)) == 0,
              "vertex color scale: %s differs between uniform and per vertex white (%d pixels drawn)", shade_mode_name(shade), drawn);
    }
}

} // namespace

void run_texture_tests() {
    const float small_x[3] = {2.0f, 60.0f, 5.0f};
    const float small_y[3] = {3.0f, 10.0f, 61.0f};
    const float flipped_x[3] = {2.0f, 5.0f, 60.0f};
    const float flipped_y[3] = {3.0f, 61.0f, 10.0f};
    const float big_x[3] = {10.0f, 1500.25f, 200.5f};
    const float big_y[3] = {20.0f, 300.75f, 1000.0f};
    test_derivatives("derivatives, small triangle", 64, 64, small_x, small_y, {1.0f, 4.0f, 9.0f});
    test_derivatives("derivatives, small triangle the other way round", 64, 64, flipped_x, flipped_y, {1.0f, 9.0f, 4.0f});
    // past EXACT_FLOAT_EXTENT, the edges come from the double path
    test_derivatives("derivatives, big triangle", 1600, 1100, big_x, big_y, {2.0f, 0.5f, 6.0f});

    test_fast_log2();
    test_lod();
    test_mip_levels();
    test_wrap();
    test_samplers();
    test_anisotropic();
    test_level_lookup();
    test_mtl_parse();
    test_obj_materials();
    test_materials_load();
    test_mesh_materials();
    for (const int shift : {0, 1, -3}) test_texture_orientation(shift);
    test_filters_differ();
    test_clipped_varyings();
    test_vertex_color_scale();
}
