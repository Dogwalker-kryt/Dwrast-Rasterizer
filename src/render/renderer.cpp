#include "renderer.hpp"
#include "shading.hpp"
#include "../rasterizer/simd/triangle_shaded_avx2.hpp"
#include <cmath>
#include <cstring>

using dwrast::simd::pixel_rect_t;
using dwrast::simd::raster_triangle_t;

const char *shade_mode_name(const shade_mode_t mode) {
    switch (mode) {
        case SHADE_FLAT: return "flat";
        case SHADE_SMOOTH: return "smooth";
        case SHADE_NORMALS: return "normals";
        default: return "?";
    }
}

bool shade_mode_parse(const char *name, shade_mode_t *mode) {
    for (int i = 0; i < SHADE_MODE_COUNT; ++i) {
        if (std::strcmp(name, shade_mode_name(static_cast<shade_mode_t>(i))) == 0) {
            *mode = static_cast<shade_mode_t>(i);
            return true;
        }
    }
    return false;
}

namespace {

enum outcode_bits : uint16_t {
    OUT_LEFT = 1 << 0,
    OUT_RIGHT = 1 << 1,
    OUT_BOTTOM = 1 << 2,
    OUT_TOP = 1 << 3,
    OUT_NEAR = 1 << 4,
    OUT_FAR = 1 << 5,
    OUT_GUARD_LEFT = 1 << 6,
    OUT_GUARD_RIGHT = 1 << 7,
    OUT_GUARD_BOTTOM = 1 << 8,
    OUT_GUARD_TOP = 1 << 9,
};

// all 3 vertexes outside the same one of these planes = the triangle cant be visible
constexpr uint16_t REJECT_MASK = OUT_LEFT | OUT_RIGHT | OUT_BOTTOM | OUT_TOP | OUT_NEAR | OUT_FAR;

// any vertex outside one of these = the triangle has to be clipped before it can be rasterized
constexpr uint16_t CLIP_MASK = OUT_NEAR | OUT_GUARD_LEFT | OUT_GUARD_RIGHT | OUT_GUARD_BOTTOM | OUT_GUARD_TOP;
constexpr uint16_t CLIP_PLANES[] = {OUT_NEAR, OUT_GUARD_LEFT, OUT_GUARD_RIGHT, OUT_GUARD_BOTTOM, OUT_GUARD_TOP};

// vertexes can be this many half viewports away from the center before the triangle gets clipped against
// the guard band. triangles poking a bit out of the screen skip clipping, huge ones keep the edge math precise
constexpr float GUARD_BAND = 4.0f;

// a triangle clipped by all 5 planes has at most 3 + 5 corners
constexpr int MAX_CLIPPED_VERTEXES = 9;

__always_inline uint16_t compute_outcode(const vec4f_t c) {
    const float guard = GUARD_BAND * c.w;
    uint16_t code = 0;
    if (c.x < -c.w) code |= OUT_LEFT;
    if (c.x > c.w) code |= OUT_RIGHT;
    if (c.y < -c.w) code |= OUT_BOTTOM;
    if (c.y > c.w) code |= OUT_TOP;
    if (c.z < -c.w) code |= OUT_NEAR;
    if (c.z > c.w) code |= OUT_FAR;
    if (c.x < -guard) code |= OUT_GUARD_LEFT;
    if (c.x > guard) code |= OUT_GUARD_RIGHT;
    if (c.y < -guard) code |= OUT_GUARD_BOTTOM;
    if (c.y > guard) code |= OUT_GUARD_TOP;
    return code;
}

/**
 * @return >= 0 when p is on the visible side of plane
 */
__always_inline float plane_distance(const uint16_t plane, const vec4f_t p) {
    switch (plane) {
        case OUT_NEAR: return p.z + p.w;
        case OUT_GUARD_LEFT: return p.x + GUARD_BAND * p.w;
        case OUT_GUARD_RIGHT: return GUARD_BAND * p.w - p.x;
        case OUT_GUARD_BOTTOM: return p.y + GUARD_BAND * p.w;
        default: return GUARD_BAND * p.w - p.y;
    }
}

struct mat3f_t {
    float m[3][3];
};

__always_inline vec3f_t mat3f_mul_vec3f(const mat3f_t &mat, const vec3f_t v) {
    return {
        mat.m[0][0] * v.x + mat.m[0][1] * v.y + mat.m[0][2] * v.z,
        mat.m[1][0] * v.x + mat.m[1][1] * v.y + mat.m[1][2] * v.z,
        mat.m[2][0] * v.x + mat.m[2][1] * v.y + mat.m[2][2] * v.z
    };
}

/**
 * @brief everything the triangle stage needs for one frame
 */
struct frame_t {
    dwrast::FB2 *fb;
    dwrast::DB *db;
    const mesh_t *mesh;
    const render_scratch_t *scratch;
    mat3f_t normal_matrix; // model space -> view space, without the scale
    light_t light;
    float half_width;
    float half_heigth;
    bool cull_backfaces;
};

/**
 * @return x and y in pixels snapped to the subpixel grid, NDC depth, 1 / w
 */
__always_inline vec4f_t project_to_screen(const vec4f_t c, const float half_width, const float half_heigth) {
    const float inv_w = 1.0f / c.w;
    return {
        dwrast::simd::snap_to_subpixel((c.x * inv_w + 1.0f) * half_width),
        dwrast::simd::snap_to_subpixel((1.0f - c.y * inv_w) * half_heigth),
        c.z * inv_w,
        inv_w
    };
}

void transform_vertexes(const frame_t &frame, const mat4f_t &mvp, const bool need_normals, render_scratch_t *scratch, const size_t first, const size_t last) {
    const vec3f_t *positions = frame.mesh->positions.data();
    const vec3f_t *normals = frame.mesh->normals.data();

    for (size_t i = first; i < last; ++i) {
        const vec3f_t p = positions[i];
        const vec4f_t c = mat4f_mul_vec4f(&mvp, {p.x, p.y, p.z, 1.0f});
        const uint16_t code = compute_outcode(c);

        scratch->clip[i] = c;
        scratch->outcodes[i] = code;
        if (!(code & OUT_NEAR)) scratch->screen[i] = project_to_screen(c, frame.half_width, frame.half_heigth);
        if (need_normals) scratch->normals[i] = mat3f_mul_vec3f(frame.normal_matrix, normals[i]);
    }
}

// a policy says which varyings a shade mode needs and builds its shader

struct flat_policy_t {
    static constexpr int N = 0;

