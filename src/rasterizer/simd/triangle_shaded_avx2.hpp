#pragma once

#include "../Framebuffer/Framebuffer.hpp"
#include <immintrin.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace dwrast::simd {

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
 * @brief the 3 edges of a positive area triangle, lane k is the edge from vertex k to vertex k + 1 (lane 3 unused)
 *        E(p) = dx * (py - ay) - dy * (px - ax), a pixel is inside when E >= threshold for all 3 edges
 * @note an edge equation is always anchored at the same end of the edge (lower y, then lower x), no matter which
 *       triangle it belongs to, only its sign changes. so 2 triangles sharing an edge compute exactly opposite values
 *       for every pixel, and the top left rule gives a pixel that lies exactly on the edge to exactly one of them:
 *       no gaps and nothing drawn twice
 */
struct edge_setup_t {
    alignas(16) float ax[4];
    alignas(16) float ay[4];
    alignas(16) float dx[4];
    alignas(16) float dy[4];
    alignas(16) float threshold[4]; // 0 for top left edges (E >= 0 is inside), the smallest denormal for the others (E > 0)
};

/**
 * @brief all 3 edges at once and without branches, which end is the anchor is random per triangle,
 *        branching on it would mispredict all the time
 */
__always_inline void setup_edges(const __m128 x, const __m128 y, edge_setup_t &out) {
    const __m128 x_end = _mm_shuffle_ps(x, x, _MM_SHUFFLE(3, 0, 2, 1));
    const __m128 y_end = _mm_shuffle_ps(y, y, _MM_SHUFFLE(3, 0, 2, 1));
    const __m128 zero = _mm_setzero_ps();
    const __m128 sign_bit = _mm_set1_ps(-0.0f);

    const __m128 dx = _mm_sub_ps(x_end, x);
    const __m128 dy = _mm_sub_ps(y_end, y);

    // screen y points down, so for a positive area triangle the left edges go up and the top edge goes right
    const __m128 top_left = _mm_or_ps(_mm_cmplt_ps(dy, zero), _mm_and_ps(_mm_cmpeq_ps(dy, zero), _mm_cmpgt_ps(dx, zero)));
    const __m128 anchor_at_start = _mm_or_ps(_mm_cmplt_ps(y, y_end), _mm_and_ps(_mm_cmpeq_ps(y, y_end), _mm_cmplt_ps(x, x_end)));

    // anchored at the end: the edge in its canonical direction (end -> start), negated, which is exact in floating point
    const __m128 reverse_dx = _mm_xor_ps(_mm_sub_ps(x, x_end), sign_bit);
    const __m128 reverse_dy = _mm_xor_ps(_mm_sub_ps(y, y_end), sign_bit);

    _mm_store_ps(out.ax, _mm_blendv_ps(x_end, x, anchor_at_start));
    _mm_store_ps(out.ay, _mm_blendv_ps(y_end, y, anchor_at_start));
    _mm_store_ps(out.dx, _mm_blendv_ps(reverse_dx, dx, anchor_at_start));
    _mm_store_ps(out.dy, _mm_blendv_ps(reverse_dy, dy, anchor_at_start));
    _mm_store_ps(out.threshold, _mm_blendv_ps(_mm_set1_ps(FLT_TRUE_MIN), zero, top_left));
}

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
 * @brief clamps v to [lo, hi] before converting, so huge coordinates cant overflow the int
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
 * @brief depth tests and shades every pixel center inside the triangle, 8 pixels at a time
 * @param area signed, (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0), either winding gets filled, must not be 0
 * @param bounds from triangle_pixel_bounds(), must lie inside fb and db
 * @param shader __m256i shade(const __m256 *varyings) const, returns 8 packed ARGB colors.
 *        it only runs for pixels that passed the depth test
 * @note the result of a pixel never depends on bounds, so splitting the screen into tiles gives the same image
 */
