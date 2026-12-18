#pragma once

/**
 * @file
 * @brief avx2 texture sampling: nearest, bilinear, trilinear, and the mip level from the derivatives
 */

#include "texture.hpp"
#include <immintrin.h>
#include <cstdint>

namespace openrast {

/**
 * @brief 8 texels, channels as floats from 0 to 255
 */
struct texel8_t {
    __m256 r, g, b;
};

namespace texture_detail {

/**
 * @brief table[level] per lane, the table holds TEXTURE_MAX_LEVELS = 16 entries
 */
__always_inline __m256i lookup_level(const int32_t *table, const __m256i level) {
    const __m256i low = _mm256_permutevar8x32_epi32(_mm256_load_si256(reinterpret_cast<const __m256i *>(table)), level);
    const __m256i high = _mm256_permutevar8x32_epi32(_mm256_load_si256(reinterpret_cast<const __m256i *>(table + 8)), level);
    return _mm256_blendv_epi8(low, high, _mm256_cmpgt_epi32(level, _mm256_set1_epi32(7)));
}

__always_inline __m256i clamp_index(const __m256i v, const __m256i max) {
    return _mm256_min_epi32(_mm256_max_epi32(v, _mm256_setzero_si256()), max);
}

__always_inline texel8_t unpack(const __m256i t) {
    const __m256i mask = _mm256_set1_epi32(0xFF);
    return {
        _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(t, 16), mask)),
        _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(t, 8), mask)),
        _mm256_cvtepi32_ps(_mm256_and_si256(t, mask))
    };
}

__always_inline texel8_t lerp(const texel8_t &a, const texel8_t &b, const __m256 f) {
    return {
        _mm256_fmadd_ps(_mm256_sub_ps(b.r, a.r), f, a.r),
        _mm256_fmadd_ps(_mm256_sub_ps(b.g, a.g), f, a.g),
        _mm256_fmadd_ps(_mm256_sub_ps(b.b, a.b), f, a.b)
    };
}

__always_inline __m256i gather(const texture_t &t, const __m256i index) {
    return _mm256_i32gather_epi32(reinterpret_cast<const int *>(t.texels.data()), index, 4);
}

} // namespace texture_detail

/**
 * @brief u - floor(u), the texture repeats. nan and infinity become 0, the result is in [0, 1]
 */
__always_inline __m256 texture_wrap(const __m256 u) {
    const __m256 f = _mm256_sub_ps(u, _mm256_floor_ps(u));
    return _mm256_and_ps(f, _mm256_cmp_ps(f, f, _CMP_ORD_Q));
}

/**
 * @param u, v from texture_wrap()
 */
__always_inline texel8_t texture_sample_nearest(const texture_t &t, const __m256 u, const __m256 v) {
    using namespace texture_detail;
    const __m256i w = _mm256_set1_epi32(t.level_width[0]);
    const __m256i h = _mm256_set1_epi32(t.level_height[0]);
    const __m256i one = _mm256_set1_epi32(1);

    // u = 1 can come out of the wrap, the clamp keeps it on the last texel
    const __m256i x = clamp_index(_mm256_cvttps_epi32(_mm256_mul_ps(u, _mm256_cvtepi32_ps(w))), _mm256_sub_epi32(w, one));
    const __m256i y = clamp_index(_mm256_cvttps_epi32(_mm256_mul_ps(v, _mm256_cvtepi32_ps(h))), _mm256_sub_epi32(h, one));
    return unpack(gather(t, _mm256_add_epi32(_mm256_mullo_epi32(y, w), x)));
}

/**
 * @brief blends the 4 texels around (u, v) of the mip level of each lane, wrapping around the edges
 * @param u, v from texture_wrap()
 * @param level per lane, in [0, t.levels)
 */
