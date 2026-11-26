#pragma once

#include "../rasterizer/vector/vec.h"
#include <immintrin.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

/**
 * @brief one directional light in view space plus ambient light, blinn phong with a white highlight
 * @note the viewer is treated as infinitely far away, so the half vector is the same for every pixel
 */
struct light_t {
    vec3f_t direction; // unit, points towards the light
    vec3f_t half;      // unit, halfway between direction and the viewer (0, 0, 1)
    float ambient;
    float diffuse;
    float specular;
};

/**
 * @brief light from the upper right, a bit from the camera side, it moves with the camera
 */
inline light_t default_light() {
    const vec3f_t direction = vec3f_normalize({0.4f, 0.6f, 1.0f});
    const vec3f_t half = vec3f_normalize({direction.x, direction.y, direction.z + 1.0f});
    return {direction, half, 0.15f, 0.85f, 0.35f};
}

/**
 * @brief x^32 with 5 multiplications, the specular exponent
 */
template <typename T, typename Mul>
__always_inline T pow32(T x, Mul mul) {
    for (int i = 0; i < 5; ++i) x = mul(x, x);
    return x;
}

/**
 * @param normal unit length, view space
 * @param base surface color, rgb in [0, 1]
 * @return lit rgb, not clamped
 */
inline vec3f_t shade_scalar(const light_t &light, const vec3f_t normal, const vec3f_t base) {
    const float n_dot_l = std::max(vec3f_dot(normal, light.direction), 0.0f);
    const float n_dot_h = std::max(vec3f_dot(normal, light.half), 0.0f);
    const float specular = light.specular * pow32(n_dot_h, [](float a, float b) { return a * b; });
    const float intensity = light.ambient + light.diffuse * n_dot_l;

    return {base.x * intensity + specular, base.y * intensity + specular, base.z * intensity + specular};
}

inline color_t rgb_to_color(const vec3f_t rgb) {
    const auto channel = [](const float v) {
        return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    return 0xFF000000u | (channel(rgb.x) << 16) | (channel(rgb.y) << 8) | channel(rgb.z);
}

/**
 * @brief 8 rgb values in [0, 1] to packed ARGB, clamps and maps nan to 0
 */
__always_inline __m256i pack_rgb(const __m256 r, const __m256 g, const __m256 b) {
    const __m256 zero = _mm256_setzero_ps();
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 scale = _mm256_set1_ps(255.0f);

    // max(nan, 0) returns the second operand, so nan ends up as 0
    const __m256i ri = _mm256_cvtps_epi32(_mm256_mul_ps(_mm256_min_ps(_mm256_max_ps(r, zero), one), scale));
    const __m256i gi = _mm256_cvtps_epi32(_mm256_mul_ps(_mm256_min_ps(_mm256_max_ps(g, zero), one), scale));
    const __m256i bi = _mm256_cvtps_epi32(_mm256_mul_ps(_mm256_min_ps(_mm256_max_ps(b, zero), one), scale));

    return _mm256_or_si256(
        _mm256_or_si256(_mm256_slli_epi32(ri, 16), _mm256_slli_epi32(gi, 8)),
        _mm256_or_si256(bi, _mm256_set1_epi32(static_cast<int>(0xFF000000u)))
    );
}

/**
 * @brief the same color for every pixel of the triangle, lit once per triangle
 */
struct flat_shader_t {
    __m256i color;

    __always_inline __m256i shade(const __m256 *) const { return color; }
};

/**
 * @brief per pixel lighting, varyings: normal xyz, then rgb when VertexColor
 */
template <bool VertexColor>
struct phong_shader_t {
    static constexpr int VARYINGS = VertexColor ? 6 : 3;

    __m256 light_x, light_y, light_z;
    __m256 half_x, half_y, half_z;
    __m256 ambient, diffuse, specular;
    __m256 base_r, base_g, base_b; // used when there are no vertex colors

    phong_shader_t(const light_t &light, const vec3f_t base)
        : light_x(_mm256_set1_ps(light.direction.x)), light_y(_mm256_set1_ps(light.direction.y)), light_z(_mm256_set1_ps(light.direction.z)),
          half_x(_mm256_set1_ps(light.half.x)), half_y(_mm256_set1_ps(light.half.y)), half_z(_mm256_set1_ps(light.half.z)),
          ambient(_mm256_set1_ps(light.ambient)), diffuse(_mm256_set1_ps(light.diffuse)), specular(_mm256_set1_ps(light.specular)),
          base_r(_mm256_set1_ps(base.x)), base_g(_mm256_set1_ps(base.y)), base_b(_mm256_set1_ps(base.z)) {}

    __always_inline __m256i shade(const __m256 *var) const {
        const __m256 nx = var[0];
        const __m256 ny = var[1];
        const __m256 nz = var[2];
        const __m256 zero = _mm256_setzero_ps();

        // interpolated normals are shorter than 1, scale the dot products instead of the normal
        const __m256 length_squared = _mm256_fmadd_ps(nx, nx, _mm256_fmadd_ps(ny, ny, _mm256_mul_ps(nz, nz)));
        const __m256 inv_length = _mm256_rsqrt_ps(length_squared);

        const __m256 n_dot_l = _mm256_max_ps(_mm256_mul_ps(
            _mm256_fmadd_ps(nx, light_x, _mm256_fmadd_ps(ny, light_y, _mm256_mul_ps(nz, light_z))), inv_length), zero);
        const __m256 n_dot_h = _mm256_max_ps(_mm256_mul_ps(
            _mm256_fmadd_ps(nx, half_x, _mm256_fmadd_ps(ny, half_y, _mm256_mul_ps(nz, half_z))), inv_length), zero);

        const __m256 highlight = _mm256_mul_ps(specular, pow32(n_dot_h, [](__m256 a, __m256 b) { return _mm256_mul_ps(a, b); }));
        const __m256 intensity = _mm256_fmadd_ps(diffuse, n_dot_l, ambient);

        __m256 r = base_r;
        __m256 g = base_g;
        __m256 b = base_b;
        if constexpr (VertexColor) {
            r = var[3];
            g = var[4];
            b = var[5];
        }

        return pack_rgb(
            _mm256_fmadd_ps(r, intensity, highlight),
            _mm256_fmadd_ps(g, intensity, highlight),
            _mm256_fmadd_ps(b, intensity, highlight)
        );
    }
};

/**
 * @brief shows the view space normal as a color, x -> red, y -> green, z (towards the camera) -> blue
 */
struct normal_shader_t {
    static constexpr int VARYINGS = 3;

    __always_inline __m256i shade(const __m256 *var) const {
        const __m256 half = _mm256_set1_ps(0.5f);
        const __m256 length_squared = _mm256_fmadd_ps(var[0], var[0], _mm256_fmadd_ps(var[1], var[1], _mm256_mul_ps(var[2], var[2])));
        const __m256 scale = _mm256_mul_ps(_mm256_rsqrt_ps(length_squared), half);

        return pack_rgb(
            _mm256_fmadd_ps(var[0], scale, half),
            _mm256_fmadd_ps(var[1], scale, half),
            _mm256_fmadd_ps(var[2], scale, half)
        );
    }
};
