#pragma once

/**
 * @file
 * @brief renderer_t, which draws a mesh into a framebuffer, and its settings
 */

#include "../rasterizer/Framebuffer/Framebuffer.hpp"
#include "camera.hpp"
#include "mesh.hpp"
#include "../rasterizer/colors.h"
#include <cstdint>
#include <memory>

enum shade_mode_t : uint8_t {
    SHADE_FLAT,    // one color per triangle
    SHADE_SMOOTH,  // per pixel lighting with interpolated normals
    SHADE_NORMALS, // view space normals as colors
    SHADE_MODE_COUNT
};

const char *shade_mode_name(shade_mode_t mode);

/**
 * @return false if name isn't one of "flat", "smooth", "normals"
 */
bool shade_mode_parse(const char *name, shade_mode_t *mode);

const char *texture_filter_name(texture_filter_t filter);

/**
 * @return false if name isn't one of "nearest", "bilinear", "trilinear"
 */
bool texture_filter_parse(const char *name, texture_filter_t *filter);

struct render_settings_t {
    shade_mode_t shade = SHADE_SMOOTH;
    bool cull_backfaces = false; // only correct for closed models, open ones get holes where you see their back
    texture_filter_t filter = FILTER_TRILINEAR;
};

/**
 * @brief draws meshes, owns the worker threads and the buffers it reuses from frame to frame
 * @note with more than one thread the screen gets split into tiles: every thread first sorts a range of the
 *       triangles into the tiles they touch, then draws whole tiles. the image is bit for bit the same as
 *       with one thread, every pixel still sees the triangles in mesh order
 */
class renderer_t {
public:
    /**
     * @param threads 0 = one per physical core, see thread_pool_t::physical_cores()
     */
    explicit renderer_t(unsigned threads = 1);
    ~renderer_t();

    renderer_t(const renderer_t &) = delete;
    renderer_t &operator=(const renderer_t &) = delete;

    unsigned threads() const;

    /**
     * @brief transforms, clips, lights and rasterizes every triangle of mesh
     * @param db same size as fb, gets depth tested against
     * @param clear_color when set fb gets cleared to it and db to infinity first, faster than clearing them
     *        yourself because every thread clears its own tiles. without it they keep what they have
     */
    void render_mesh(openrast::FB2 *fb, openrast::DB *db, const mesh_t *mesh, const mat4f_t *model_matrix,
                     const camera_t *camera, const render_settings_t *settings, const color_t *clear_color);

private:
    struct state_t;
    std::unique_ptr<state_t> state_;
};
