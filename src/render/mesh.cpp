#include "mesh.hpp"
#include <cmath>
#include <cstring>
#include <new>
#include <utility>

namespace {

constexpr uint32_t NONE = UINT32_MAX;

struct corner_t {
    uint32_t v;
    uint32_t vn;
};

vec3f_t add(const vec3f_t a, const vec3f_t b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
vec3f_t sub(const vec3f_t a, const vec3f_t b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
vec3f_t scale(const vec3f_t a, const float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(const vec3f_t a, const vec3f_t b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

vec3f_t cross(const vec3f_t a, const vec3f_t b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

/**
 * @return v scaled to length 1, or (0, 0, 0) if it has no length or isnt finite
 */
vec3f_t normalized_or_zero(const vec3f_t v) {
    const float length = std::sqrt(dot(v, v));
    if (!(length > 0.0f) || !std::isfinite(length)) return {0.0f, 0.0f, 0.0f};
    return scale(v, 1.0f / length);
}

bool same_bits(const vec3f_t a, const vec3f_t b) {
    return std::memcmp(&a, &b, sizeof(vec3f_t)) == 0;
}

vec3f_t color_to_rgb(const color_t color) {
    return {
        static_cast<float>((color >> 16) & 0xFF) / 255.0f,
        static_cast<float>((color >> 8) & 0xFF) / 255.0f,
        static_cast<float>(color & 0xFF) / 255.0f
    };
}

vec3f_t model_position(const obj_model *model, const uint32_t v) {
    const vec4f_t p = model->vertexes[v].pos;
    return {p.x, p.y, p.z};
}

/**
 * @brief triangles around every position as one flat list: the ones touching position v are
 *        triangles[start[v]] to triangles[start[v + 1] - 1]
 */
struct incidence_t {
    std::vector<uint32_t> start;
    std::vector<uint32_t> triangles;
};

incidence_t build_incidence(const std::vector<corner_t> &corners, const size_t position_count) {
    incidence_t inc;
    inc.start.assign(position_count + 1, 0);
    for (const corner_t &c : corners) inc.start[c.v + 1]++;
    for (size_t i = 0; i < position_count; ++i) inc.start[i + 1] += inc.start[i];

    inc.triangles.resize(corners.size());
    std::vector<uint32_t> fill(inc.start.begin(), inc.start.end() - 1);
    for (size_t i = 0; i < corners.size(); ++i) inc.triangles[fill[corners[i].v]++] = static_cast<uint32_t>(i / 3);
    return inc;
}

bool is_degenerate(const corner_t *c) {
    return c[0].v == c[1].v || c[1].v == c[2].v || c[0].v == c[2].v;
}

/**
 * @brief the one other triangle with an edge between positions a and b
 * @param same_direction set to true when that triangle also goes a -> b, which means the two disagree about the front
 * @return NONE for border edges and edges shared by more than 2 triangles
 */
uint32_t edge_neighbour(const std::vector<corner_t> &corners, const incidence_t &inc, const uint32_t t,
                        const uint32_t a, const uint32_t b, bool *same_direction) {
    uint32_t found = NONE;
    int count = 0;

    for (uint32_t k = inc.start[a]; k < inc.start[a + 1]; ++k) {
        const uint32_t u = inc.triangles[k];
        const corner_t *c = &corners[static_cast<size_t>(u) * 3];
        if (u == t || is_degenerate(c)) continue;

        for (int i = 0; i < 3; ++i) {
            if (c[i].v != a) continue;
            if (c[(i + 1) % 3].v == b || c[(i + 2) % 3].v == b) {
                *same_direction = c[(i + 1) % 3].v == b;
                found = u;
                ++count;
            }
        }
    }

    return count == 1 ? found : NONE;
}

/**
 * @brief flips triangles so that neighbours agree on which side is the front. every connected piece keeps the
 *        side that most of its area already had, so consistently wound meshes stay exactly as they are
 * @return how many triangles got flipped
 */
size_t orient_consistently(const obj_model *model, std::vector<corner_t> &corners, const incidence_t &inc) {
    const size_t triangle_count = corners.size() / 3;
    std::vector<uint8_t> flip(triangle_count, 0);
    std::vector<uint8_t> visited(triangle_count, 0);
    std::vector<uint32_t> piece;
    size_t flipped = 0;

    for (size_t seed = 0; seed < triangle_count; ++seed) {
        if (visited[seed] || is_degenerate(&corners[seed * 3])) continue;

        // breadth first through shared edges, piece doubles as the queue
        piece.clear();
        piece.push_back(static_cast<uint32_t>(seed));
        visited[seed] = 1;

        for (size_t next = 0; next < piece.size(); ++next) {
            const uint32_t t = piece[next];
            const corner_t *c = &corners[static_cast<size_t>(t) * 3];

            for (int e = 0; e < 3; ++e) {
                bool same_direction = false;
                const uint32_t u = edge_neighbour(corners, inc, t, c[e].v, c[(e + 1) % 3].v, &same_direction);
                if (u == NONE || visited[u]) continue;

                // as wound in the file they agree when they run along the shared edge in opposite directions
                flip[u] = flip[t] ^ static_cast<uint8_t>(same_direction);
                visited[u] = 1;
                piece.push_back(u);
            }
        }

        double kept_area = 0.0;
        double flipped_area = 0.0;
        for (const uint32_t t : piece) {
            const corner_t *c = &corners[static_cast<size_t>(t) * 3];
            const vec3f_t p0 = model_position(model, c[0].v);
            const vec3f_t n = cross(sub(model_position(model, c[1].v), p0), sub(model_position(model, c[2].v), p0));
            (flip[t] ? flipped_area : kept_area) += std::sqrt(dot(n, n));
        }

        const uint8_t invert = flipped_area > kept_area;
        for (const uint32_t t : piece) {
            if (!(flip[t] ^ invert)) continue;
            std::swap(corners[static_cast<size_t>(t) * 3 + 1], corners[static_cast<size_t>(t) * 3 + 2]);
            ++flipped;
        }
    }

    return flipped;
}

} // namespace

bool mesh_build(const obj_model *model, const float crease_angle, mesh_t *mesh) try {
    *mesh = mesh_t{};
    const size_t position_count = model->vertex_count;

    // fan triangulate, 3 corners per triangle
    std::vector<corner_t> corners;
    {
        size_t triangle_count = 0;
        for (size_t f = 0; f < model->face_count; ++f) triangle_count += model->faces[f].count - 2;
        corners.reserve(triangle_count * 3);
    }

    for (size_t f = 0; f < model->face_count; ++f) {
        const obj_face *face = &model->faces[f];
        for (size_t k = 1; k + 1 < face->count; ++k) {
            corners.push_back({face->indexes[0].v, face->indexes[0].vn});
            corners.push_back({face->indexes[k].v, face->indexes[k].vn});
            corners.push_back({face->indexes[k + 1].v, face->indexes[k + 1].vn});
        }
    }

    const size_t triangle_count = corners.size() / 3;
    const incidence_t inc = build_incidence(corners, position_count);

    // some files mix up the winding, which would break computed normals and back face culling
    mesh->reoriented_triangles = orient_consistently(model, corners, inc);

    // the length of the cross product is twice the area, so summing these weights neighbours by size
    std::vector<vec3f_t> area_normals(triangle_count);
    mesh->face_normals.resize(triangle_count);

    for (size_t t = 0; t < triangle_count; ++t) {
        const vec3f_t p0 = model_position(model, corners[t * 3 + 0].v);
        const vec3f_t p1 = model_position(model, corners[t * 3 + 1].v);
        const vec3f_t p2 = model_position(model, corners[t * 3 + 2].v);
        area_normals[t] = cross(sub(p1, p0), sub(p2, p0));
        mesh->face_normals[t] = normalized_or_zero(area_normals[t]);
    }

    // one normal per corner
    const float cos_crease = std::cos(crease_angle);
    std::vector<vec3f_t> corner_normals(corners.size());

    for (size_t i = 0; i < corners.size(); ++i) {
        const corner_t c = corners[i];
        const size_t t = i / 3;

        if (c.vn != OBJ_IDX_NONE) {
            const vec3f_t n = normalized_or_zero(model->normals[c.vn]);
            if (dot(n, n) > 0.0f) {
                corner_normals[i] = n;
                mesh->file_normal_corners++;
                continue;
            }
        }

        // smooth normal from the faces around this position that dont bend away more than the crease angle
        const vec3f_t own = mesh->face_normals[t];
        vec3f_t sum = {0.0f, 0.0f, 0.0f};
        for (uint32_t k = inc.start[c.v]; k < inc.start[c.v + 1]; ++k) {
            const uint32_t other = inc.triangles[k];
            if (dot(own, mesh->face_normals[other]) >= cos_crease) sum = add(sum, area_normals[other]);
        }

        vec3f_t n = normalized_or_zero(sum);
        if (dot(n, n) == 0.0f) n = own;
        corner_normals[i] = n;
        mesh->computed_normal_corners++;
    }

    // wind every triangle so its geometric normal points the same way as its vertex normals
    for (size_t t = 0; t < triangle_count; ++t) {
        const vec3f_t normal_sum = add(add(corner_normals[t * 3], corner_normals[t * 3 + 1]), corner_normals[t * 3 + 2]);
        if (dot(area_normals[t], normal_sum) >= 0.0f) continue;

        std::swap(corners[t * 3 + 1], corners[t * 3 + 2]);
        std::swap(corner_normals[t * 3 + 1], corner_normals[t * 3 + 2]);
        mesh->face_normals[t] = scale(mesh->face_normals[t], -1.0f);
    }

    // merge corners with the same position and normal, every position keeps a chain of its render vertexes
    std::vector<uint32_t> chain_head(position_count, NONE);
    std::vector<uint32_t> chain_next;

    mesh->indexes.reserve(corners.size());
    mesh->positions.reserve(position_count);
    mesh->normals.reserve(position_count);
    mesh->colors.reserve(position_count);
    chain_next.reserve(position_count);

    for (size_t i = 0; i < corners.size(); ++i) {
        const uint32_t v = corners[i].v;
        const vec3f_t n = corner_normals[i];

        uint32_t found = chain_head[v];
        while (found != NONE && !same_bits(mesh->normals[found], n)) found = chain_next[found];

        if (found == NONE) {
            found = static_cast<uint32_t>(mesh->positions.size());
            mesh->positions.push_back(model_position(model, v));
            mesh->normals.push_back(n);
            mesh->colors.push_back(color_to_rgb(model->vertexes[v].color));
            chain_next.push_back(chain_head[v]);
            chain_head[v] = found;
        }

        mesh->indexes.push_back(found);
    }

    mesh->face_colors.resize(triangle_count);
    for (size_t t = 0; t < triangle_count; ++t) {
        const vec3f_t sum = add(add(mesh->colors[mesh->indexes[t * 3]], mesh->colors[mesh->indexes[t * 3 + 1]]),
                                mesh->colors[mesh->indexes[t * 3 + 2]]);
        mesh->face_colors[t] = scale(sum, 1.0f / 3.0f);
    }

    if (!mesh->colors.empty()) {
        mesh->uniform_rgb = mesh->colors[0];
        for (const vec3f_t &c : mesh->colors) {
            if (!same_bits(c, mesh->uniform_rgb)) {
                mesh->uniform_color = false;
                break;
            }
        }
    }

    return true;

} catch (const std::bad_alloc &) {
    *mesh = mesh_t{};
    return false;
}
