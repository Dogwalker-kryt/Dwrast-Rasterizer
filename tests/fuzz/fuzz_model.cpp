/**
 * libFuzzer target: a flag byte, obj text, a NUL byte, mtl text. The model goes through mesh_build() and gets
 * rendered into a small framebuffer with 2 threads, the flags pick the shading, culling, filter, camera, lights and
 * shadows. Bump maps of the mtl text become normal maps made from the checkerboard, as heights or as normals.
 * Build and run with `make fuzz`, see the README.
 */
#include "../../src/render/camera.hpp"
#include "../../src/render/material.hpp"
#include "../../src/render/mesh.hpp"
#include "../../src/render/normal_map.hpp"
#include "../../src/render/renderer.hpp"
#include "../../src/render/shadow_map.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace openrast;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    const uint8_t flags = data[0];
    ++data; --size;
    const uint8_t *split = static_cast<const uint8_t *>(memchr(data, 0, size));
    const size_t obj_size = split ? static_cast<size_t>(split - data) : size;
    const std::string mtl = split ? std::string(reinterpret_cast<const char *>(split + 1), size - obj_size - 1) : std::string();

    obj_model model{};
    std::string obj(reinterpret_cast<const char *>(data), obj_size);
    obj.push_back('\n');
    FILE *file = fmemopen(obj.data(), obj.size(), "r");
    const bool parsed = obj_parse_file(file, &model);
    fclose(file);
    if (!parsed) { obj_free(&model); return 0; }

    // materials as materials_load() would make them, the textures come from one small checkerboard
    material_library_t library;
    const std::vector<mtl_material_t> parsed_mtl = mtl_parse(mtl);
    image_t checker;
    checker.width = 4; checker.height = 3;
    for (uint32_t i = 0; i < 12; ++i) checker.pixels.push_back(i % 2 ? 0xFFFFFFFFu : 0xFF203040u);
    library.images.push_back(checker);
    library.image_paths.push_back("checker");
    // the checkerboard as heights and as normals, with the multiplier of the first bump statement
    float multiplier = 1.0f;
    for (const mtl_material_t &p : parsed_mtl) {
        if (!p.bump_map.empty()) {
            multiplier = p.bump_multiplier;
            break;
        }
    }
    library.images.push_back(normal_map_from_heights(checker, multiplier));
    library.images.push_back(normal_map_from_normals(checker, multiplier));
    library.image_paths.push_back("checker heights");
    library.image_paths.push_back("checker normals");
    for (size_t i = 0; i < model.material_name_count; ++i) {
        material_t m;
        if (!parsed_mtl.empty()) {
            const mtl_material_t &p = parsed_mtl[i % parsed_mtl.size()];
            m.diffuse = p.diffuse;
            m.uv_scale = p.uv_scale;
            m.uv_offset = p.uv_offset;
            if (!p.diffuse_map.empty()) m.image = 0;
            if (!p.bump_map.empty()) m.normal_image = p.bump_is_normal_map ? 2 : 1;
        }
        library.materials.push_back(m);
    }

    mesh_t mesh;
    const bool built = mesh_build(&model, (flags & 64) ? nullptr : &library, (flags & 128) ? 0.0f : 1.0471976f, &mesh);
    obj_free(&model);
    if (!built) return 0;

    static renderer_t renderer(2);
    static openrast::FB2 *fb = openrast::create_FB2(67, 45);
    static openrast::DB *db = openrast::create_DB(67, 45);
    camera_t camera;
    camera.yaw = (flags & 7) * 0.9f;
    camera.pitch = ((flags >> 3) & 3) * 0.5f - 0.7f;
    camera.distance = (flags & 32) ? 0.3f : fit_camera_distance(&camera, 67.0f / 45.0f); // close: near plane clipping
    const mat4f_t matrix = fit_model_matrix(&mesh);
    render_settings_t settings;
    settings.shade = static_cast<shade_mode_t>(flags % SHADE_MODE_COUNT);
    settings.cull_backfaces = (flags & 16) != 0;
    settings.filter = static_cast<texture_filter_t>((flags >> 2) % FILTER_COUNT);
    settings.msaa = ((flags >> 1) ^ (flags >> 5)) & 1 ? 4 : 1;
    settings.lighting = lighting_preset(static_cast<lighting_preset_t>((flags / 3) % LIGHTING_PRESET_COUNT));

    // shadows from one of the lights, into a small map of any size, not only powers of two
    static shadow_map_t shadow_map;
    if (((flags >> 2) ^ (flags >> 6)) & 1) {
        const int light = (flags >> 4) % settings.lighting.count;
        if (shadow_map_aim(&shadow_map, settings.lighting, light, camera, {0.0f, 0.0f, 0.0f}, 1.0f, 5 + flags % 61)) {
            renderer.render_shadow_map(&shadow_map, &mesh, &matrix);
            settings.shadows = &shadow_map;
        }
    }
    const color_t clear = 0xFF000000u;
    renderer.render_mesh(fb, db, &mesh, &matrix, &camera, &settings, &clear);
    return 0;
}