    __always_inline void load(const frame_t &, uint32_t, float, float *) const {}
    __always_inline void copy(const float *, float, float *) const {}

    __always_inline flat_shader_t shader(const frame_t &frame, const size_t triangle, const float facing) const {
        const vec3f_t n = mat3f_mul_vec3f(frame.normal_matrix, frame.mesh->face_normals[triangle]);
        const vec3f_t normal = {n.x * facing, n.y * facing, n.z * facing};

        const color_t color = rgb_to_color(shade_scalar(frame.light, normal, frame.mesh->face_colors[triangle]));
        return {_mm256_set1_epi32(static_cast<int>(color))};
    }
};

template <bool VertexColor>
struct smooth_policy_t {
    static constexpr int N = phong_shader_t<VertexColor>::VARYINGS;
    phong_shader_t<VertexColor> phong;

    __always_inline void load(const frame_t &frame, const uint32_t vertex, const float facing, float *out) const {
        const vec3f_t n = frame.scratch->normals[vertex];
        out[0] = n.x * facing;
        out[1] = n.y * facing;
        out[2] = n.z * facing;
        if constexpr (VertexColor) {
            const vec3f_t c = frame.mesh->colors[vertex];
            out[3] = c.x;
            out[4] = c.y;
            out[5] = c.z;
        }
    }

    __always_inline void copy(const float *var, const float facing, float *out) const {
        out[0] = var[0] * facing;
        out[1] = var[1] * facing;
        out[2] = var[2] * facing;
        for (int i = 3; i < N; ++i) out[i] = var[i];
    }

    __always_inline const phong_shader_t<VertexColor> &shader(const frame_t &, size_t, float) const { return phong; }
};

struct normals_policy_t {
    static constexpr int N = normal_shader_t::VARYINGS;
    normal_shader_t normal_shader;

    __always_inline void load(const frame_t &frame, const uint32_t vertex, const float facing, float *out) const {
        const vec3f_t n = frame.scratch->normals[vertex];
        out[0] = n.x * facing;
        out[1] = n.y * facing;
        out[2] = n.z * facing;
    }

    __always_inline void copy(const float *var, const float facing, float *out) const {
        out[0] = var[0] * facing;
        out[1] = var[1] * facing;
        out[2] = var[2] * facing;
    }

