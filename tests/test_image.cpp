/**
 * Image decoder tests: the fixtures in tests/data/images come from scripts/gen_image_fixtures.py,
 * which also wrote the pixels every one of them has to decode to.
 */

#include "test_common.hpp"
#include "../src/image/image.hpp"
#include "../src/image/inflate.hpp"
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

static std::string fixture_dir() {
    return std::string(DWRAST_TEST_DATA_DIR) + "/images/";
}

static std::vector<uint8_t> read_file(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

static int channel_difference(const uint32_t a, const uint32_t b) {
    int worst = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        worst = std::max(worst, std::abs(static_cast<int>((a >> shift) & 0xFF) - static_cast<int>((b >> shift) & 0xFF)));
    }
    return worst;
}

/**
 * @brief every fixture decodes to exactly the pixels the generator wrote next to it
 */
static void test_fixtures() {
    std::ifstream manifest(fixture_dir() + "manifest.txt");
    CHECK(manifest.good(), "images: no manifest.txt in %s, run scripts/gen_image_fixtures.py", fixture_dir().c_str());

    std::string name;
    uint32_t width, heigth;
    int tolerance;
    int files = 0;
    while (manifest >> name >> width >> heigth >> tolerance) {
        ++files;
        const std::string path = fixture_dir() + name;

        image_t image;
        std::string error;
        const bool decoded = image_load(path.c_str(), &image, &error);
        CHECK(decoded, "%s: %s", name.c_str(), error.c_str());
        if (!decoded) continue;

        CHECK(image.width == width && image.heigth == heigth, "%s: decoded as %ux%u, expected %ux%u",
              name.c_str(), image.width, image.heigth, width, heigth);
        if (image.width != width || image.heigth != heigth) continue;

        const std::vector<uint8_t> expected_bytes = read_file(path.substr(0, path.rfind('.')) + ".argb");
        CHECK(expected_bytes.size() == image.pixels.size() * 4, "%s: .argb file has the wrong size", name.c_str());
        if (expected_bytes.size() != image.pixels.size() * 4) continue;

        int worst = 0;
        size_t worst_at = 0;
        for (size_t i = 0; i < image.pixels.size(); ++i) {
            uint32_t expected;
            std::memcpy(&expected, &expected_bytes[i * 4], 4);
            const int d = channel_difference(expected, image.pixels[i]);
            if (d > worst) {
                worst = d;
                worst_at = i;
            }
        }
        CHECK(worst <= tolerance, "%s: pixel (%zu, %zu) is off by %d", name.c_str(), worst_at % width, worst_at / width, worst);
    }
    CHECK(files >= 60, "images: only %d fixtures in the manifest", files);
}

/**
 * @brief cut off and corrupted files: decoding has to fail cleanly or give a consistent image, never crash
 *        or read out of bounds (the asan build checks that part)
 */
static void test_corrupt_files() {
    const char *names[] = {"rgb8_dynamic_n.png", "rgb8_fixed_i.png", "palette4_i.png", "rgba16_i.png", "big_rgb.png",
                           "rgb24_rle_bottom.tga", "rgba32_rle.tga", "mapped8.tga", "color_ascii.ppm", "color16.ppm"};
    std::mt19937 rng(12345);
    int decoded = 0;
    int failed = 0;
    int inconsistent = 0;

    const auto try_decode = [&](const std::vector<uint8_t> &bytes, const char *name) {
        image_t image;
        std::string error;
        if (image_decode(bytes.data(), bytes.size(), name, &image, &error)) {
            ++decoded;
            const bool sane = image.width > 0 && image.heigth > 0 && image.width <= IMAGE_MAX_SIDE && image.heigth <= IMAGE_MAX_SIDE &&
                              image.pixels.size() == static_cast<size_t>(image.width) * image.heigth;
            inconsistent += !sane;
        } else {
            ++failed;
            inconsistent += error.empty(); // a failure always says why
        }
    };

    for (const char *name : names) {
        const std::vector<uint8_t> data = read_file(fixture_dir() + name);
        CHECK(!data.empty(), "corrupt: could not read %s", name);
        if (data.empty()) continue;

        const size_t step = std::max<size_t>(1, data.size() / 61);
        for (size_t length = 0; length < data.size(); length += step) {
            try_decode(std::vector<uint8_t>(data.begin(), data.begin() + static_cast<long>(length)), name);
        }

        std::uniform_int_distribution<size_t> position(0, data.size() - 1);
        std::uniform_int_distribution<int> bits(1, 255);
        for (int i = 0; i < 150; ++i) {
            std::vector<uint8_t> broken = data;
            for (int k = 0; k < 1 + i % 3; ++k) broken[position(rng)] ^= static_cast<uint8_t>(bits(rng));
            try_decode(broken, name);
        }
    }

    CHECK(inconsistent == 0, "corrupt: %d decodes gave an inconsistent image or failed without a reason", inconsistent);
    CHECK(failed > 500, "corrupt: only %d of %d broken files were rejected, the checks are too loose", failed, failed + decoded);
}

