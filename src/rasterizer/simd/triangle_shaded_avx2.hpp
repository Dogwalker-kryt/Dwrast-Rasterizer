#pragma once

/**
 * @file
 * @brief the rasterizer of renderer_t: exact edge functions, the top left rule, depth test, perspective correct varyings and their derivatives
 */

#include "../Framebuffer/Framebuffer.hpp"
#include <immintrin.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace openrast::simd {

/**
 * @brief inclusive pixel rectangle a triangle gets clamped to, the whole framebuffer or one tile of it
 */
struct pixel_rect_t {
    int32_t min_x;
    int32_t min_y;
    int32_t max_x;
    int32_t max_y;
};

/**
 * @brief triangle in screen space for fill_triangle_shaded()
 * @tparam N float varyings per vertex, they get interpolated perspective correct and handed to the shader
 */
template <int N>
struct raster_triangle_t {
    float x[3];
    float y[3];
    float z[3];     // NDC depth (z / w), smaller = closer
    float inv_w[3]; // 1 / clip space w
    float var[3][N > 0 ? N : 1];
};

/**
 * @brief screen positions get snapped to multiples of 1 / SUBPIXEL_STEPS pixels before rasterizing.
 *        on that grid the edge functions can be computed exactly, see fill_triangle_shaded()
 */
constexpr float SUBPIXEL_STEPS = 16.0f;

/**
 * @brief triangles at most this many pixels wide and high get the fast float path.
 *        E = fma(-dy, px - ax, dx * (py - ay)): the differences are exact on the 1/16 grid and the fma rounds only
 *        once at the end, which can never change the sign or turn a value into 0 or away from 0. the one product
 *        rounded on its own is dx * (py - ay), it stays below 255 * 255 px = 2^24 subpixel units and fits the
 *        float mantissa, so the sign of E is always exact
 */
constexpr float EXACT_FLOAT_EXTENT = 255.0f;

/**
 * @brief edge values are multiples of 1 / 256 (two 1/16 factors multiplied), so anything above half of that is > 0
 */
constexpr float POSITIVE_EDGE_THRESHOLD = 1.0f / 512.0f;

/**
 * @brief rounds a screen coordinate to the subpixel grid, |v| must stay below 2^19 so the grid is representable
 */
__always_inline float snap_to_subpixel(const float v) {
    return std::nearbyint(v * SUBPIXEL_STEPS) * (1.0f / SUBPIXEL_STEPS);
}

/**
 * @brief exact signed area (times 2) of a triangle with snapped corners, (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0)
 * @note in double every step is exact for any on screen coordinates, so the sign (facing) is never wrong
 */
__always_inline double triangle_area_exact(const float x0, const float y0, const float x1, const float y1, const float x2, const float y2) {
    return (static_cast<double>(x1) - x0) * (static_cast<double>(y2) - y0) - (static_cast<double>(y1) - y0) * (static_cast<double>(x2) - x0);
}

/**
 * @brief the 3 edges of a positive area triangle, lane k is the edge from vertex k to vertex k + 1 (lane 3 unused)
 *        E(p) = dx * (py - ay) - dy * (px - ax), a pixel is inside when E >= threshold for all 3 edges
 */
struct edge_setup_t {
    alignas(16) float ax[4];
    alignas(16) float ay[4];
    alignas(16) float dx[4];
    alignas(16) float dy[4];
    alignas(16) float threshold[4]; // 0 for top left edges (E >= 0 is inside), else POSITIVE_EDGE_THRESHOLD (E > 0)
};

/**
 * @brief all 3 edges at once and without branches, the top left decision is random per triangle and a branch
 *        on it would mispredict all the time
 */
