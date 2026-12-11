#pragma once

#include "../src/obj_parser/obj_parser.h"
#include "../src/rasterizer/simd/triangle_shaded_avx2.hpp"
#include <cmath>
#include <cstdio>
#include <cstring>

extern int g_checks;
extern int g_failures;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!(cond)) {                                                        \
            ++g_failures;                                                     \
            printf("  FAIL %s:%d: %s\n        ", __FILE__, __LINE__, #cond);  \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

// tests/data, set by cmake
#ifndef DWRAST_TEST_DATA_DIR
#define DWRAST_TEST_DATA_DIR "tests/data"
#endif

/**
 * @brief a color and a depth buffer of the same size
 */
struct buffers_t {
    dwrast::FB2 *fb;
    dwrast::DB *db;

    buffers_t(const uint32_t w, const uint32_t h) : fb(dwrast::create_FB2(w, h)), db(dwrast::create_DB(w, h)) {}
    ~buffers_t() {
        dwrast::destroy_FB2(fb);
        dwrast::destroy_DB(db);
    }
    buffers_t(const buffers_t &) = delete;
    buffers_t &operator=(const buffers_t &) = delete;

    void clear() {
        dwrast::clear_buf_FB2(fb, 0);
        dwrast::clear_DB(db, INFINITY);
    }

    dwrast::simd::pixel_rect_t rect() const {
        return {0, 0, static_cast<int32_t>(fb->width) - 1, static_cast<int32_t>(fb->heigth) - 1};
    }
};

/**
 * @brief parses obj text as if it came from a file
 */
inline bool load_obj_text(const char *text, obj_model *model) {
    FILE *file = fmemopen(const_cast<char *>(text), std::strlen(text), "r");
    const bool ok = obj_parse_file(file, model);
    fclose(file);
    return ok;
}

void run_image_tests();
void run_texture_tests();
