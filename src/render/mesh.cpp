/**
 * @file
 * @brief mesh_build(): triangulation, consistent winding, normals with a crease angle, vertex deduplication, materials,
 *        textures and tangents for normal maps
 */

#include "mesh.hpp"
#include <cmath>
#include <cstring>
#include <new>
#include <utility>

namespace openrast {

namespace {

constexpr uint32_t NONE = UINT32_MAX;

struct corner_t {
    uint32_t v;
    uint32_t vn;
    uint32_t vt;
};

vec3f_t add(const vec3f_t a, const vec3f_t b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
vec3f_t sub(const vec3f_t a, const vec3f_t b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
vec3f_t scale(const vec3f_t a, const float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(const vec3f_t a, const vec3f_t b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

vec3f_t cross(const vec3f_t a, const vec3f_t b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

/**
 * @return v scaled to length 1, or (0, 0, 0) if it has no length or isn't finite
 */
vec3f_t normalized_or_zero(const vec3f_t v) {
    const float length = std::sqrt(dot(v, v));
    if (!(length > 0.0f) || !std::isfinite(length)) return {0.0f, 0.0f, 0.0f};
    return scale(v, 1.0f / length);
}

bool same_bits(const vec3f_t a, const vec3f_t b) {
    return std::memcmp(&a, &b, sizeof(vec3f_t)) == 0;
}

bool same_bits(const vec2f_t a, const vec2f_t b) {
    return std::memcmp(&a, &b, sizeof(vec2f_t)) == 0;
}

vec3f_t multiply(const vec3f_t a, const vec3f_t b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }

vec3f_t color_to_rgb(const color_t color) {
    return {
        static_cast<float>((color >> 16) & 0xFF) / 255.0f,
        static_cast<float>((color >> 8) & 0xFF) / 255.0f,
        static_cast<float>(color & 0xFF) / 255.0f
    };
}

vec3f_t model_position(const obj_model *model, const uint32_t v) {
    const vec4f_t p = model->vertices[v].pos;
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

/**
 * @brief the direction in which u grows on a triangle, and its handedness
 * @param uv in image space (v down)
 * @param face_normal unit, wound like the triangle
 * @param handedness +1 when up in the image (-v) is on the left of the tangent seen from the front, the usual case,
 *        -1 for a mirrored texture
 * @return the tangent scaled to the triangle's area, (0, 0, 0) when the texture coordinates don't span an area
 */
vec3f_t triangle_tangent(const vec3f_t p[3], const vec2f_t uv[3], const vec3f_t face_normal, float *handedness) {
    const vec3f_t e1 = sub(p[1], p[0]);
    const vec3f_t e2 = sub(p[2], p[0]);
    const float du1 = uv[1].x - uv[0].x;
    const float dv1 = uv[1].y - uv[0].y;
    const float du2 = uv[2].x - uv[0].x;
    const float dv2 = uv[2].y - uv[0].y;
    const float det = du1 * dv2 - du2 * dv1;
    *handedness = 1.0f;
    if (!(std::fabs(det) > 0.0f) || !std::isfinite(det)) return {0.0f, 0.0f, 0.0f};

    // dp/du and dp/dv from e1 = dp/du * du1 + dp/dv * dv1 and the same for e2
    const vec3f_t tangent = scale(sub(scale(e1, dv2), scale(e2, dv1)), 1.0f / det);
    const vec3f_t down = scale(sub(scale(e2, du1), scale(e1, du2)), 1.0f / det);
    if (dot(cross(face_normal, tangent), down) > 0.0f) *handedness = -1.0f;

    const float area = std::sqrt(dot(cross(e1, e2), cross(e1, e2)));
    const vec3f_t unit = normalized_or_zero(tangent);
    return std::isfinite(area) ? scale(unit, area) : vec3f_t{0.0f, 0.0f, 0.0f};
}

/**
 * @brief some direction at right angles to n, for vertices whose texture coordinates give none
 */
vec3f_t any_perpendicular(const vec3f_t n) {
    const vec3f_t axis = std::fabs(n.x) < 0.9f ? vec3f_t{1.0f, 0.0f, 0.0f} : vec3f_t{0.0f, 1.0f, 0.0f};
    const vec3f_t t = normalized_or_zero(cross(axis, n));
    return dot(t, t) > 0.0f ? t : vec3f_t{1.0f, 0.0f, 0.0f};
}

/**
 * @return true when every edge is shared by exactly two triangles that run along it in opposite directions and
 *         the front faces point out (the enclosed volume is positive)
 */
bool closed_and_outward(const obj_model *model, const std::vector<corner_t> &corners, const incidence_t &inc) {
    const size_t triangle_count = corners.size() / 3;
    double volume = 0.0;
    for (size_t t = 0; t < triangle_count; ++t) {
        const corner_t *c = &corners[t * 3];
        if (is_degenerate(c)) continue;
        for (int e = 0; e < 3; ++e) {
            bool same_direction = false;
            if (edge_neighbour(corners, inc, static_cast<uint32_t>(t), c[e].v, c[(e + 1) % 3].v, &same_direction) == NONE || same_direction) {
                return false;
            }
        }
        // 6 times the signed volume of the tetrahedron from the origin to the triangle
        const vec3f_t p0 = model_position(model, c[0].v);
        const vec3f_t n = cross(model_position(model, c[1].v), model_position(model, c[2].v));
        volume += static_cast<double>(p0.x) * n.x + static_cast<double>(p0.y) * n.y + static_cast<double>(p0.z) * n.z;
    }
    return triangle_count > 0 && volume > 0.0;
}

} // namespace

bool mesh_build(const obj_model *model, const material_library_t *library, const float crease_angle, mesh_t *mesh) try {
    *mesh = mesh_t{};
    const size_t position_count = model->vertex_count;

    // fan triangulate, 3 corners per triangle
    std::vector<corner_t> corners;
    std::vector<uint32_t> triangle_materials; // NONE = no material
    {
        size_t triangle_count = 0;
        for (size_t f = 0; f < model->face_count; ++f) triangle_count += model->faces[f].count - 2;
        corners.reserve(triangle_count * 3);
        triangle_materials.reserve(triangle_count);
    }

    const size_t material_count = library ? library->materials.size() : 0;
    for (size_t f = 0; f < model->face_count; ++f) {
        const obj_face *face = &model->faces[f];
        const uint32_t material = face->material < material_count ? face->material : NONE;
        for (size_t k = 1; k + 1 < face->count; ++k) {
            const obj_list_idx *a = &face->indexes[0];
            const obj_list_idx *b = &face->indexes[k];
            const obj_list_idx *c = &face->indexes[k + 1];
            corners.push_back({a->v, a->vn, a->vt});
            corners.push_back({b->v, b->vn, b->vt});
            corners.push_back({c->v, c->vn, c->vt});
            triangle_materials.push_back(material);
        }
    }

    // the image of a material, -1 for none, also for numbers the library has no image for
    const auto image_of = [library](const uint32_t material) {
        if (material == NONE) return -1;
        const int image = library->materials[material].image;
        return image >= 0 && static_cast<size_t>(image) < library->images.size() ? image : -1;
    };

    const auto normal_map_of = [library](const uint32_t material) {
        if (material == NONE) return -1;
        const int image = library->materials[material].normal_image;
        return image >= 0 && static_cast<size_t>(image) < library->images.size() ? image : -1;
    };

    // textures only when at least one triangle has one or a normal map, otherwise the mesh renders without.
    // tangents only with a normal map
    bool textured = false;
    bool normal_mapped = false;
    for (const uint32_t m : triangle_materials) {
        if (image_of(m) >= 0) textured = true;
        if (normal_map_of(m) >= 0) textured = normal_mapped = true;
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

        // smooth normal from the faces around this position that don't bend away more than the crease angle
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

    mesh->closed = closed_and_outward(model, corners, inc);

    // obj has v going up, images are stored from the top row down
    std::vector<vec2f_t> corner_uvs(textured ? corners.size() : 0, vec2f_t{0.0f, 0.0f});
    if (textured) {
        for (size_t i = 0; i < corners.size(); ++i) {
            const uint32_t material = triangle_materials[i / 3];
            if (corners[i].vt == OBJ_IDX_NONE || (image_of(material) < 0 && normal_map_of(material) < 0)) continue;
            const material_t &m = library->materials[material];
            const vec2f_t t = model->texcoords[corners[i].vt];
            corner_uvs[i] = {t.x * m.uv_scale.x + m.uv_offset.x, 1.0f - (t.y * m.uv_scale.y + m.uv_offset.y)};
        }
    }

    // with normal maps: the tangent of every triangle, weighted by its area, and its handedness. a mirrored
    // texture has the other handedness, its vertices can't be shared with the rest
    std::vector<vec3f_t> triangle_tangents(normal_mapped ? triangle_count : 0);
    std::vector<float> handedness(normal_mapped ? triangle_count : 0, 1.0f);
    for (size_t t = 0; t < triangle_tangents.size(); ++t) {
        const vec3f_t p[3] = {model_position(model, corners[t * 3].v), model_position(model, corners[t * 3 + 1].v),
                              model_position(model, corners[t * 3 + 2].v)};
        triangle_tangents[t] = triangle_tangent(p, &corner_uvs[t * 3], mesh->face_normals[t], &handedness[t]);
    }

    // merge corners with the same position, normal, uv, material and handedness, every position keeps a chain of its render vertices
    std::vector<uint32_t> chain_head(position_count, NONE);
    std::vector<uint32_t> chain_next;
    std::vector<uint32_t> vertex_materials;
    std::vector<float> vertex_handedness;

    mesh->indexes.reserve(corners.size());
    mesh->positions.reserve(position_count);
    mesh->normals.reserve(position_count);
    mesh->colors.reserve(position_count);
    chain_next.reserve(position_count);
    vertex_materials.reserve(position_count);
    if (textured) mesh->uvs.reserve(position_count);

    for (size_t i = 0; i < corners.size(); ++i) {
        const corner_t c = corners[i];
        const vec3f_t n = corner_normals[i];
        const uint32_t material = triangle_materials[i / 3];
        const material_t *m = material != NONE ? &library->materials[material] : nullptr;
        const vec2f_t uv = textured ? corner_uvs[i] : vec2f_t{0.0f, 0.0f};
        const float hand = normal_mapped ? handedness[i / 3] : 1.0f;

        uint32_t found = chain_head[c.v];
        while (found != NONE && !(same_bits(mesh->normals[found], n) && vertex_materials[found] == material &&
                                  (!textured || same_bits(mesh->uvs[found], uv)) && (!normal_mapped || vertex_handedness[found] == hand))) {
            found = chain_next[found];
        }

        if (found == NONE) {
            found = static_cast<uint32_t>(mesh->positions.size());
            const vec3f_t diffuse = m ? m->diffuse : vec3f_t{1.0f, 1.0f, 1.0f};
            mesh->positions.push_back(model_position(model, c.v));
            mesh->normals.push_back(n);
            mesh->colors.push_back(multiply(color_to_rgb(model->vertices[c.v].color), diffuse));
            if (textured) mesh->uvs.push_back(uv);
            vertex_materials.push_back(material);
            if (normal_mapped) vertex_handedness.push_back(hand);
            chain_next.push_back(chain_head[c.v]);
            chain_head[c.v] = found;
        }

        mesh->indexes.push_back(found);
    }

    if (textured) {
        mesh->textures.reserve(library->images.size() + 1);
        mesh->textures.push_back(texture_white());
        for (const image_t &image : library->images) mesh->textures.push_back(texture_build(image));

        mesh->triangle_textures.resize(triangle_count);
        for (size_t t = 0; t < triangle_count; ++t) mesh->triangle_textures[t] = static_cast<uint32_t>(image_of(triangle_materials[t]) + 1);
    }

    if (normal_mapped) {
        // the flat normal map last, for the triangles without one
        mesh->textures.push_back(texture_flat_normal());
        const uint32_t flat = static_cast<uint32_t>(mesh->textures.size() - 1);
        mesh->triangle_normal_maps.resize(triangle_count);
        for (size_t t = 0; t < triangle_count; ++t) {
            const int image = normal_map_of(triangle_materials[t]);
            mesh->triangle_normal_maps[t] = image >= 0 ? static_cast<uint32_t>(image + 1) : flat;
        }

        // the tangents of the triangles around every vertex, at right angles to its normal
        std::vector<vec3f_t> sums(mesh->positions.size(), vec3f_t{0.0f, 0.0f, 0.0f});
        for (size_t i = 0; i < mesh->indexes.size(); ++i) sums[mesh->indexes[i]] = add(sums[mesh->indexes[i]], triangle_tangents[i / 3]);
        mesh->tangents.resize(mesh->positions.size());
        for (size_t v = 0; v < mesh->positions.size(); ++v) {
            const vec3f_t n = mesh->normals[v];
            vec3f_t t = normalized_or_zero(sub(sums[v], scale(n, dot(n, sums[v]))));
            if (dot(t, t) == 0.0f) t = any_perpendicular(n);
            mesh->tangents[v] = {t.x, t.y, t.z, vertex_handedness[v]};
        }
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

bool mesh_load_obj(const char *path, mesh_t *mesh, std::vector<std::string> *warnings, std::string *error) {
    std::string unused_error;
    std::string &reason = error ? *error : unused_error;
    std::vector<std::string> unused_warnings;

    obj_model model{};
    if (!obj_load(path, &model)) {
        reason = model.error;
        obj_free(&model);
        return false;
    }

    material_library_t library;
    const bool built = materials_load(path, &model, &library, warnings ? warnings : &unused_warnings) &&
                       mesh_build(&model, &library, MESH_DEFAULT_CREASE_ANGLE, mesh);
    obj_free(&model);
    if (!built) reason = "out of memory while loading the model";
    return built;
}

} // namespace openrast