__always_inline void setup_edges(const __m128 x, const __m128 y, edge_setup_t &out) {
    const __m128 x_end = _mm_shuffle_ps(x, x, _MM_SHUFFLE(3, 0, 2, 1));
    const __m128 y_end = _mm_shuffle_ps(y, y, _MM_SHUFFLE(3, 0, 2, 1));
    const __m128 zero = _mm_setzero_ps();

    const __m128 dx = _mm_sub_ps(x_end, x);
    const __m128 dy = _mm_sub_ps(y_end, y);

    // screen y points down, so for a positive area triangle the left edges go up and the top edge goes right.
    // a pixel center exactly on an edge belongs to the triangle only for top left edges, together with exact
    // edge values that gives every pixel to exactly one triangle, also on vertices shared by many triangles
    const __m128 top_left = _mm_or_ps(_mm_cmplt_ps(dy, zero), _mm_and_ps(_mm_cmpeq_ps(dy, zero), _mm_cmpgt_ps(dx, zero)));

    _mm_store_ps(out.ax, x);
    _mm_store_ps(out.ay, y);
    _mm_store_ps(out.dx, dx);
    _mm_store_ps(out.dy, dy);
    _mm_store_ps(out.threshold, _mm_blendv_ps(_mm_set1_ps(POSITIVE_EDGE_THRESHOLD), zero, top_left));
}

/**
 * @brief edge values for 8 pixels of a row in float, exact for triangles up to EXACT_FLOAT_EXTENT
 */
struct float_edges_t {
    __m256 dy[3];
    __m256 px_a[3];
    float ax[3];
    float ay[3];
    float dx[3];

    __always_inline explicit float_edges_t(const edge_setup_t &e) {
        for (int k = 0; k < 3; ++k) {
            dy[k] = _mm256_set1_ps(e.dy[k]);
            ax[k] = e.ax[k];
            ay[k] = e.ay[k];
            dx[k] = e.dx[k];
        }
    }

    __always_inline void begin_tile(const int32_t tile_x) {
        const __m256 px = _mm256_add_ps(_mm256_set1_ps(static_cast<float>(tile_x)), _mm256_setr_ps(0.5f, 1.5f, 2.5f, 3.5f, 4.5f, 5.5f, 6.5f, 7.5f));
        for (int k = 0; k < 3; ++k) px_a[k] = _mm256_sub_ps(px, _mm256_set1_ps(ax[k]));
    }

    __always_inline void row(const int32_t y, __m256 *out) const {
        const float py = static_cast<float>(y) + 0.5f;
        for (int k = 0; k < 3; ++k) out[k] = _mm256_fnmadd_ps(dy[k], px_a[k], _mm256_set1_ps(dx[k] * (py - ay[k])));
    }
};

/**
 * @brief the same in double for big triangles, exact for any coordinate on the subpixel grid. the values get
 *        rounded to float afterwards, which keeps their sign and never turns them into 0
 */
struct double_edges_t {
    __m256d dy[3];
    __m256d px_a_low[3];
    __m256d px_a_high[3];
    double ax[3];
    double ay[3];
    double dx[3];

    __always_inline explicit double_edges_t(const edge_setup_t &e) {
        for (int k = 0; k < 3; ++k) {
            dy[k] = _mm256_set1_pd(e.dy[k]);
            ax[k] = e.ax[k];
            ay[k] = e.ay[k];
            dx[k] = e.dx[k];
        }
    }

    __always_inline void begin_tile(const int32_t tile_x) {
        const __m256d x = _mm256_set1_pd(static_cast<double>(tile_x));
        const __m256d px_low = _mm256_add_pd(x, _mm256_setr_pd(0.5, 1.5, 2.5, 3.5));
        const __m256d px_high = _mm256_add_pd(x, _mm256_setr_pd(4.5, 5.5, 6.5, 7.5));
        for (int k = 0; k < 3; ++k) {
            px_a_low[k] = _mm256_sub_pd(px_low, _mm256_set1_pd(ax[k]));
            px_a_high[k] = _mm256_sub_pd(px_high, _mm256_set1_pd(ax[k]));
        }
    }

    __always_inline void row(const int32_t y, __m256 *out) const {
        const double py = static_cast<double>(y) + 0.5;
        for (int k = 0; k < 3; ++k) {
            const __m256d c = _mm256_set1_pd(dx[k] * (py - ay[k]));
            const __m128 low = _mm256_cvtpd_ps(_mm256_fnmadd_pd(dy[k], px_a_low[k], c));
            const __m128 high = _mm256_cvtpd_ps(_mm256_fnmadd_pd(dy[k], px_a_high[k], c));
            out[k] = _mm256_insertf128_ps(_mm256_castps128_ps256(low), high, 1);
        }
    }
};

/**
 * @brief smallest / largest of lanes 0 to 2, lane 3 has to be a copy of one of them
 */
__always_inline float min_lane(__m128 v) {
    v = _mm_min_ps(v, _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 0, 3, 2)));
    return _mm_cvtss_f32(_mm_min_ps(v, _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 3, 0, 1))));
}