__always_inline texel8_t texture_sample_bilinear(const texture_t &t, const __m256 u, const __m256 v, const __m256i level) {
    using namespace texture_detail;
    const __m256i w = lookup_level(t.level_width, level);
    const __m256i h = lookup_level(t.level_height, level);
    const __m256i offset = lookup_level(t.level_offset, level);
    const __m256i one = _mm256_set1_epi32(1);
    const __m256i zero = _mm256_setzero_si256();
    const __m256i w_last = _mm256_sub_epi32(w, one);
    const __m256i h_last = _mm256_sub_epi32(h, one);

    // texel centers are at +0.5, so the 4 texels around x are floor(x - 0.5) and the one after it
    const __m256 half = _mm256_set1_ps(0.5f);
    const __m256 x = _mm256_fmsub_ps(u, _mm256_cvtepi32_ps(w), half);
    const __m256 y = _mm256_fmsub_ps(v, _mm256_cvtepi32_ps(h), half);
    const __m256 x_floor = _mm256_floor_ps(x);
    const __m256 y_floor = _mm256_floor_ps(y);
    const __m256 fx = _mm256_sub_ps(x, x_floor);
    const __m256 fy = _mm256_sub_ps(y, y_floor);

    // x0 is in [-1, w - 1]: -1 wraps to the last texel, the right neighbour w wraps to 0
    __m256i x0 = _mm256_cvttps_epi32(x_floor);
    __m256i y0 = _mm256_cvttps_epi32(y_floor);
    x0 = _mm256_add_epi32(x0, _mm256_and_si256(w, _mm256_cmpgt_epi32(zero, x0)));
    y0 = _mm256_add_epi32(y0, _mm256_and_si256(h, _mm256_cmpgt_epi32(zero, y0)));
    __m256i x1 = _mm256_add_epi32(x0, one);
    __m256i y1 = _mm256_add_epi32(y0, one);
    x1 = _mm256_sub_epi32(x1, _mm256_and_si256(w, _mm256_cmpgt_epi32(x1, w_last)));
    y1 = _mm256_sub_epi32(y1, _mm256_and_si256(h, _mm256_cmpgt_epi32(y1, h_last)));

    // whatever the input was, every index stays inside its level
    x0 = clamp_index(x0, w_last);
    x1 = clamp_index(x1, w_last);
    y0 = clamp_index(y0, h_last);
    y1 = clamp_index(y1, h_last);

    const __m256i row0 = _mm256_add_epi32(offset, _mm256_mullo_epi32(y0, w));
    const __m256i row1 = _mm256_add_epi32(offset, _mm256_mullo_epi32(y1, w));
    const texel8_t t00 = unpack(gather(t, _mm256_add_epi32(row0, x0)));
    const texel8_t t10 = unpack(gather(t, _mm256_add_epi32(row0, x1)));
    const texel8_t t01 = unpack(gather(t, _mm256_add_epi32(row1, x0)));
    const texel8_t t11 = unpack(gather(t, _mm256_add_epi32(row1, x1)));

    return lerp(lerp(t00, t10, fx), lerp(t01, t11, fx), fy);
}

/**
 * @brief log2 for positive normal x, less than 0.001 off and exact for powers of two, plenty for picking mip levels
 */
__always_inline __m256 fast_log2(const __m256 x) {
    const __m256i bits = _mm256_castps_si256(x);
    const __m256 exponent = _mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_srli_epi32(bits, 23), _mm256_set1_epi32(127)));
    // mantissa as 1 + f with f in [0, 1). the cubic is the best one through log2(1) = 0 and log2(2) = 1,
    // so the octaves join up without a step
    const __m256 f = _mm256_sub_ps(
        _mm256_castsi256_ps(_mm256_or_si256(_mm256_and_si256(bits, _mm256_set1_epi32(0x007FFFFF)), _mm256_set1_epi32(0x3F800000))),
        _mm256_set1_ps(1.0f));
    __m256 p = _mm256_fmadd_ps(f, _mm256_set1_ps(0.15689319f), _mm256_set1_ps(-0.57889319f));
    p = _mm256_fmadd_ps(f, p, _mm256_set1_ps(1.422f));
    return _mm256_fmadd_ps(f, p, exponent);
}

/**
 * @brief the mip level whose texels are about one pixel big: log2 of how many level 0 texels one pixel step covers,
 *        along the screen axis where that is more
 * @param dudx etc how much u and v change from one pixel to the next
 */
__always_inline __m256 texture_lod(const texture_t &t, const __m256 dudx, const __m256 dvdx, const __m256 dudy, const __m256 dvdy) {
    const __m256 w = _mm256_set1_ps(static_cast<float>(t.width));
    const __m256 h = _mm256_set1_ps(static_cast<float>(t.height));
    const __m256 ax = _mm256_mul_ps(dudx, w);
    const __m256 ay = _mm256_mul_ps(dvdx, h);
    const __m256 bx = _mm256_mul_ps(dudy, w);
    const __m256 by = _mm256_mul_ps(dvdy, h);
    const __m256 length_x = _mm256_fmadd_ps(ax, ax, _mm256_mul_ps(ay, ay));
    const __m256 length_y = _mm256_fmadd_ps(bx, bx, _mm256_mul_ps(by, by));

    // log2 of the length is half the log2 of the squared length
    return _mm256_mul_ps(fast_log2(_mm256_max_ps(length_x, length_y)), _mm256_set1_ps(0.5f));
}

/**
 * @brief bilinear in the two levels around lod, blended by its fraction. below 0 the texture is magnified
 *        and only level 0 is used
 */
__always_inline texel8_t texture_sample_trilinear(const texture_t &t, const __m256 u, const __m256 v, __m256 lod) {
    // max returns its second operand for nan, so a nan lod becomes 0
    lod = _mm256_min_ps(_mm256_max_ps(lod, _mm256_setzero_ps()), _mm256_set1_ps(static_cast<float>(t.levels - 1)));
    const __m256 level_floor = _mm256_floor_ps(lod);
    const __m256 fraction = _mm256_sub_ps(lod, level_floor);
    const __m256i level0 = _mm256_cvttps_epi32(level_floor);

    const texel8_t near = texture_sample_bilinear(t, u, v, level0);
    if (_mm256_movemask_ps(_mm256_cmp_ps(fraction, _mm256_setzero_ps(), _CMP_GT_OQ)) == 0) return near;

    const __m256i level1 = _mm256_min_epi32(_mm256_add_epi32(level0, _mm256_set1_epi32(1)), _mm256_set1_epi32(t.levels - 1));
    return texture_detail::lerp(near, texture_sample_bilinear(t, u, v, level1), fraction);
}

} // namespace openrast
