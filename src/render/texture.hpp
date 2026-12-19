#pragma once

/**
 * @file
 * @brief textures with all their mip levels in one array, laid out for the avx2 samplers
 */

#include "../image/image.hpp"
#include <cstdint>
#include <vector>

namespace openrast {

enum texture_filter_t : uint8_t {
    FILTER_NEAREST,   // the closest texel of the full size image, blocky up close and noisy far away
    FILTER_BILINEAR,  // 4 texels of the full size image blended, smooth up close, still noisy far away
    FILTER_TRILINEAR, // bilinear in the two mip levels that fit the pixel size, blended
    FILTER_ANISOTROPIC, // up to TEXTURE_MAX_ANISOTROPY trilinear samples along the pixel's footprint, sharp at
                        // grazing angles where trilinear blurs
    FILTER_COUNT
};

// the most trilinear samples anisotropic filtering takes for one pixel
constexpr int TEXTURE_MAX_ANISOTROPY = 16;

// a 16384 px wide image has 15 levels
constexpr int TEXTURE_MAX_LEVELS = 16;

/**
 * @brief an image and its mip chain, every level half as big as the one before down to 1 x 1
 * @note texels are packed ARGB, all levels in one array, level 0 first
 */
struct texture_t {
    uint32_t width = 0;
    uint32_t height = 0;
    int levels = 0;
    std::vector<uint32_t> texels;

    // per level, laid out for the sampler: two 8 lane registers hold all 16 levels
    alignas(32) int32_t level_offset[TEXTURE_MAX_LEVELS] = {};
    alignas(32) int32_t level_width[TEXTURE_MAX_LEVELS] = {};
    alignas(32) int32_t level_height[TEXTURE_MAX_LEVELS] = {};
};

/**
 * @brief copies the image and builds the mip levels with a 2 x 2 box filter
 * @note odd sizes round down, the last row or column of such a level only gets averaged with its neighbour
 */
texture_t texture_build(const image_t &image);

/**
 * @brief 1 x 1 white, for triangles without a texture in a textured mesh
 */
texture_t texture_white();

/**
 * @brief 1 x 1 flat normal map (128, 128, 255), for triangles without a normal map in a mesh with normal maps:
 *        it leaves their normals exactly as they are
 */
texture_t texture_flat_normal();

} // namespace openrast