__always_inline float max_lane(__m128 v) {
    v = _mm_max_ps(v, _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 0, 3, 2)));
    return _mm_cvtss_f32(_mm_max_ps(v, _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 3, 0, 1))));
}

/**
 * @brief clamps v to [lo, hi] before converting, so huge coordinates can't overflow the int
 */
__always_inline int32_t clamp_to_int(const float v, const int32_t lo, const int32_t hi) {
    return static_cast<int32_t>(std::min(std::max(v, static_cast<float>(lo)), static_cast<float>(hi)));
}

/**
 * @brief the pixels whose center (x + 0.5, y + 0.5) can be inside the triangle, clamped to rect
 * @return false when there is no such pixel, tiny triangles often fall between pixel centers
 */
__always_inline bool triangle_pixel_bounds(const float x0, const float y0, const float x1, const float y1,
                                           const float x2, const float y2, const pixel_rect_t &rect, pixel_rect_t *out) {
    const __m128 xs = _mm_setr_ps(x0, x1, x2, x0);
    const __m128 ys = _mm_setr_ps(y0, y1, y2, y0);

    out->min_x = clamp_to_int(std::ceil(min_lane(xs) - 0.5f), rect.min_x, rect.max_x + 1);
    out->max_x = clamp_to_int(std::floor(max_lane(xs) - 0.5f), rect.min_x - 1, rect.max_x);
    out->min_y = clamp_to_int(std::ceil(min_lane(ys) - 0.5f), rect.min_y, rect.max_y + 1);
    out->max_y = clamp_to_int(std::floor(max_lane(ys) - 0.5f), rect.min_y - 1, rect.max_y);
    return out->min_x <= out->max_x && out->min_y <= out->max_y;
}

/**
 * @brief a shader can ask for the screen space derivatives of some of its varyings, a texture needs them to pick
 *        its mip level: static constexpr int DERIVATIVES (how many), DERIVATIVE_FIRST (index of the first one).
 *        it then gets shade(var, ddx, ddy) with d var / dx and d var / dy of those varyings for every pixel
 */
template <typename Shader, typename = void>
struct shader_derivatives {
    static constexpr int count = 0;
    static constexpr int first = 0;
};

template <typename Shader>
struct shader_derivatives<Shader, std::void_t<decltype(Shader::DERIVATIVES)>> {
    static constexpr int count = Shader::DERIVATIVES;
    static constexpr int first = Shader::DERIVATIVE_FIRST;
};

/**
 * @brief the pixel loop of fill_triangle_shaded(), Edges computes the edge values of a row
 */
