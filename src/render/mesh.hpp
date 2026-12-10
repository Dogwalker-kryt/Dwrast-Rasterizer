#pragma once

#include "../obj_parser/obj_parser.h"
#include <cstddef>
#include <cstdint>
#include <vector>

/**
 * @brief indexed triangle mesh ready for rendering, built once from an obj_model
 * @note every render vertex is a unique (position, normal) pair, so vertexes on hard edges get split
 * @note triangles are wound so their geometric normal agrees with the vertex normals,
 *       counter clockwise = front side, which makes back face culling work for any closed model
 */
struct mesh_t {
    std::vector<vec3f_t> positions;     // per vertex, model space
    std::vector<vec3f_t> normals;       // per vertex, unit length, model space
    std::vector<vec3f_t> colors;        // per vertex, rgb in [0, 1]
    std::vector<uint32_t> indexes;      // 3 per triangle

    std::vector<vec3f_t> face_normals;  // per triangle, unit length, (0, 0, 0) for degenerate triangles
    std::vector<vec3f_t> face_colors;   // per triangle, average of its corners

    bool uniform_color = true;          // every vertex has the same color, shaders can skip interpolating it
    vec3f_t uniform_rgb = {1.0f, 1.0f, 1.0f};

    size_t file_normal_corners = 0;     // corners that use a vn from the file
    size_t computed_normal_corners = 0; // corners whose normal got computed from the faces around them
    size_t reoriented_triangles = 0;    // triangles that got flipped to agree with their neighbours

    size_t triangle_count() const { return indexes.size() / 3; }
    size_t vertex_count() const { return positions.size(); }
};

/**
 * @brief fan triangulates the faces, picks a normal for every corner and merges equal corners into shared vertexes
 * @param crease_angle radians, corners without a vn from the file average the normals of the faces around them
 *        that are within this angle of their own face, so a cube keeps hard edges and a sphere gets smooth
 * @return false when out of memory
 */
bool mesh_build(const obj_model *model, float crease_angle, mesh_t *mesh);