    __always_inline const normal_shader_t &shader(const frame_t &, size_t, float) const { return normal_shader; }
};

template <int N>
struct clip_vertex_t {
    vec4f_t pos;
    float var[N > 0 ? N : 1];
};

/**
 * @brief sutherland hodgman, keeps the part of the polygon on the visible side of plane
 * @return vertex count of out
 */
template <int N>
int clip_polygon(const clip_vertex_t<N> *in, const int count, clip_vertex_t<N> *out, const uint16_t plane) {
    int out_count = 0;

    for (int i = 0; i < count; ++i) {
        const clip_vertex_t<N> &a = in[i];
        const clip_vertex_t<N> &b = in[i + 1 == count ? 0 : i + 1];
        const float da = plane_distance(plane, a.pos);
        const float db = plane_distance(plane, b.pos);
        const bool a_inside = da >= 0.0f;
        const bool b_inside = db >= 0.0f;

        if (a_inside) out[out_count++] = a;
        if (a_inside == b_inside) continue;

        // always go from the inside vertex to the outside one, so a neighbour sharing this edge gets the exact same point
        const clip_vertex_t<N> &inside = a_inside ? a : b;
        const clip_vertex_t<N> &outside = a_inside ? b : a;
        const float d_inside = a_inside ? da : db;
        const float d_outside = a_inside ? db : da;
        const float t = d_inside / (d_inside - d_outside);

        clip_vertex_t<N> &v = out[out_count++];
        v.pos = {
            inside.pos.x + (outside.pos.x - inside.pos.x) * t,
            inside.pos.y + (outside.pos.y - inside.pos.y) * t,
            inside.pos.z + (outside.pos.z - inside.pos.z) * t,
            inside.pos.w + (outside.pos.w - inside.pos.w) * t
        };
        for (int k = 0; k < N; ++k) v.var[k] = inside.var[k] + (outside.var[k] - inside.var[k]) * t;
    }

    return out_count;
}

template <int N>
__always_inline void set_raster_vertex(raster_triangle_t<N> &tri, const int k, const vec4f_t screen) {
    tri.x[k] = screen.x;
    tri.y[k] = screen.y;
    tri.z[k] = screen.z;
    tri.inv_w[k] = screen.w;
}


/**
 * @brief decides culling and facing for a screen space triangle, then fills it
 * @param var_source called as var_source(k, facing, float *out) to fill the varyings of corner k,
 *        facing is -1 when the back side is visible and normals have to be flipped, else 1
 */
template <typename Policy, typename VarSource>
__always_inline void shade_and_fill(const frame_t &frame, const Policy &policy, const pixel_rect_t &rect, const size_t triangle,
                                    const vec4f_t s0, const vec4f_t s1, const vec4f_t s2, VarSource var_source) {
    constexpr int N = Policy::N;

    const double area = dwrast::simd::triangle_area_exact(s0.x, s0.y, s1.x, s1.y, s2.x, s2.y);
    if (!(std::fabs(area) > 0.0)) return; // degenerate, or nan from a broken vertex

    // counter clockwise in NDC is the front, the y flip to screen space makes the front side negative
    const bool back = area > 0.0;
    if (back && frame.cull_backfaces) return;

    pixel_rect_t bounds;
    if (!dwrast::simd::triangle_pixel_bounds(s0.x, s0.y, s1.x, s1.y, s2.x, s2.y, rect, &bounds)) return;

    // seen from behind: light the side that faces the camera. a multiply instead of a branch,
    // facing is random per triangle and a branch would mispredict half the time
    const float facing = back ? -1.0f : 1.0f;

    raster_triangle_t<N> tri;
    set_raster_vertex(tri, 0, s0);
    set_raster_vertex(tri, 1, s1);
    set_raster_vertex(tri, 2, s2);
    if constexpr (N > 0) {
        for (int k = 0; k < 3; ++k) var_source(k, facing, tri.var[k]);
    }

    // the exact area is a multiple of 1/256, rounding it to float keeps it away from 0
    dwrast::simd::fill_triangle_shaded(frame.fb, frame.db, tri, static_cast<float>(area), bounds, policy.shader(frame, triangle, facing));
}

template <typename Policy>
void draw_clipped_triangle(const frame_t &frame, const Policy &policy, const pixel_rect_t &rect, const size_t triangle,
                           const uint32_t *corner, const uint16_t planes) {
    constexpr int N = Policy::N;
    clip_vertex_t<N> buffers[2][MAX_CLIPPED_VERTEXES];
    int count = 3;

    for (int k = 0; k < 3; ++k) {
        buffers[0][k].pos = frame.scratch->clip[corner[k]];
        policy.load(frame, corner[k], 1.0f, buffers[0][k].var);
    }

    int current = 0;
    for (const uint16_t plane : CLIP_PLANES) {
        if (!(planes & plane)) continue;
        count = clip_polygon<N>(buffers[current], count, buffers[current ^ 1], plane);
        current ^= 1;
        if (count < 3) return;
    }

    const clip_vertex_t<N> *poly = buffers[current];
    vec4f_t screen[MAX_CLIPPED_VERTEXES];
    for (int k = 0; k < count; ++k) screen[k] = project_to_screen(poly[k].pos, frame.half_width, frame.half_heigth);

    // the clipped polygon is convex, fan it out from its first corner
    for (int k = 1; k + 1 < count; ++k) {
        const int fan[3] = {0, k, k + 1};
        shade_and_fill(frame, policy, rect, triangle, screen[0], screen[k], screen[k + 1], [&](const int c, const float facing, float *out) {
            policy.copy(poly[fan[c]].var, facing, out);
        });
    }
}

template <typename Policy>
void draw_triangles(const frame_t &frame, const Policy &policy, const pixel_rect_t &rect, const size_t first, const size_t last) {
    const uint32_t *indexes = frame.mesh->indexes.data();
    const uint16_t *outcodes = frame.scratch->outcodes.data();
    const vec4f_t *screen = frame.scratch->screen.data();

    for (size_t t = first; t < last; ++t) {
        const uint32_t *corner = &indexes[t * 3];
        const uint16_t o0 = outcodes[corner[0]];
        const uint16_t o1 = outcodes[corner[1]];
        const uint16_t o2 = outcodes[corner[2]];

        if (o0 & o1 & o2 & REJECT_MASK) continue;

        const uint16_t any = o0 | o1 | o2;
        if (any & CLIP_MASK) {
            draw_clipped_triangle(frame, policy, rect, t, corner, any & CLIP_MASK);
            continue;
        }

        shade_and_fill(frame, policy, rect, t, screen[corner[0]], screen[corner[1]], screen[corner[2]], [&](const int c, const float facing, float *out) {
            policy.load(frame, corner[c], facing, out);
        });
    }
}

} // namespace

