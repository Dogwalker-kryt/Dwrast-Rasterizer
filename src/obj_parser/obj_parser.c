/**
 * @file
 * @brief wavefront obj parser, written in c
 */

#include "obj_parser.h"
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>

#define OBJ_LINE_MAX 4096
#define OBJ_MAX_FLOATS 7

/**
 * @brief puts the reason for a failure into model->error, the parser itself never prints anything
 */
static void set_error(obj_model *model, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(model->error, sizeof(model->error), format, args);
    va_end(args);
}

static bool grow_array(void **array, size_t *capacity, const size_t needed, const size_t elem_size) {
    if (needed <= *capacity) return true;

    size_t new_capacity = *capacity ? *capacity * 2 : 64;
    while (new_capacity < needed) new_capacity *= 2;
    if (new_capacity > SIZE_MAX / elem_size) return false;

    void *grown = realloc(*array, new_capacity * elem_size);
    if (!grown) return false;

    *array = grown;
    *capacity = new_capacity;
    return true;
}

static inline const char *skip_blank(const char *s) {
    while (*s == ' ' || *s == '\t') ++s;
    return s;
}

static inline bool is_line_end(const char c) {
    return c == '\0' || c == '\n' || c == '\r' || c == '#';
}

/**
 * @brief reads up to max floats, stops at the first thing that isn't a number
 * @return amount of floats read, -1 if one of them is nan/inf or there is junk after them
 */
static int parse_floats(const char *s, float *out, const int max) {
    int count = 0;

    while (count < max) {
        s = skip_blank(s);
        if (is_line_end(*s)) break;

        char *end = NULL;
        const float value = strtof(s, &end);
        if (end == s || !isfinite(value)) return -1;

        out[count++] = value;
        s = end;
    }

    s = skip_blank(s);
    return is_line_end(*s) ? count : -1;
}

/**
 * @brief turns a 1 based (or negative = relative to the end) obj index into a 0 based one
 */
static bool resolve_index(const long raw, const size_t count, uint32_t *out) {
    if (count >= OBJ_IDX_NONE) return false;

    if (raw > 0 && (size_t)raw <= count) {
        *out = (uint32_t)(raw - 1);
        return true;
    }

    if (raw < 0) {
        // negated in unsigned, -raw overflows for LONG_MIN
        const size_t back = (size_t)0 - (size_t)raw;
        if (back <= count) {
            *out = (uint32_t)(count - back);
            return true;
        }
    }

    return false;
}

/**
 * @brief parses one "f" line, supports v, v/vt, v//vn and v/vt/vn corners
 */
static bool parse_face(const char *s, const obj_model *model, obj_face *face) {
    size_t capacity = 0;
    face->indexes = NULL;
    face->count = 0;

    while (true) {
        s = skip_blank(s);
        if (is_line_end(*s)) break;

        obj_list_idx idx = {OBJ_IDX_NONE, OBJ_IDX_NONE, OBJ_IDX_NONE};
        char *end = NULL;

        long raw = strtol(s, &end, 10);
        if (end == s || !resolve_index(raw, model->vertex_count, &idx.v)) goto FAIL;
        s = end;

        if (*s == '/') {
            ++s;
            if (*s != '/') {
                raw = strtol(s, &end, 10);
                if (end == s || !resolve_index(raw, model->texcoords_count, &idx.vt)) goto FAIL;
                s = end;
            }

            if (*s == '/') {
                ++s;
                raw = strtol(s, &end, 10);
                if (end == s || !resolve_index(raw, model->normals_count, &idx.vn)) goto FAIL;
                s = end;
            }
        }

        if (!is_line_end(*s) && *s != ' ' && *s != '\t') goto FAIL;

        if (!grow_array((void**)&face->indexes, &capacity, face->count + 1, sizeof(obj_list_idx))) goto FAIL;
        face->indexes[face->count++] = idx;
    }

    if (face->count >= 3) return true;

FAIL:
    free(face->indexes);
    face->indexes = NULL;
    face->count = 0;
    return false;
}

/**
 * @brief copies the rest of the line without the blanks around it, *out is NULL when that is empty
 * @return false when out of memory
 */
static bool copy_argument(const char *s, char **out) {
    *out = NULL;
    s = skip_blank(s);
    size_t length = strcspn(s, "\r\n");
    while (length > 0 && (s[length - 1] == ' ' || s[length - 1] == '\t')) --length;
    if (length == 0) return true;

    char *copy = malloc(length + 1);
    if (!copy) return false;
    memcpy(copy, s, length);
    copy[length] = '\0';
    *out = copy;
    return true;
}

/**
 * @brief index of name in model->material_names, adds it when it is new
 * @return false when out of memory
 */
static bool find_or_add_material(obj_model *model, size_t *capacity, char *name, uint32_t *index) {
    for (size_t i = 0; i < model->material_name_count; ++i) {
        if (strcmp(model->material_names[i], name) == 0) {
            free(name);
            *index = (uint32_t)i;
            return true;
        }
    }

    if (model->material_name_count >= OBJ_IDX_NONE - 1 ||
        !grow_array((void**)&model->material_names, capacity, model->material_name_count + 1, sizeof(char *))) {
        free(name);
        return false;
    }
    *index = (uint32_t)model->material_name_count;
    model->material_names[model->material_name_count++] = name;
    return true;
}

static inline bool starts_with_keyword(const char *s, const char *keyword) {
    const size_t length = strlen(keyword);
    if (strncmp(s, keyword, length) != 0) return false;
    const char next = s[length];
    return next == ' ' || next == '\t' || next == '\r' || next == '\n' || next == '\0';
}

