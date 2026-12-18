/**
 * @file
 * @brief building textures and their mip levels
 */

#include "texture.hpp"
#include <algorithm>

namespace openrast {

namespace {

uint32_t average4(const uint32_t a, const uint32_t b, const uint32_t c, const uint32_t d) {
    uint32_t out = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        const uint32_t sum = ((a >> shift) & 0xFF) + ((b >> shift) & 0xFF) + ((c >> shift) & 0xFF) + ((d >> shift) & 0xFF);
        out |= ((sum + 2) / 4) << shift;
    }
    return out;
}

/**
 * @brief 2 x 2 texels into 1, for even sizes (a size of 1 stays 1, the clamp repeats the texel)
 */
void downsample_even(const uint32_t *src, const uint32_t sw, const uint32_t sh, uint32_t *dst, const uint32_t dw, const uint32_t dh) {
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t y0 = std::min(y * 2, sh - 1);
        const uint32_t y1 = std::min(y * 2 + 1, sh - 1);
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t x0 = std::min(x * 2, sw - 1);
            const uint32_t x1 = std::min(x * 2 + 1, sw - 1);
            dst[static_cast<size_t>(y) * dw + x] = average4(src[static_cast<size_t>(y0) * sw + x0], src[static_cast<size_t>(y0) * sw + x1],
                                                            src[static_cast<size_t>(y1) * sw + x0], src[static_cast<size_t>(y1) * sw + x1]);
        }
    }
}

/**
 * @brief the source texels one destination texel covers along one axis and how much of each
 */
struct box_taps_t {
    uint32_t first;
    int count;
    float weight[4];
};

/**
 * @brief s texels shrink to d: texel i covers [i * s / d, (i + 1) * s / d), weighted by how much of each texel is inside.
 *        with d = s / 2 rounded down that is at most 3 texels
 */
std::vector<box_taps_t> box_taps(const uint32_t s, const uint32_t d) {
    std::vector<box_taps_t> taps(d);
    for (uint32_t i = 0; i < d; ++i) {
        // in units of 1 / d texel everything is integer
        const uint64_t start = static_cast<uint64_t>(i) * s;
        const uint64_t end = start + s;
        box_taps_t &t = taps[i];
        t.first = static_cast<uint32_t>(start / d);
        t.count = 0;
        for (uint64_t j = t.first; j * d < end && t.count < 4; ++j) {
            const uint64_t covered = std::min(end, (j + 1) * d) - std::max(start, j * d);
            t.weight[t.count++] = static_cast<float>(covered) / static_cast<float>(s);
        }
    }
    return taps;
}

/**
 * @brief area weighted box filter for odd sizes, where 2 x 2 blocks would leave out the last row or column
 */
void downsample_box(const uint32_t *src, const uint32_t sw, const uint32_t sh, uint32_t *dst, const uint32_t dw, const uint32_t dh) {
    const std::vector<box_taps_t> xs = box_taps(sw, dw);
    const std::vector<box_taps_t> ys = box_taps(sh, dh);

    for (uint32_t y = 0; y < dh; ++y) {
        const box_taps_t &ty = ys[y];
        for (uint32_t x = 0; x < dw; ++x) {
            const box_taps_t &tx = xs[x];
            float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (int j = 0; j < ty.count; ++j) {
                const uint32_t *row = src + static_cast<size_t>(ty.first + j) * sw + tx.first;
                for (int i = 0; i < tx.count; ++i) {
                    const float weight = ty.weight[j] * tx.weight[i];
                    for (int c = 0; c < 4; ++c) sum[c] += weight * static_cast<float>((row[i] >> (c * 8)) & 0xFF);
                }
            }

            uint32_t out = 0;
            for (int c = 0; c < 4; ++c) out |= std::min(static_cast<uint32_t>(sum[c] + 0.5f), 255u) << (c * 8);
            dst[static_cast<size_t>(y) * dw + x] = out;
        }
    }
}

} // namespace

texture_t texture_build(const image_t &image) {
    // the samplers index level 0 without checks, it must have a texel
    if (image.width == 0 || image.height == 0 || image.pixels.size() != static_cast<size_t>(image.width) * image.height) {
        return texture_white();
    }

    texture_t texture;
    texture.width = image.width;
    texture.height = image.height;

    size_t total = 0;
    uint32_t w = image.width;
    uint32_t h = image.height;
    for (;;) {
        texture.level_offset[texture.levels] = static_cast<int32_t>(total);
        texture.level_width[texture.levels] = static_cast<int32_t>(w);
        texture.level_height[texture.levels] = static_cast<int32_t>(h);
        texture.levels++;
        total += static_cast<size_t>(w) * h;
        if ((w == 1 && h == 1) || texture.levels == TEXTURE_MAX_LEVELS) break;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }

    texture.texels.resize(total);
    std::copy(image.pixels.begin(), image.pixels.end(), texture.texels.begin());

    for (int level = 1; level < texture.levels; ++level) {
        const uint32_t *src = &texture.texels[static_cast<size_t>(texture.level_offset[level - 1])];
        uint32_t *dst = &texture.texels[static_cast<size_t>(texture.level_offset[level])];
        const uint32_t sw = static_cast<uint32_t>(texture.level_width[level - 1]);
        const uint32_t sh = static_cast<uint32_t>(texture.level_height[level - 1]);
        const uint32_t dw = static_cast<uint32_t>(texture.level_width[level]);
        const uint32_t dh = static_cast<uint32_t>(texture.level_height[level]);

        const bool even = (sw == 1 || sw % 2 == 0) && (sh == 1 || sh % 2 == 0);
        if (even) {
            downsample_even(src, sw, sh, dst, dw, dh);
        } else {
            downsample_box(src, sw, sh, dst, dw, dh);
        }
    }

    return texture;
}

texture_t texture_white() {
    image_t white;
    white.width = 1;
    white.height = 1;
    white.pixels = {0xFFFFFFFFu};
    return texture_build(white);
}

texture_t texture_flat_normal() {
    image_t flat;
    flat.width = 1;
    flat.height = 1;
    flat.pixels = {0xFF8080FFu};
    return texture_build(flat);
}

} // namespace openrast