void render_mesh(dwrast::FB2 *fb, dwrast::DB *db, const mesh_t *mesh, const mat4f_t *model_matrix,
                 const camera_t *camera, const render_settings_t *settings, render_scratch_t *scratch) {
    const size_t vertex_count = mesh->vertex_count();
    if (mesh->triangle_count() == 0 || fb->width == 0 || fb->heigth == 0) return;

    const float aspect = static_cast<float>(fb->width) / static_cast<float>(fb->heigth);
    const mat4f_t model_view = mat4f_mul(camera_view(camera), *model_matrix);
    const mat4f_t mvp = mat4f_mul(camera_projection(camera, aspect), model_view);

    frame_t frame{};
    frame.fb = fb;
    frame.db = db;
    frame.mesh = mesh;
    frame.scratch = scratch;
    frame.light = default_light();
    frame.half_width = static_cast<float>(fb->width) * 0.5f;
    frame.half_heigth = static_cast<float>(fb->heigth) * 0.5f;
    frame.cull_backfaces = settings->cull_backfaces;

    // the model matrix only scales uniformly and the view only rotates, so the normal matrix is
    // the upper 3x3 with the scale divided out, normals stay unit length
    const float scale = std::sqrt(model_view.m[0][0] * model_view.m[0][0] + model_view.m[1][0] * model_view.m[1][0] + model_view.m[2][0] * model_view.m[2][0]);
    const float inv_scale = scale > 0.0f ? 1.0f / scale : 1.0f;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) frame.normal_matrix.m[r][c] = model_view.m[r][c] * inv_scale;
    }

    const bool need_normals = settings->shade != SHADE_FLAT;
    scratch->clip.resize(vertex_count);
    scratch->screen.resize(vertex_count);
    scratch->outcodes.resize(vertex_count);
    if (need_normals) scratch->normals.resize(vertex_count);

    transform_vertexes(frame, mvp, need_normals, scratch, 0, vertex_count);

    const pixel_rect_t rect = {0, 0, static_cast<int32_t>(fb->width) - 1, static_cast<int32_t>(fb->heigth) - 1};
    const size_t triangle_count = mesh->triangle_count();

    switch (settings->shade) {
        case SHADE_FLAT:
            draw_triangles(frame, flat_policy_t{}, rect, 0, triangle_count);
            break;

        case SHADE_SMOOTH:
            if (mesh->uniform_color) {
                draw_triangles(frame, smooth_policy_t<false>{phong_shader_t<false>(frame.light, mesh->uniform_rgb)}, rect, 0, triangle_count);
            } else {
                draw_triangles(frame, smooth_policy_t<true>{phong_shader_t<true>(frame.light, mesh->uniform_rgb)}, rect, 0, triangle_count);
            }
            break;

        case SHADE_NORMALS:
        default:
            draw_triangles(frame, normals_policy_t{}, rect, 0, triangle_count);
            break;
    }
}
