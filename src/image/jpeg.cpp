#include "image.hpp"

bool jpeg_decode(const uint8_t *, size_t, image_t *, std::string *error) {
    if (error) *error = "jpeg is not supported yet";
    return false;
}
