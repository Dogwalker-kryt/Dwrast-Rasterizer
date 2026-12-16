#pragma once

/**
 * @file
 * @brief mtl materials and the images they use
 */

#include "../image/image.hpp"
#include "../obj_parser/obj_parser.h"
#include <string>
#include <vector>

/**
 * @brief the part of an mtl material the renderer uses
 */
struct mtl_material_t {
    std::string name;
    vec3f_t diffuse = {1.0f, 1.0f, 1.0f}; // Kd
    std::string diffuse_map;              // map_Kd file name as written, / instead of \, empty = none
    vec2f_t uv_scale = {1.0f, 1.0f};      // map_Kd -s
    vec2f_t uv_offset = {0.0f, 0.0f};     // map_Kd -o
};

/**
 * @brief parses the text of an mtl file, unknown statements are skipped
 */
std::vector<mtl_material_t> mtl_parse(const std::string &text);

/**
 * @brief a material ready for mesh_build()
 */
struct material_t {
    vec3f_t diffuse = {1.0f, 1.0f, 1.0f};
    int image = -1; // index into material_library_t::images, -1 = no texture
    vec2f_t uv_scale = {1.0f, 1.0f};
    vec2f_t uv_offset = {0.0f, 0.0f};
};

/**
 * @brief the materials of one obj file: materials[i] is the one obj_model.material_names[i] refers to
 */
struct material_library_t {
    std::vector<material_t> materials;
    std::vector<image_t> images;           // every texture once, even when several materials use it
    std::vector<std::string> image_paths;  // where images[i] came from
};

/**
 * @brief finds path on disk, also when the case of some letters differs (models made on windows often get it wrong)
 * @return the path that exists, empty when there is none
 */
std::string find_file(const std::string &path);

/**
 * @brief reads the mtllib files of model and the textures they use, relative to the directory of obj_path
 * @param warnings missing or broken files, the materials affected fall back to white without texture
 * @return false only when out of memory
 */
bool materials_load(const char *obj_path, const obj_model *model, material_library_t *library, std::vector<std::string> *warnings);
