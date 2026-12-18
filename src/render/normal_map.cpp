/**
 * @file
 * @brief turning bump (height) maps and normal map files into the tangent space normal maps the shaders read
 */

#include "normal_map.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace openrast {

namespace {

int channel(const uint32_t pixel, const int shift) {
    return static_cast<int>((pixel >> shift) & 0xFF);
}

/**
 * @brief a normal as the shaders read it, (0, 0, 1) when it has no length or isn't finite
 */
uint32_t encode(const float x, const float y, const float z) {
    const float length = std::sqrt(x * x + y * y + z * z);
    if (!(length > 0.0f) || !std::isfinite(length)) return 0xFF8080FFu;
    const auto byte = [length](const float v) {
        return static_cast<uint32_t>(std::clamp(std::lround(v / length * 127.0f + 128.0f), 1L, 255L));
    };
    return 0xFF000000u | byte(x) << 16 | byte(y) << 8 | byte(z);
}

} // namespace

bool image_is_gray(const image_t &image) {
    for (const uint32_t p : image.pixels) {
        const int r = channel(p, 16);
        const int g = channel(p, 8);
        const int b = channel(p, 0);
        if (std::abs(r - g) > 2 || std::abs(g - b) > 2 || std::abs(r - b) > 2) return false;
    }
    return true;
}

image_t normal_map_from_heights(const image_t &heights, const float multiplier) {
    image_t out;
    out.width = heights.width;
    out.height = heights.height;
    const size_t count = static_cast<size_t>(heights.width) * heights.height;
    if (count == 0 || heights.pixels.size() != count) return out;

    // heights in texels, from the average of the channels
    const float depth = BUMP_DEPTH_PER_1024_TEXELS / 1024.0f * std::sqrt(static_cast<float>(heights.width) * static_cast<float>(heights.height)) *
                        multiplier;
    std::vector<float> h(count);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t p = heights.pixels[i];
        h[i] = static_cast<float>(channel(p, 16) + channel(p, 8) + channel(p, 0)) / (3.0f * 255.0f) * depth;
    }

    out.pixels.resize(count);
    const uint32_t w = heights.width;
    const uint32_t ht = heights.height;
    for (uint32_t y = 0; y < ht; ++y) {
        const size_t up = static_cast<size_t>(y == 0 ? ht - 1 : y - 1) * w;
        const size_t down = static_cast<size_t>(y + 1 == ht ? 0 : y + 1) * w;
        const size_t row = static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t left = x == 0 ? w - 1 : x - 1;
            const uint32_t right = x + 1 == w ? 0 : x + 1;
            // the surface rises by these many texels per texel to the right and per texel up (rows go down)
            const float slope_x = (h[row + right] - h[row + left]) * 0.5f;
            const float slope_up = (h[up + x] - h[down + x]) * 0.5f;
            out.pixels[row + x] = encode(-slope_x, -slope_up, 1.0f);
        }
    }
    return out;
}

image_t normal_map_from_normals(const image_t &normals, const float multiplier) {
    image_t out;
    out.width = normals.width;
    out.height = normals.height;
    out.pixels.resize(normals.pixels.size());
    for (size_t i = 0; i < normals.pixels.size(); ++i) {
        const uint32_t p = normals.pixels[i];
        const float x = (static_cast<float>(channel(p, 16)) - 128.0f) / 127.0f * multiplier;
        const float y = (static_cast<float>(channel(p, 8)) - 128.0f) / 127.0f * multiplier;
        const float z = (static_cast<float>(channel(p, 0)) - 128.0f) / 127.0f;
        out.pixels[i] = encode(x, y, z);
    }
    return out;
}

} // namespace openrast