template <int N, typename Edges, typename Shader>
inline void fill_triangle_core(FB2 *fb, DB *db, const raster_triangle_t<N> &tri, const int i1, const int i2, const float area,
                               const edge_setup_t &edges, const pixel_rect_t &bounds, const Shader &shader) {
    Edges edge_values(edges);

    const __m256 threshold01 = _mm256_set1_ps(edges.threshold[0]);
    const __m256 threshold12 = _mm256_set1_ps(edges.threshold[1]);
    const __m256 threshold20 = _mm256_set1_ps(edges.threshold[2]);

    // edge values: ev01 is the barycentric weight of v2 times area, ev12 the one of v0 and ev20 the one of v1
    // value = v0 + (v1 - v0) * ev20 / area + (v2 - v0) * ev01 / area
    const float inv_area = 1.0f / area;
    const __m256 z0 = _mm256_set1_ps(tri.z[0]);
    const __m256 z_step1 = _mm256_set1_ps((tri.z[i1] - tri.z[0]) * inv_area);
    const __m256 z_step2 = _mm256_set1_ps((tri.z[i2] - tri.z[0]) * inv_area);

    // perspective correct varyings: interpolate 1 / w in screen space, weight every vertex by its own 1 / w
    const __m256 inv_w0 = _mm256_set1_ps(tri.inv_w[0]);
    const __m256 inv_w_step1 = _mm256_set1_ps((tri.inv_w[i1] - tri.inv_w[0]) * inv_area);
    const __m256 inv_w_step2 = _mm256_set1_ps((tri.inv_w[i2] - tri.inv_w[0]) * inv_area);
    const __m256 weight1 = _mm256_set1_ps(tri.inv_w[i1] * inv_area);
    const __m256 weight2 = _mm256_set1_ps(tri.inv_w[i2] * inv_area);

    // derivatives are exact, not finite differences: edge value k changes by -dy[k] per pixel in x and by dx[k] in y,
    // and b1 = ev20 * weight1 * w differentiates to w * (weight1 * d ev20 - b1 * d(1 / w)), the same for b2 and ev01
    constexpr int D = shader_derivatives<Shader>::count;
    constexpr int DF = shader_derivatives<Shader>::first;
    static_assert(D == 0 || (DF >= 0 && DF + D <= N), "derivatives of varyings the shader doesn't have");

    const float dev20_dx = -edges.dy[2];
    const float dev20_dy = edges.dx[2];
    const float dev01_dx = -edges.dy[0];
    const float dev01_dy = edges.dx[0];
    const float inv_w_slope1 = (tri.inv_w[i1] - tri.inv_w[0]) * inv_area;
    const float inv_w_slope2 = (tri.inv_w[i2] - tri.inv_w[0]) * inv_area;
    const __m256 dinv_w_dx = _mm256_set1_ps(inv_w_slope1 * dev20_dx + inv_w_slope2 * dev01_dx);
    const __m256 dinv_w_dy = _mm256_set1_ps(inv_w_slope1 * dev20_dy + inv_w_slope2 * dev01_dy);
    const __m256 g1x = _mm256_set1_ps(tri.inv_w[i1] * inv_area * dev20_dx);
    const __m256 g1y = _mm256_set1_ps(tri.inv_w[i1] * inv_area * dev20_dy);
    const __m256 g2x = _mm256_set1_ps(tri.inv_w[i2] * inv_area * dev01_dx);
    const __m256 g2y = _mm256_set1_ps(tri.inv_w[i2] * inv_area * dev01_dy);

    __m256 var0[N > 0 ? N : 1];
    __m256 var_step1[N > 0 ? N : 1];
    __m256 var_step2[N > 0 ? N : 1];
    for (int i = 0; i < N; ++i) {
        var0[i] = _mm256_set1_ps(tri.var[0][i]);
        var_step1[i] = _mm256_set1_ps(tri.var[i1][i] - tri.var[0][i]);
        var_step2[i] = _mm256_set1_ps(tri.var[i2][i] - tri.var[0][i]);
    }

    const __m256i lane_index = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const __m256 one = _mm256_set1_ps(1.0f);
    const size_t stride = fb->width;

    for (int32_t tile_y = bounds.min_y; tile_y <= bounds.max_y; tile_y += 8) {
        const int32_t rows = std::min(8, bounds.max_y - tile_y + 1);

        for (int32_t tile_x = bounds.min_x; tile_x <= bounds.max_x; tile_x += 8) {
            const __m256i valid = _mm256_cmpgt_epi32(_mm256_set1_epi32(bounds.max_x - tile_x + 1), lane_index);
            edge_values.begin_tile(tile_x);

            for (int32_t row = 0; row < rows; ++row) {
                const int32_t y = tile_y + row;

                __m256 ev[3];
                edge_values.row(y, ev);
                const __m256 ev01 = ev[0];
                const __m256 ev12 = ev[1];
                const __m256 ev20 = ev[2];

                const __m256i coverage = _mm256_and_si256(
                    _mm256_and_si256(
                        _mm256_castps_si256(_mm256_cmp_ps(ev01, threshold01, _CMP_GE_OQ)),
                        _mm256_castps_si256(_mm256_cmp_ps(ev12, threshold12, _CMP_GE_OQ))),
                    _mm256_and_si256(
                        _mm256_castps_si256(_mm256_cmp_ps(ev20, threshold20, _CMP_GE_OQ)),
                        valid));
                if (_mm256_testz_si256(coverage, coverage)) continue;

                const size_t index = static_cast<size_t>(y) * stride + static_cast<size_t>(tile_x);
                const __m256 z = _mm256_fmadd_ps(z_step1, ev20, _mm256_fmadd_ps(z_step2, ev01, z0));

                // only covered lanes get loaded, the others could be past the end of the buffer
                const __m256 stored_z = _mm256_maskload_ps(&db->buffer[index], coverage);
                const __m256i pass = _mm256_and_si256(coverage, _mm256_castps_si256(_mm256_cmp_ps(z, stored_z, _CMP_LT_OQ)));
                if (_mm256_testz_si256(pass, pass)) continue;

                _mm256_maskstore_ps(&db->buffer[index], pass, z);

                __m256i color;
                if constexpr (N == 0) {
                    color = shader.shade(nullptr);
                } else {
                    const __m256 inv_w = _mm256_fmadd_ps(inv_w_step1, ev20, _mm256_fmadd_ps(inv_w_step2, ev01, inv_w0));
                    const __m256 w = _mm256_div_ps(one, inv_w);
                    const __m256 b1 = _mm256_mul_ps(_mm256_mul_ps(ev20, weight1), w);
                    const __m256 b2 = _mm256_mul_ps(_mm256_mul_ps(ev01, weight2), w);

                    __m256 var[N];
                    for (int i = 0; i < N; ++i) {
                        var[i] = _mm256_fmadd_ps(var_step1[i], b1, _mm256_fmadd_ps(var_step2[i], b2, var0[i]));
                    }

                    if constexpr (D > 0) {
                        const __m256 db1dx = _mm256_mul_ps(w, _mm256_fnmadd_ps(b1, dinv_w_dx, g1x));
                        const __m256 db2dx = _mm256_mul_ps(w, _mm256_fnmadd_ps(b2, dinv_w_dx, g2x));
                        const __m256 db1dy = _mm256_mul_ps(w, _mm256_fnmadd_ps(b1, dinv_w_dy, g1y));
                        const __m256 db2dy = _mm256_mul_ps(w, _mm256_fnmadd_ps(b2, dinv_w_dy, g2y));

                        __m256 ddx[D > 0 ? D : 1];
                        __m256 ddy[D > 0 ? D : 1];
                        for (int i = 0; i < D; ++i) {
                            ddx[i] = _mm256_fmadd_ps(var_step1[DF + i], db1dx, _mm256_mul_ps(var_step2[DF + i], db2dx));
                            ddy[i] = _mm256_fmadd_ps(var_step1[DF + i], db1dy, _mm256_mul_ps(var_step2[DF + i], db2dy));
                        }
                        color = shader.shade(var, ddx, ddy);
                    } else {
                        color = shader.shade(var);
                    }
                }

                _mm256_maskstore_epi32(reinterpret_cast<int *>(&fb->buffer[index]), pass, color);
            }
        }
    }
}

