/**
 * libFuzzer target: the image decoders, then mipmaps of what they decode. The first byte picks the decoder,
 * the rest is the file. Build and run with `make fuzz`, see the README.
 */
#include "../../src/image/image.hpp"
#include "../../src/render/texture.hpp"
#include <cstdlib>

using namespace openrast;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    image_t image;
    std::string error;
    bool ok = false;
    switch (data[0] & 3) {
        case 0: ok = png_decode(data + 1, size - 1, &image, &error); break;
        case 1: ok = jpeg_decode(data + 1, size - 1, &image, &error); break;
        case 2: ok = tga_decode(data + 1, size - 1, &image, &error); break;
        case 3: ok = pnm_decode(data + 1, size - 1, &image, &error); break;
    }
    if (!ok) {
        if (error.empty()) abort(); // every failure says why
        return 0;
    }
    if (image.width == 0 || image.height == 0 || image.width > IMAGE_MAX_SIDE || image.height > IMAGE_MAX_SIDE ||
        image.pixels.size() != static_cast<size_t>(image.width) * image.height) abort();
    if (image.pixels.size() <= (1u << 18)) (void)texture_build(image);
    return 0;
}