template <int N, typename Shader>
inline void fill_triangle_shaded(FB2 *fb, DB *db, const raster_triangle_t<N> &tri, float area, const pixel_rect_t &bounds, const Shader &shader) {
    // walk the corners as 0, i1, i2 so the area is always positive
    const int flip = area < 0.0f;
    const int i1 = 1 + flip;
    const int i2 = 2 - flip;
    area = std::fabs(area);

    const __m128 xs = _mm_setr_ps(tri.x[0], tri.x[i1], tri.x[i2], tri.x[0]);
    const __m128 ys = _mm_setr_ps(tri.y[0], tri.y[i1], tri.y[i2], tri.y[0]);
    const int32_t x_first = bounds.min_x;
    const int32_t x_last = bounds.max_x;
    const int32_t y_first = bounds.min_y;
    const int32_t y_last = bounds.max_y;

    // edge values: ev01 is the barycentric weight of v2 times area, ev12 the one of v0 and ev20 the one of v1
    edge_setup_t edges;
    setup_edges(xs, ys, edges);

    const __m256 dy01 = _mm256_set1_ps(edges.dy[0]);
    const __m256 dy12 = _mm256_set1_ps(edges.dy[1]);
    const __m256 dy20 = _mm256_set1_ps(edges.dy[2]);
    const __m256 threshold01 = _mm256_set1_ps(edges.threshold[0]);
    const __m256 threshold12 = _mm256_set1_ps(edges.threshold[1]);
    const __m256 threshold20 = _mm256_set1_ps(edges.threshold[2]);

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

    __m256 var0[N > 0 ? N : 1];
    __m256 var_step1[N > 0 ? N : 1];
    __m256 var_step2[N > 0 ? N : 1];
    for (int i = 0; i < N; ++i) {
        var0[i] = _mm256_set1_ps(tri.var[0][i]);
        var_step1[i] = _mm256_set1_ps(tri.var[i1][i] - tri.var[0][i]);
        var_step2[i] = _mm256_set1_ps(tri.var[i2][i] - tri.var[0][i]);
    }

    const __m256 lane_centers = _mm256_setr_ps(0.5f, 1.5f, 2.5f, 3.5f, 4.5f, 5.5f, 6.5f, 7.5f);
    const __m256i lane_index = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const __m256 one = _mm256_set1_ps(1.0f);
    const size_t stride = fb->width;

    for (int32_t tile_y = y_first; tile_y <= y_last; tile_y += 8) {
        const int32_t rows = std::min(8, y_last - tile_y + 1);

        for (int32_t tile_x = x_first; tile_x <= x_last; tile_x += 8) {
            const __m256i valid = _mm256_cmpgt_epi32(_mm256_set1_epi32(x_last - tile_x + 1), lane_index);
            const __m256 px = _mm256_add_ps(_mm256_set1_ps(static_cast<float>(tile_x)), lane_centers);
            const __m256 px_a01 = _mm256_sub_ps(px, _mm256_set1_ps(edges.ax[0]));
            const __m256 px_a12 = _mm256_sub_ps(px, _mm256_set1_ps(edges.ax[1]));
            const __m256 px_a20 = _mm256_sub_ps(px, _mm256_set1_ps(edges.ax[2]));

            for (int32_t row = 0; row < rows; ++row) {
                const int32_t y = tile_y + row;
                const float py = static_cast<float>(y) + 0.5f;

                // explicit fma, so the rounding is the same everywhere this edge gets evaluated
                const __m256 ev01 = _mm256_fnmadd_ps(dy01, px_a01, _mm256_set1_ps(edges.dx[0] * (py - edges.ay[0])));
                const __m256 ev12 = _mm256_fnmadd_ps(dy12, px_a12, _mm256_set1_ps(edges.dx[1] * (py - edges.ay[1])));
                const __m256 ev20 = _mm256_fnmadd_ps(dy20, px_a20, _mm256_set1_ps(edges.dx[2] * (py - edges.ay[2])));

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
                    color = shader.shade(var);
                }

                _mm256_maskstore_epi32(reinterpret_cast<int *>(&fb->buffer[index]), pass, color);
            }
        }
    }
}

} // namespace dwrast::simd