/**
 * @brief depth tests and shades every pixel center inside the triangle, 8 pixels at a time
 * @param tri corners must be snapped with snap_to_subpixel()
 * @param area from triangle_area_exact(), either winding gets filled, must not be 0
 * @param bounds from triangle_pixel_bounds(), must lie inside fb and db
 * @param shader __m256i shade(const __m256 *varyings) const, returns 8 packed ARGB colors.
 *        it only runs for pixels that passed the depth test
 * @note the edge functions are computed exactly (in float for small triangles, in double for big ones), so
 *       the top left rule works: triangles sharing edges or vertices never leave a gap or draw a pixel twice
 * @note the result of a pixel never depends on bounds, so splitting the screen into tiles gives the same image
 */
template <int N, typename Shader>
inline void fill_triangle_shaded(FB2 *fb, DB *db, const raster_triangle_t<N> &tri, const float area, const pixel_rect_t &bounds, const Shader &shader) {
    // walk the corners as 0, i1, i2 so the area is always positive
    const int flip = area < 0.0f;
    const int i1 = 1 + flip;
    const int i2 = 2 - flip;

    const __m128 xs = _mm_setr_ps(tri.x[0], tri.x[i1], tri.x[i2], tri.x[0]);
    const __m128 ys = _mm_setr_ps(tri.y[0], tri.y[i1], tri.y[i2], tri.y[0]);

    edge_setup_t edges;
    setup_edges(xs, ys, edges);

    const float extent = std::max(max_lane(xs) - min_lane(xs), max_lane(ys) - min_lane(ys));
    if (extent <= EXACT_FLOAT_EXTENT) {
        fill_triangle_core<N, float_edges_t>(fb, db, tri, i1, i2, std::fabs(area), edges, bounds, shader);
    } else {
        fill_triangle_core<N, double_edges_t>(fb, db, tri, i1, i2, std::fabs(area), edges, bounds, shader);
    }
}

} // namespace openrast::simd
