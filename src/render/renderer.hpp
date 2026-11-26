#pragma once

#include "../rasterizer/Framebuffer/Framebuffer.hpp"
#include "camera.hpp"
#include "mesh.hpp"
#include <cstdint>
#include <vector>

enum shade_mode_t : uint8_t {
    SHADE_FLAT,    // one color per triangle
    SHADE_SMOOTH,  // per pixel lighting with interpolated normals
    SHADE_NORMALS, // view space normals as colors
    SHADE_MODE_COUNT
};

const char *shade_mode_name(shade_mode_t mode);

/**
 * @return false if name isnt one of "flat", "smooth", "normals"
 */
bool shade_mode_parse(const char *name, shade_mode_t *mode);

struct render_settings_t {
    shade_mode_t shade = SHADE_SMOOTH;
    bool cull_backfaces = false; // only correct for closed models, open ones get holes where you see their back
};

/**
 * @brief per vertex buffers, kept between frames so rendering doesnt allocate every frame
 */
struct render_scratch_t {
    std::vector<vec4f_t> clip;      // clip space position
    std::vector<vec4f_t> screen;    // x and y in pixels, NDC depth, 1 / w. only set when in front of the near plane
    std::vector<vec3f_t> normals;   // view space, only set when the shade mode needs them
    std::vector<uint16_t> outcodes; // clip planes the vertex is outside of
};

/**
 * @brief transforms, clips, lights and rasterizes every triangle of mesh
 * @param db same size as fb, gets depth tested against, clear both before the first mesh of a frame
 */
void render_mesh(dwrast::FB2 *fb, dwrast::DB *db, const mesh_t *mesh, const mat4f_t *model_matrix,
                 const camera_t *camera, const render_settings_t *settings, render_scratch_t *scratch);
