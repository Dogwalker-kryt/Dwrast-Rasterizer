/**
 * @file
 * @brief mtl parsing, finding texture files also when their case or slashes differ, loading the images
 */

#include "material.hpp"
#include <dirent.h>
#include <sys/stat.h>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <new>
#include <sstream>
#include <strings.h>

namespace {

std::vector<std::string> split_blank(const std::string &line) {
    std::vector<std::string> tokens;
    std::istringstream stream(line);
    std::string token;
    while (stream >> token) tokens.push_back(token);
    return tokens;
}

bool parse_float(const std::string &token, float *out) {
    if (token.empty()) return false;
    char *end = nullptr;
    errno = 0;
    const float value = std::strtof(token.c_str(), &end);
    if (end != token.c_str() + token.size() || errno != 0) return false;
    *out = value;
    return true;
}

/**
 * @brief map_Kd [options] file: takes the -s and -o options, skips the others with their arguments.
 *        whatever is left is the file name, it can contain blanks
 */
void parse_texture_statement(const std::vector<std::string> &tokens, mtl_material_t *material) {
    size_t i = 1;
    while (i < tokens.size() && tokens[i].size() > 1 && tokens[i][0] == '-' && !std::isdigit(static_cast<unsigned char>(tokens[i][1])) && tokens[i][1] != '.') {
        const std::string option = tokens[i++];

        // up to 3 numbers follow the option (-o u v w, -s u v w, -mm base gain, -bm mult, ...)
        float numbers[3] = {0.0f, 0.0f, 0.0f};
        int count = 0;
        if (option == "-blendu" || option == "-blendv" || option == "-clamp" || option == "-cc" || option == "-imfchan" ||
            option == "-type" || option == "-texres") {
            if (i < tokens.size()) ++i; // one word argument
            continue;
        }
        while (count < 3 && i < tokens.size() && parse_float(tokens[i], &numbers[count])) {
            ++count;
            ++i;
        }

        if (option == "-s" && count >= 1) material->uv_scale = {numbers[0], count >= 2 ? numbers[1] : 1.0f};
        if (option == "-o" && count >= 1) material->uv_offset = {numbers[0], count >= 2 ? numbers[1] : 0.0f};
    }

    std::string name;
    for (; i < tokens.size(); ++i) {
        if (!name.empty()) name += ' ';
        name += tokens[i];
    }
    for (char &c : name) {
        if (c == '\\') c = '/';
    }
    material->diffuse_map = name;
}

bool is_file(const std::string &path) {
    struct stat info;
    return !path.empty() && stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

std::string directory_of(const std::string &path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

std::string file_name_of(const std::string &path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::vector<uint8_t> read_file(const std::string &path, bool *ok) {
    std::ifstream file(path, std::ios::binary);
    *ok = file.good();
    if (!*ok) return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

/**
 * @brief a file next to base_directory, as written or with only its file name (for absolute windows paths)
 */
std::string locate(const std::string &base_directory, const std::string &name) {
    if (name.empty()) return {};
    const bool absolute = name[0] == '/';
    std::string found = find_file(absolute ? name : base_directory + name);
    if (found.empty() && name.find('/') != std::string::npos) found = find_file(base_directory + file_name_of(name));
    return found;
}

} // namespace

std::vector<mtl_material_t> mtl_parse(const std::string &text) {
    std::vector<mtl_material_t> materials;
    std::istringstream stream(text);
    std::string line;

    while (std::getline(stream, line)) {
        const size_t comment = line.find('#');
        if (comment != std::string::npos) line.resize(comment);
        const std::vector<std::string> tokens = split_blank(line);
        if (tokens.empty()) continue;

        const std::string &keyword = tokens[0];
        if (keyword == "newmtl") {
            mtl_material_t material;
            // names can contain blanks, take everything after the keyword
            const size_t start = line.find_first_not_of(" \t", line.find("newmtl") + 6);
            const size_t end = line.find_last_not_of(" \t\r");
            if (start != std::string::npos && end != std::string::npos && end >= start) material.name = line.substr(start, end - start + 1);
            materials.push_back(material);
            continue;
        }
        if (materials.empty()) continue;

        mtl_material_t &material = materials.back();
        if (keyword == "Kd" && tokens.size() >= 4) {
            float rgb[3];
            if (parse_float(tokens[1], &rgb[0]) && parse_float(tokens[2], &rgb[1]) && parse_float(tokens[3], &rgb[2])) {
                material.diffuse = {rgb[0], rgb[1], rgb[2]};
            }
        } else if (keyword == "map_Kd") {
            parse_texture_statement(tokens, &material);
        }
    }

    return materials;
}

std::string find_file(const std::string &path) {
    if (path.empty()) return {};
    if (is_file(path)) return path;

    // walk the path one part at a time, when a part doesn't exist look for one that only differs in case
    std::string resolved = path[0] == '/' ? "/" : "";
    size_t start = path[0] == '/' ? 1 : 0;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        const std::string part = path.substr(start, end - start);
        start = end + 1;
        if (part.empty() || part == ".") continue;

        std::string candidate = resolved + part;
        struct stat info;
        if (part != ".." && stat(candidate.c_str(), &info) != 0) {
            DIR *dir = opendir(resolved.empty() ? "." : resolved.c_str());
            if (!dir) return {};
            bool found = false;
            while (const dirent *entry = readdir(dir)) {
                if (strcasecmp(entry->d_name, part.c_str()) == 0) {
                    candidate = resolved + entry->d_name;
                    found = true;
                    break;
                }
            }
            closedir(dir);
            if (!found) return {};
        }
        resolved = candidate;
        if (end < path.size()) resolved += '/';
    }

    return is_file(resolved) ? resolved : std::string();
}

bool materials_load(const char *obj_path, const obj_model *model, material_library_t *library,
                    std::vector<std::string> *warnings) try {
    *library = material_library_t{};
    library->materials.resize(model->material_name_count);
    if (model->material_name_count == 0) return true;

    const std::string obj_directory = directory_of(obj_path);

    // every mtllib, a line with several file names gets split when there is no file with the whole line as name
    struct parsed_t {
        mtl_material_t material;
        std::string directory; // texture names are relative to the mtl file
    };
    std::vector<parsed_t> parsed;

    for (size_t i = 0; i < model->material_lib_count; ++i) {
        const std::string argument = model->material_libs[i];
        std::vector<std::string> names = {argument};
        if (locate(obj_directory, argument).empty()) names = split_blank(argument);

        for (const std::string &name : names) {
            const std::string path = locate(obj_directory, name);
            bool ok = false;
            const std::vector<uint8_t> bytes = path.empty() ? std::vector<uint8_t>() : read_file(path, &ok);
            if (!ok) {
                warnings->push_back("material library " + name + " not found");
                continue;
            }
            for (const mtl_material_t &m : mtl_parse(std::string(bytes.begin(), bytes.end()))) parsed.push_back({m, directory_of(path)});
        }
    }

    for (size_t i = 0; i < model->material_name_count; ++i) {
        const char *name = model->material_names[i];
        const parsed_t *source = nullptr;
        for (const parsed_t &p : parsed) {
            if (p.material.name == name) {
                source = &p;
                break;
            }
        }
        if (!source) {
            warnings->push_back(std::string("material ") + name + " is not defined in any mtllib, it gets white");
            continue;
        }

        material_t &material = library->materials[i];
        material.diffuse = source->material.diffuse;
        material.uv_scale = source->material.uv_scale;
        material.uv_offset = source->material.uv_offset;
        if (source->material.diffuse_map.empty()) continue;

        const std::string path = locate(source->directory, source->material.diffuse_map);
        if (path.empty()) {
            warnings->push_back("texture " + source->material.diffuse_map + " of material " + name + " not found");
            continue;
        }

        // load every image once
        for (size_t k = 0; k < library->image_paths.size(); ++k) {
            if (library->image_paths[k] == path) material.image = static_cast<int>(k);
        }
        if (material.image >= 0) continue;

        image_t image;
        std::string error;
        if (!image_load(path.c_str(), &image, &error)) {
            warnings->push_back("texture " + path + ": " + error);
            continue;
        }
        material.image = static_cast<int>(library->images.size());
        library->images.push_back(std::move(image));
        library->image_paths.push_back(path);
    }

    return true;

} catch (const std::bad_alloc &) {
    *library = material_library_t{};
    return false;
}