static inline uint32_t float_to_channel(const float value) {
    const float clamped = value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
    return (uint32_t)(clamped * 255.0f + 0.5f);
}

bool obj_parse_file(FILE *file, obj_model *model) {
    memset(model, 0, sizeof(*model));
    if (!file) return false;

    size_t vertex_capacity = 0;
    size_t texcoords_capacity = 0;
    size_t normals_capacity = 0;
    size_t face_capacity = 0;
    size_t library_capacity = 0;
    size_t material_capacity = 0;
    uint32_t current_material = OBJ_IDX_NONE;

    char line[OBJ_LINE_MAX];
    size_t line_number = 0;
    float values[OBJ_MAX_FLOATS];

    while (fgets(line, sizeof(line), file) != NULL) {
        ++line_number;

        const size_t len = strlen(line);
        if (len == sizeof(line) - 1 && line[len - 1] != '\n' && !feof(file)) {
            set_error(model, "obj line %zu is longer than %d chars", line_number, OBJ_LINE_MAX - 1);
            return false;
        }

        const char *s = skip_blank(line);

        // v x y z [w]  or  v x y z r g b (vertex colors, non standard but common)
        if (s[0] == 'v' && (s[1] == ' ' || s[1] == '\t')) {
            const int count = parse_floats(s + 2, values, OBJ_MAX_FLOATS);
            if (count != 3 && count != 4 && count != 6) goto PARSE_ERROR;
            if (!grow_array((void**)&model->vertices, &vertex_capacity, model->vertex_count + 1, sizeof(vertex_t))) goto OOM;

            // w is only a weight for rational curves, for meshes it is always 1
            color_t color = WHITE;
            if (count == 6) {
                color = COLOR(float_to_channel(values[3]), float_to_channel(values[4]), float_to_channel(values[5]));
            }

            model->vertices[model->vertex_count++] = VEC_INIT(vertex_t,
                VEC_INIT(vec4f_t, values[0], values[1], values[2], 1.0f),
                color
            );
            continue;
        }

        // vt u [v [w]]
        if (s[0] == 'v' && s[1] == 't' && (s[2] == ' ' || s[2] == '\t')) {
            const int count = parse_floats(s + 3, values, 3);
            if (count < 1) goto PARSE_ERROR;
            if (!grow_array((void**)&model->texcoords, &texcoords_capacity, model->texcoords_count + 1, sizeof(vec2f_t))) goto OOM;

            model->texcoords[model->texcoords_count++] = VEC_INIT(vec2f_t, values[0], count > 1 ? values[1] : 0.0f);
            continue;
        }

        // vn x y z
        if (s[0] == 'v' && s[1] == 'n' && (s[2] == ' ' || s[2] == '\t')) {
            if (parse_floats(s + 3, values, 3) != 3) goto PARSE_ERROR;
            if (!grow_array((void**)&model->normals, &normals_capacity, model->normals_count + 1, sizeof(vec3f_t))) goto OOM;

            model->normals[model->normals_count++] = VEC_INIT(vec3f_t, values[0], values[1], values[2]);
            continue;
        }

        // f a b c ...
        if (s[0] == 'f' && (s[1] == ' ' || s[1] == '\t')) {
            if (!grow_array((void**)&model->faces, &face_capacity, model->face_count + 1, sizeof(obj_face))) goto OOM;
            if (!parse_face(s + 2, model, &model->faces[model->face_count])) goto PARSE_ERROR;

            model->faces[model->face_count].material = current_material;
            model->face_count++;
            continue;
        }

        // usemtl name: the faces after it use that material
        if (starts_with_keyword(s, "usemtl")) {
            char *name;
            if (!copy_argument(s + 6, &name)) goto OOM;
            if (!name) {
                // an empty usemtl goes back to no material
                current_material = OBJ_IDX_NONE;
                continue;
            }
            if (!find_or_add_material(model, &material_capacity, name, &current_material)) goto OOM;
            continue;
        }

        // mtllib file [file ...], kept as one string, the loader splits it if there is no file with that whole name
        if (starts_with_keyword(s, "mtllib")) {
            char *name;
            if (!copy_argument(s + 6, &name)) goto OOM;
            if (!name) continue;
            if (!grow_array((void**)&model->material_libs, &library_capacity, model->material_lib_count + 1, sizeof(char *))) {
                free(name);
                goto OOM;
            }
            model->material_libs[model->material_lib_count++] = name;
            continue;
        }

        // comments, empty lines, o, g, s, l, p, ... are ignored
    }

    if (ferror(file)) {
        set_error(model, "failed reading the obj file");
        return false;
    }

    return true;

PARSE_ERROR:
    line[strcspn(line, "\r\n")] = '\0';
    set_error(model, "malformed obj line %zu: %.200s", line_number, line);
    return false;

OOM:
    set_error(model, "out of memory while parsing obj line %zu", line_number);
    return false;
}

bool obj_load(const char *path, obj_model *model) {
    FILE *file = fopen(path, "r");
    if (!file) {
        memset(model, 0, sizeof(*model));
        set_error(model, "could not open %.200s (%s)", path, strerror(errno));
        return false;
    }

    const bool ok = obj_parse_file(file, model);
    fclose(file);
    return ok;
}

void obj_free(obj_model *model) {
    if (!model) return;

    for (size_t i = 0; i < model->face_count; ++i) free(model->faces[i].indexes);

    for (size_t i = 0; i < model->material_lib_count; ++i) free(model->material_libs[i]);
    for (size_t i = 0; i < model->material_name_count; ++i) free(model->material_names[i]);
    free(model->material_libs);
    free(model->material_names);

    free(model->faces);
    free(model->vertices);
    free(model->texcoords);
    free(model->normals);
    memset(model, 0, sizeof(*model));
}