/**
 * @brief zlib wrapper details that well formed fixtures never hit
 */
static void test_zlib_edge_cases() {
    const uint8_t wikipedia[] = {'W', 'i', 'k', 'i', 'p', 'e', 'd', 'i', 'a'};
    CHECK(adler32(wikipedia, sizeof(wikipedia)) == 0x11E60398u, "zlib: adler32 of \"Wikipedia\" is %08x", adler32(wikipedia, sizeof(wikipedia)));

    // a zlib stream with one stored block, built by hand
    const uint8_t payload[] = {1, 2, 3, 250, 251, 0, 7};
    std::vector<uint8_t> stream = {0x78, 0x01, 0x01, sizeof(payload), 0x00, static_cast<uint8_t>(~sizeof(payload)), 0xFF};
    stream.insert(stream.end(), payload, payload + sizeof(payload));
    const uint32_t sum = adler32(payload, sizeof(payload));
    for (int shift = 24; shift >= 0; shift -= 8) stream.push_back(static_cast<uint8_t>(sum >> shift));

    uint8_t out[16];
    size_t written = 0;
    std::string error;
    CHECK(zlib_decompress(stream.data(), stream.size(), out, sizeof(out), &written, &error) && written == sizeof(payload) &&
          std::memcmp(out, payload, sizeof(payload)) == 0, "zlib: stored block: %s", error.c_str());

    CHECK(!zlib_decompress(stream.data(), stream.size(), out, sizeof(payload) - 1, &written, &error),
          "zlib: output bigger than the buffer has to fail");

    std::vector<uint8_t> wrong_sum = stream;
    wrong_sum.back() ^= 1;
    CHECK(!zlib_decompress(wrong_sum.data(), wrong_sum.size(), out, sizeof(out), &written, &error), "zlib: a wrong adler32 has to fail");

    std::vector<uint8_t> no_sum(stream.begin(), stream.end() - 4);
    CHECK(zlib_decompress(no_sum.data(), no_sum.size(), out, sizeof(out), &written, &error) && written == sizeof(payload),
          "zlib: a missing adler32 is accepted: %s", error.c_str());

    std::vector<uint8_t> bad_nlen = stream;
    bad_nlen[5] ^= 0x10;
    CHECK(!zlib_decompress(bad_nlen.data(), bad_nlen.size(), out, sizeof(out), &written, &error), "zlib: LEN and NLEN have to match");

    // a fixed huffman block whose first code is a back reference, nothing to copy from yet
    // bits: final 1, type 01, then length code 257 (0000001) and distance code 0 (00000)
    const uint8_t far_back[] = {0x78, 0x01, 0x03, 0x02, 0x00, 0x00};
    CHECK(!zlib_decompress(far_back, sizeof(far_back), out, sizeof(out), &written, &error), "zlib: a distance before the start has to fail");
}

void run_image_tests() {
    test_fixtures();
    test_corrupt_files();
    test_zlib_edge_cases();
}
