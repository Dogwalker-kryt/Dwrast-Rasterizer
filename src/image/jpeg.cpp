/**
 * jpeg decoder: huffman coded baseline, extended (8 bit) and progressive jpeg with 1, 3 or 4 components.
 * the inverse dct, the chroma upsampling and the color conversion are the integer ones libjpeg uses by default
 * ("islow" dct, "fancy" upsampling, the jdcolor.c tables), so images come out like with libjpeg-turbo
 */

#include "image.hpp"
#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace {

bool fail(std::string *error, const char *reason) {
    if (error) *error = reason;
    return false;
}

uint16_t read_u16(const uint8_t *p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }

// zigzag position -> position in the 8 x 8 block. 16 extra entries so a broken run past the end
// of a block lands on the last coefficient instead of outside the block, like libjpeg does it
constexpr uint8_t ZIGZAG[64 + 16] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63};

// ---- huffman decoding ----

constexpr int FAST_BITS = 9;

struct huffman_t {
    uint16_t fast[1 << FAST_BITS]; // (length << 8) | symbol for codes up to FAST_BITS long, 0 for longer ones
    int32_t max_code[17];          // largest code of each length, -1 when there is none
    int32_t value_offset[17];      // symbols[value_offset[length] + code]
    uint8_t symbols[256];
    bool defined = false; // a DHT segment set it
    bool valid = false;   // and its codes fit their lengths, libjpeg only complains when a scan uses the table
};

/**
 * @brief canonical codes from the number of codes per length
 * @return false like libjpeg for codes that don't fit their length, a code of only 1 bits included
 */
bool build_huffman(huffman_t *h, const uint8_t *counts, const uint8_t *symbols, const int total) {
    std::memset(h->fast, 0, sizeof(h->fast));
    for (int length = 0; length <= 16; ++length) h->max_code[length] = -1;
    std::memset(h->symbols, 0, sizeof(h->symbols));
    std::memcpy(h->symbols, symbols, static_cast<size_t>(total));

    int32_t code = 0;
    int k = 0;
    for (int length = 1; length <= 16; ++length) {
        h->value_offset[length] = k - code;
        for (int i = 0; i < counts[length - 1]; ++i, ++code, ++k) {
            if (code >= (1 << length)) return false;
            if (length <= FAST_BITS) {
                const int shift = FAST_BITS - length;
                for (int j = 0; j < (1 << shift); ++j) h->fast[(code << shift) | j] = static_cast<uint16_t>(length << 8 | symbols[k]);
            }
        }
        h->max_code[length] = counts[length - 1] > 0 ? code - 1 : -1;
        if (code >= (1 << length)) return false;
        code <<= 1;
    }
    return true;
}

/**
 * @brief reads entropy coded data: FF 00 is a data byte FF, any other marker ends the data and zeros follow
 */
struct bit_reader_t {
    const uint8_t *data = nullptr;
    size_t size = 0;
    size_t at = 0;         // next byte, stays on the marker that ended the data
    uint64_t bits = 0;     // left aligned
    int count = 0;         // bits in the buffer
    int fake = 0;          // zeros at the end of the buffer that came after a marker or the end of the file
    bool stopped = false;  // reached a marker or the end of the file
    bool past_end = false; // that was the end of the file
    bool overrun = false;  // some of those zeros got used

    void start(const uint8_t *d, const size_t s, const size_t a) {
        data = d;
        size = s;
        at = a;
        bits = 0;
        count = 0;
        fake = 0;
        stopped = false;
        past_end = false;
        overrun = false;
    }

    void refill() {
        while (count <= 56) {
            uint32_t byte = 0;
            if (!stopped) {
                if (at >= size) {
                    stopped = true;
                    past_end = true;
                } else if (data[at] != 0xFF) {
                    byte = data[at++];
                } else {
                    // FF FF ... FF 00 is one data byte FF, FF followed by anything else a marker
                    size_t next = at + 1;
                    while (next < size && data[next] == 0xFF) ++next;
                    if (next < size && data[next] == 0x00) {
                        byte = 0xFF;
                        at = next + 1;
                    } else {
                        stopped = true;
                        past_end = next >= size;
                    }
                }
            }
            if (stopped) fake += 8;
            bits |= static_cast<uint64_t>(byte) << (56 - count);
            count += 8;
        }
    }

    __attribute__((always_inline)) void consume(const int n) {
        if (n > count - fake) overrun = true;
        bits <<= n;
        count -= n;
        if (fake > count) fake = count;
    }

    // n from 1 to 16
    __attribute__((always_inline)) uint32_t get_bits(const int n) {
        if (count < n) refill();
        const uint32_t value = static_cast<uint32_t>(bits >> (64 - n));
        consume(n);
        return value;
    }

    __attribute__((always_inline)) int decode(const huffman_t &h) {
        if (count < 17) refill(); // a code that fits nothing takes 17 bits
        const uint16_t entry = h.fast[bits >> (64 - FAST_BITS)];
        if (entry) {
            consume(entry >> 8);
            return entry & 0xFF;
        }
        const int32_t code16 = static_cast<int32_t>(bits >> 48);
        for (int length = FAST_BITS + 1; length <= 16; ++length) {
            const int32_t code = code16 >> (16 - length);
            if (code <= h.max_code[length]) {
                consume(length);
                return h.symbols[(h.value_offset[length] + code) & 0xFF];
            }
        }
        // no code fits, broken data: libjpeg reads one bit past the longest code and goes on with symbol 0
        consume(17);
        return 0;
    }
};

/**
 * @brief the value of s extra bits: their top bit set means positive, otherwise negative
 */
__attribute__((always_inline)) inline int extend(const uint32_t v, const int s) {
    return v < (1u << (s - 1)) ? static_cast<int>(v) - (1 << s) + 1 : static_cast<int>(v);
}

// ---- the inverse dct, libjpeg's jidctint.c ----

constexpr int CONST_BITS = 13;
constexpr int PASS1_BITS = 2;
constexpr int64_t FIX_0_298631336 = 2446;
constexpr int64_t FIX_0_390180644 = 3196;
constexpr int64_t FIX_0_541196100 = 4433;
constexpr int64_t FIX_0_765366865 = 6270;
constexpr int64_t FIX_0_899976223 = 7373;
constexpr int64_t FIX_1_175875602 = 9633;
constexpr int64_t FIX_1_501321110 = 12299;
constexpr int64_t FIX_1_847759065 = 15137;
constexpr int64_t FIX_1_961570560 = 16069;
constexpr int64_t FIX_2_053119869 = 16819;
constexpr int64_t FIX_2_562915447 = 20995;
constexpr int64_t FIX_3_072711026 = 25172;

inline int64_t descale(const int64_t x, const int n) { return (x + (int64_t{1} << (n - 1))) >> n; }

inline uint8_t to_sample(const int64_t v) {
    const int64_t s = v + 128;
    return static_cast<uint8_t>(s < 0 ? 0 : (s > 255 ? 255 : s));
}

/**
 * @brief the odd and even halves of one 8 point inverse dct, in[k] is coefficient k
 */
struct idct_1d_t {
    int64_t tmp10, tmp11, tmp12, tmp13; // even part
    int64_t tmp0, tmp1, tmp2, tmp3;     // odd part

    idct_1d_t(const int64_t *in) {
        int64_t z2 = in[2];
        int64_t z3 = in[6];
        int64_t z1 = (z2 + z3) * FIX_0_541196100;
        const int64_t even2 = z1 - z3 * FIX_1_847759065;
        const int64_t even3 = z1 + z2 * FIX_0_765366865;
        z2 = in[0];
        z3 = in[4];
        const int64_t even0 = (z2 + z3) * (int64_t{1} << CONST_BITS);
        const int64_t even1 = (z2 - z3) * (int64_t{1} << CONST_BITS);
        tmp10 = even0 + even3;
        tmp13 = even0 - even3;
        tmp11 = even1 + even2;
        tmp12 = even1 - even2;

        tmp0 = in[7];
        tmp1 = in[5];
        tmp2 = in[3];
        tmp3 = in[1];
        z1 = tmp0 + tmp3;
        z2 = tmp1 + tmp2;
        z3 = tmp0 + tmp2;
        int64_t z4 = tmp1 + tmp3;
        const int64_t z5 = (z3 + z4) * FIX_1_175875602;
        tmp0 *= FIX_0_298631336;
        tmp1 *= FIX_2_053119869;
        tmp2 *= FIX_3_072711026;
        tmp3 *= FIX_1_501321110;
        z1 *= -FIX_0_899976223;
        z2 *= -FIX_2_562915447;
        z3 *= -FIX_1_961570560;
        z4 *= -FIX_0_390180644;
        z3 += z5;
        z4 += z5;
        tmp0 += z1 + z3;
        tmp1 += z2 + z4;
        tmp2 += z2 + z3;
        tmp3 += z1 + z4;
    }
};

/**
 * @brief dequantizes and transforms one block into 8 x 8 samples
 * @param block coefficients in natural order
 */
void idct_block(const int16_t *block, const uint16_t *quant, uint8_t *out, const size_t stride) {
    int64_t ws[64];

    // columns
    for (int col = 0; col < 8; ++col) {
        const int16_t *c = block + col;
        const uint16_t *q = quant + col;
        if (c[8] == 0 && c[16] == 0 && c[24] == 0 && c[32] == 0 && c[40] == 0 && c[48] == 0 && c[56] == 0) {
            // the shortcut gives exactly what the full transform would
            const int64_t dc = static_cast<int64_t>(c[0]) * q[0] * (int64_t{1} << PASS1_BITS);
            for (int k = 0; k < 8; ++k) ws[col + 8 * k] = dc;
            continue;
        }
        int64_t in[8];
        for (int k = 0; k < 8; ++k) in[k] = static_cast<int64_t>(c[8 * k]) * q[8 * k];
        const idct_1d_t t(in);
        constexpr int S = CONST_BITS - PASS1_BITS;
        ws[col + 8 * 0] = descale(t.tmp10 + t.tmp3, S);
        ws[col + 8 * 7] = descale(t.tmp10 - t.tmp3, S);
        ws[col + 8 * 1] = descale(t.tmp11 + t.tmp2, S);
        ws[col + 8 * 6] = descale(t.tmp11 - t.tmp2, S);
        ws[col + 8 * 2] = descale(t.tmp12 + t.tmp1, S);
        ws[col + 8 * 5] = descale(t.tmp12 - t.tmp1, S);
        ws[col + 8 * 3] = descale(t.tmp13 + t.tmp0, S);
        ws[col + 8 * 4] = descale(t.tmp13 - t.tmp0, S);
    }

    // rows
    for (int row = 0; row < 8; ++row) {
        const int64_t *w = ws + 8 * row;
        uint8_t *o = out + row * stride;
        if (w[1] == 0 && w[2] == 0 && w[3] == 0 && w[4] == 0 && w[5] == 0 && w[6] == 0 && w[7] == 0) {
            std::memset(o, to_sample(descale(w[0], PASS1_BITS + 3)), 8);
            continue;
        }
        const idct_1d_t t(w);
        constexpr int S = CONST_BITS + PASS1_BITS + 3;
        o[0] = to_sample(descale(t.tmp10 + t.tmp3, S));
        o[7] = to_sample(descale(t.tmp10 - t.tmp3, S));
        o[1] = to_sample(descale(t.tmp11 + t.tmp2, S));
        o[6] = to_sample(descale(t.tmp11 - t.tmp2, S));
        o[2] = to_sample(descale(t.tmp12 + t.tmp1, S));
        o[5] = to_sample(descale(t.tmp12 - t.tmp1, S));
        o[3] = to_sample(descale(t.tmp13 + t.tmp0, S));
        o[4] = to_sample(descale(t.tmp13 - t.tmp0, S));
    }
}

// ---- decoder state ----

struct component_t {
    uint8_t id = 0;
    int h = 1, v = 1;                   // sampling factors
    int tq = 0;                         // quantization table of the frame header
    int dc_table = 0, ac_table = 0;     // of the current scan
    int width = 0, height = 0;          // samples with image data
    int blocks_w = 0, blocks_h = 0;     // blocks with image data
    int stride = 0, rows = 0;           // blocks in the arrays, whole mcus
    uint16_t quant[64] = {};            // natural order, taken when the component is first in a scan
    bool quant_taken = false;
    std::vector<int16_t> coefficients;  // progressive: 64 per block
    std::vector<uint8_t> plane;         // stride * 8 by rows * 8 samples
};

struct jpeg_t {
    const uint8_t *data = nullptr;
    size_t size = 0;
    size_t at = 0;

    uint16_t quant[4][64] = {};
    bool quant_defined[4] = {};
    huffman_t dc[4];
    huffman_t ac[4];

    component_t comp[4];
    int ncomp = 0;
    int width = 0, height = 0;
    int hmax = 1, vmax = 1;
    int mcus_x = 0, mcus_y = 0;
    bool have_frame = false;
    bool progressive = false;
    bool buffered = false; // coefficients kept until the end: progressive, or the first scan lacks components
    int restart_interval = 0;
    bool jfif = false;
    bool adobe = false;
    int adobe_transform = -1;
    int scans = 0;
    uint32_t eobrun = 0;
    int next_restart = 0;   // n of the RSTn marker that should come next
    uint16_t dc_pred[4] = {}; // per component of the scan, wraps like the int16 coefficients it ends up in
    bit_reader_t reader;
};

// ---- markers ----

bool parse_frame(jpeg_t &j, const uint8_t *p, const size_t length, const bool progressive, std::string *error) {
    if (j.have_frame) return fail(error, "jpeg has two frame headers");
    if (length < 6) return fail(error, "bad jpeg frame header");
    if (p[0] != 8) return fail(error, "only 8 bit jpeg is supported");
    j.height = read_u16(p + 1);
    j.width = read_u16(p + 3);
    j.ncomp = p[5];
    if (j.height == 0) return fail(error, "jpeg with the height in a DNL marker is not supported");
    if (j.width == 0) return fail(error, "jpeg image has no pixels");
    if (j.ncomp != 1 && j.ncomp != 3 && j.ncomp != 4) return fail(error, "jpeg needs 1, 3 or 4 color components");
    if (length != 6 + 3 * static_cast<size_t>(j.ncomp)) return fail(error, "bad jpeg frame header");
    if (static_cast<uint32_t>(j.width) > IMAGE_MAX_SIDE || static_cast<uint32_t>(j.height) > IMAGE_MAX_SIDE ||
        static_cast<uint64_t>(j.width) * j.height > IMAGE_MAX_PIXELS) {
        return fail(error, "jpeg image is too big");
    }

    for (int i = 0; i < j.ncomp; ++i) {
        component_t &c = j.comp[i];
        c.id = p[6 + 3 * i];
        c.h = p[7 + 3 * i] >> 4;
        c.v = p[7 + 3 * i] & 15;
        c.tq = p[8 + 3 * i];
        if (c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4) return fail(error, "bad jpeg frame header");
        j.hmax = std::max(j.hmax, c.h);
        j.vmax = std::max(j.vmax, c.v);
    }

    j.mcus_x = (j.width + 8 * j.hmax - 1) / (8 * j.hmax);
    j.mcus_y = (j.height + 8 * j.vmax - 1) / (8 * j.vmax);
    for (int i = 0; i < j.ncomp; ++i) {
        component_t &c = j.comp[i];
        if (j.hmax % c.h != 0 || j.vmax % c.v != 0) return fail(error, "jpeg with fractional chroma subsampling is not supported");
        c.width = (j.width * c.h + j.hmax - 1) / j.hmax;
        c.height = (j.height * c.v + j.vmax - 1) / j.vmax;
        c.blocks_w = (c.width + 7) / 8;
        c.blocks_h = (c.height + 7) / 8;
        c.stride = j.mcus_x * c.h;
        c.rows = j.mcus_y * c.v;
    }

    j.progressive = progressive;
    j.have_frame = true;
    return true;
}

bool parse_quant(jpeg_t &j, const uint8_t *p, size_t length, std::string *error) {
    while (length > 0) {
        const int precision = p[0] >> 4;
        const int table = p[0] & 15;
        const size_t bytes = precision ? 128 : 64;
        if (table > 3 || length < 1 + bytes) return fail(error, "bad jpeg quantization table");
        for (int k = 0; k < 64; ++k) j.quant[table][ZIGZAG[k]] = precision ? read_u16(p + 1 + 2 * k) : p[1 + k];
        j.quant_defined[table] = true;
        p += 1 + bytes;
        length -= 1 + bytes;
    }
    return true;
}

bool parse_huffman(jpeg_t &j, const uint8_t *p, size_t length, std::string *error) {
    while (length > 0) {
        if (length < 17) return fail(error, "bad jpeg huffman table");
        const int table_class = p[0] >> 4;
        const int table = p[0] & 15;
        if (table_class > 1 || table > 3) return fail(error, "bad jpeg huffman table");
        int total = 0;
        for (int i = 0; i < 16; ++i) total += p[1 + i];
        if (total > 256 || length < 17 + static_cast<size_t>(total)) return fail(error, "bad jpeg huffman table");
        const uint8_t *symbols = p + 17;
        huffman_t &h = table_class == 0 ? j.dc[table] : j.ac[table];
        h.defined = true;
        h.valid = build_huffman(&h, p + 1, symbols, total);
        // a dc symbol is the number of extra bits, more than 15 can't be right
        for (int i = 0; i < total && table_class == 0; ++i) h.valid &= symbols[i] <= 15;
        p += 17 + total;
        length -= 17 + static_cast<size_t>(total);
    }
    return true;
}

// ---- entropy decoding ----

/**
 * @brief writes the dc and the nonzero ac coefficients, the rest of the block stays as it was. libjpeg does
 *        the same, a second sequential scan of a component merges with the first that way
 */
void decode_block_sequential(jpeg_t &j, const component_t &c, uint16_t &pred, int16_t *block) {
    bit_reader_t &r = j.reader;

    const int t = r.decode(j.dc[c.dc_table]);
    const int diff = t ? extend(r.get_bits(t), t) : 0;
    pred = static_cast<uint16_t>(pred + diff);
    block[0] = static_cast<int16_t>(pred);

    const huffman_t &h = j.ac[c.ac_table];
    for (int k = 1; k < 64; ++k) {
        const int rs = r.decode(h);
        const int run = rs >> 4;
        const int s = rs & 15;
        if (s) {
            k += run;
            block[ZIGZAG[k]] = static_cast<int16_t>(extend(r.get_bits(s), s));
        } else {
            if (run != 15) break;
            k += 15;
        }
    }
}

void decode_dc_first(jpeg_t &j, const component_t &c, uint16_t &pred, int16_t *block, const int al) {
    bit_reader_t &r = j.reader;
    const int t = r.decode(j.dc[c.dc_table]);
    const int diff = t ? extend(r.get_bits(t), t) : 0;
    pred = static_cast<uint16_t>(pred + diff);
    block[0] = static_cast<int16_t>(static_cast<uint16_t>(pred << al));
}

void decode_dc_refine(jpeg_t &j, int16_t *block, const int al) {
    if (j.reader.get_bits(1)) block[0] = static_cast<int16_t>(block[0] | (1 << al));
}

void decode_ac_first(jpeg_t &j, const component_t &c, int16_t *block, const int ss, const int se, const int al) {
    if (j.eobrun > 0) {
        --j.eobrun;
        return;
    }
    bit_reader_t &r = j.reader;
    const huffman_t &h = j.ac[c.ac_table];
    for (int k = ss; k <= se; ++k) {
        const int rs = r.decode(h);
        const int run = rs >> 4;
        const int s = rs & 15;
        if (s) {
            k += run;
            const uint32_t value = static_cast<uint32_t>(extend(r.get_bits(s), s));
            block[ZIGZAG[k]] = static_cast<int16_t>(static_cast<uint16_t>(value << al));
        } else if (run == 15) {
            k += 15;
        } else {
            // end of band, also for the next eobrun blocks
            j.eobrun = 1u << run;
            if (run) j.eobrun += r.get_bits(run);
            --j.eobrun;
            break;
        }
    }
}

/**
 * @brief one more bit of every coefficient in the band: the ones already nonzero get a correction bit,
 *        newly nonzero ones come as +-1 at this bit with runs counting only the zero ones (libjpeg's
 *        decode_mcu_AC_refine)
 */
void decode_ac_refine(jpeg_t &j, const component_t &c, int16_t *block, const int ss, const int se, const int al) {
    bit_reader_t &r = j.reader;
    const int p1 = 1 << al;
    const int m1 = -p1;
    const auto refine = [&](int16_t &coef) {
        if (r.get_bits(1) && (coef & p1) == 0) coef = static_cast<int16_t>(coef >= 0 ? coef + p1 : coef + m1);
    };

    int k = ss;
    if (j.eobrun == 0) {
        const huffman_t &h = j.ac[c.ac_table];
        for (; k <= se; ++k) {
            const int rs = r.decode(h);
            int run = rs >> 4;
            int s = rs & 15;
            if (s) {
                s = r.get_bits(1) ? p1 : m1;
            } else if (run != 15) {
                j.eobrun = 1u << run;
                if (run) j.eobrun += r.get_bits(run);
                break;
            }

            // skip run zero coefficients, refining the nonzero ones passed on the way
            do {
                int16_t &coef = block[ZIGZAG[k]];
                if (coef != 0) {
                    refine(coef);
                } else if (--run < 0) {
                    break;
                }
                ++k;
            } while (k <= se);
            if (s) block[ZIGZAG[k]] = static_cast<int16_t>(s);
        }
    }

    if (j.eobrun > 0) {
        for (; k <= se; ++k) {
            int16_t &coef = block[ZIGZAG[k]];
            if (coef != 0) refine(coef);
        }
        --j.eobrun;
    }
}

/**
 * @brief the next marker from at on, skipping data bytes and FF 00 pairs
 * @param marker_at set to the first FF of the marker, the end of the data if there is none
 * @param after set to the byte after the marker code
 * @return the marker code, an EOI when the data ends first (what libjpeg's data source reports there)
 */
int find_marker(const jpeg_t &j, size_t at, size_t *marker_at, size_t *after) {
    while (at < j.size) {
        if (j.data[at] != 0xFF) {
            ++at;
            continue;
        }
        size_t next = at + 1;
        while (next < j.size && j.data[next] == 0xFF) ++next;
        if (next >= j.size) break;
        if (j.data[next] != 0x00) {
            *marker_at = at;
            *after = next + 1;
            return j.data[next];
        }
        at = next + 1;
    }
    *marker_at = j.size;
    *after = j.size;
    return 0xD9;
}

/**
 * @brief at the end of a restart interval: takes the RSTn marker and restarts the bits and predictions.
 *        a wrong or missing marker is resolved like libjpeg's jpeg_resync_to_restart: a marker of the next
 *        two intervals or any other marker stays where it is and the interval decodes as empty, a marker of
 *        the last two intervals or an invalid one gets skipped, one further off gets taken
 */
void restart(jpeg_t &j) {
    bit_reader_t &r = j.reader;
    const int expected = j.next_restart;
    j.next_restart = (j.next_restart + 1) & 7;
    std::memset(j.dc_pred, 0, sizeof(j.dc_pred));
    j.eobrun = 0;

    size_t at = r.at;
    for (;;) {
        size_t marker_at = 0;
        size_t after = 0;
        const int code = find_marker(j, at, &marker_at, &after);
        const int n = code - 0xD0;
        bool take = true;
        if (code < 0xC0) {
            at = after;
            continue;
        }
        if (n != expected) {
            if (n < 0 || n > 7 || n == ((expected + 1) & 7) || n == ((expected + 2) & 7)) {
                take = false;
            } else if (n == ((expected + 7) & 7) || n == ((expected + 6) & 7)) {
                at = after;
                continue;
            }
        }
        if (take) {
            r.start(j.data, j.size, after);
        } else {
            // the reader stops at the marker right away, after running out of data it stays out
            const bool overrun = r.overrun;
            r.start(j.data, j.size, marker_at);
            r.overrun = overrun;
            if (marker_at == j.size) r.overrun = r.past_end = true; // the file ends before the scan
        }
        return;
    }
}

bool decode_scan(jpeg_t &j, const uint8_t *p, const size_t length, std::string *error) {
    if (!j.have_frame) return fail(error, "jpeg scan before the frame header");
    if (length < 1) return fail(error, "bad jpeg scan header");
    const int ns = p[0];
    if (ns < 1 || ns > j.ncomp || length != 4 + 2 * static_cast<size_t>(ns)) return fail(error, "bad jpeg scan header");

    int scan[4];
    int blocks_in_mcu = 0;
    for (int i = 0; i < ns; ++i) {
        // the first component with the id from the position in the scan on, what libjpeg does: components
        // have to come in frame order, and with an id used twice in the frame both can mean the same component
        const uint8_t id = p[1 + 2 * i];
        scan[i] = -1;
        for (int k = i; k < j.ncomp && scan[i] < 0; ++k) {
            if (j.comp[k].id == id) scan[i] = k;
        }
        if (scan[i] < 0) return fail(error, "jpeg scan uses an unknown component");
        component_t &c = j.comp[scan[i]];
        c.dc_table = p[2 + 2 * i] >> 4;
        c.ac_table = p[2 + 2 * i] & 15;
        blocks_in_mcu += c.h * c.v;
    }
    if (ns > 1 && blocks_in_mcu > 10) return fail(error, "bad jpeg scan header");

    const int ss = p[1 + 2 * ns];
    const int se = p[2 + 2 * ns];
    const int ah = p[3 + 2 * ns] >> 4;
    const int al = p[3 + 2 * ns] & 15;
    if (j.progressive) {
        const bool dc = ss == 0;
        if ((dc && se != 0) || (!dc && (se < ss || se > 63 || ns != 1)) || al > 13 || (ah != 0 && al != ah - 1)) {
            return fail(error, "bad jpeg progressive scan");
        }
    }
    // a sequential scan always codes all 64 coefficients, whatever ss, se, ah and al say (libjpeg only warns)

    // only the tables the scan decodes with have to be there and be right, dc refinement needs none
    const auto table_ok = [&](const huffman_t *tables, const int index, std::string *e) {
        if (index > 3 || !tables[index].defined) return fail(e, "jpeg scan uses an undefined huffman table");
        if (!tables[index].valid) return fail(e, "bad jpeg huffman table");
        return true;
    };
    for (int i = 0; i < ns; ++i) {
        component_t &c = j.comp[scan[i]];
        const bool needs_dc = !j.progressive || (ss == 0 && ah == 0);
        const bool needs_ac = !j.progressive || ss > 0;
        if (needs_dc && !table_ok(j.dc, c.dc_table, error)) return false;
        if (needs_ac && !table_ok(j.ac, c.ac_table, error)) return false;
        // the quantization table is the one defined when the component is first in a scan
        if (!c.quant_taken) {
            if (c.tq > 3 || !j.quant_defined[c.tq]) return fail(error, "jpeg uses an undefined quantization table");
            std::memcpy(c.quant, j.quant[c.tq], sizeof(c.quant));
            c.quant_taken = true;
        }
    }

    if (j.scans == 0) {
        // like libjpeg: a first scan with every component decodes straight into the planes, otherwise the
        // coefficients of all scans add up first
        j.buffered = j.progressive || ns < j.ncomp;
        for (int i = 0; i < j.ncomp; ++i) {
            component_t &c = j.comp[i];
            const size_t samples = static_cast<size_t>(c.stride) * c.rows * 64;
            if (j.buffered) {
                c.coefficients.assign(samples, 0);
            } else {
                c.plane.assign(samples, 128);
            }
        }
    } else if (!j.buffered) {
        // more scans after one that had everything: libjpeg fails at the end of the image, after giving all of
        // it, browsers show it. the scan is skipped
        ++j.scans;
        return true;
    }

    j.reader.start(j.data, j.size, j.at);
    std::memset(j.dc_pred, 0, sizeof(j.dc_pred));
    j.eobrun = 0;
    j.next_restart = 0;

    // one component: blocks in raster order, only those with image data. several: whole mcus
    const component_t &first = j.comp[scan[0]];
    const int mcus_w = ns == 1 ? first.blocks_w : j.mcus_x;
    const int mcus_h = ns == 1 ? first.blocks_h : j.mcus_y;
    int restarts_left = j.restart_interval;
    alignas(16) int16_t sequential_block[64];

    const auto decode_block = [&](const int slot, const int bx, const int by) {
        component_t &c = j.comp[scan[slot]];
        if (!j.buffered) {
            std::memset(sequential_block, 0, sizeof(sequential_block));
            decode_block_sequential(j, c, j.dc_pred[slot], sequential_block);
            const size_t plane_stride = static_cast<size_t>(c.stride) * 8;
            idct_block(sequential_block, c.quant, &c.plane[static_cast<size_t>(by) * 8 * plane_stride + static_cast<size_t>(bx) * 8], plane_stride);
            return;
        }
        int16_t *block = &c.coefficients[(static_cast<size_t>(by) * c.stride + bx) * 64];
        if (!j.progressive) {
            decode_block_sequential(j, c, j.dc_pred[slot], block);
        } else if (ss == 0) {
            if (ah == 0) {
                decode_dc_first(j, c, j.dc_pred[slot], block, al);
            } else {
                decode_dc_refine(j, block, al);
            }
        } else if (ah == 0) {
            decode_ac_first(j, c, block, ss, se, al);
        } else {
            decode_ac_refine(j, c, block, ss, se, al);
        }
    };

    for (int my = 0; my < mcus_h; ++my) {
        for (int mx = 0; mx < mcus_w; ++mx) {
            if (j.restart_interval > 0) {
                if (restarts_left == 0) {
                    restart(j);
                    restarts_left = j.restart_interval;
                }
                --restarts_left;
            }

            // once the data ran out the rest of the interval stays empty: gray, or as the earlier scans left it
            if (j.reader.overrun) continue;
            if (ns == 1) {
                decode_block(0, mx, my);
            } else {
                for (int i = 0; i < ns; ++i) {
                    const component_t &c = j.comp[scan[i]];
                    for (int y = 0; y < c.v; ++y) {
                        for (int x = 0; x < c.h; ++x) decode_block(i, mx * c.h + x, my * c.v + y);
                    }
                }
            }
        }
    }

    // a marker in the middle of the data is like libjpeg, data cut off by the end of the file an error
    if (j.reader.overrun && j.reader.past_end) return fail(error, "truncated jpeg file");
    j.at = j.reader.at;
    ++j.scans;
    return true;
}

// ---- upsampling and color ----

/**
 * @brief row y of component c at full resolution, libjpeg's methods: "fancy" triangle filters for 2:1
 *        (h2v1, h1v2, h2v2), copies of the nearest sample for other whole factors
 */
void upsample_row(const jpeg_t &j, const component_t &c, const int y, uint8_t *out, int *colsum) {
    const int fh = j.hmax / c.h;
    const int fv = j.vmax / c.v;
    const size_t stride = static_cast<size_t>(c.stride) * 8;
    const auto row = [&](const int r) { return &c.plane[static_cast<size_t>(std::min(std::max(r, 0), c.height - 1)) * stride]; };
    const int w = c.width;

    if (fh == 1 && fv == 1) {
        std::memcpy(out, row(y), static_cast<size_t>(j.width));
        return;
    }

    if (fh == 2 && fv == 1 && w > 2) {
        const uint8_t *in = row(y);
        out[0] = in[0];
        out[1] = static_cast<uint8_t>((in[0] * 3 + in[1] + 2) >> 2);
        for (int x = 1; x < w - 1; ++x) {
            const int value = in[x] * 3;
            out[2 * x] = static_cast<uint8_t>((value + in[x - 1] + 1) >> 2);
            out[2 * x + 1] = static_cast<uint8_t>((value + in[x + 1] + 2) >> 2);
        }
        out[2 * w - 2] = static_cast<uint8_t>((in[w - 1] * 3 + in[w - 2] + 1) >> 2);
        out[2 * w - 1] = in[w - 1];
        return;
    }

    if (fh == 1 && fv == 2) {
        // the nearer input row counts 3 times, the one above or below once
        const int in_row = y / 2;
        const bool lower = y % 2 == 1;
        const uint8_t *near = row(in_row);
        const uint8_t *far = row(lower ? in_row + 1 : in_row - 1);
        const int bias = lower ? 2 : 1;
        for (int x = 0; x < w; ++x) out[x] = static_cast<uint8_t>((near[x] * 3 + far[x] + bias) >> 2);
        return;
    }

    if (fh == 2 && fv == 2 && w > 2) {
        const int in_row = y / 2;
        const bool lower = y % 2 == 1;
        const uint8_t *near = row(in_row);
        const uint8_t *far = row(lower ? in_row + 1 : in_row - 1);
        for (int x = 0; x < w; ++x) colsum[x] = near[x] * 3 + far[x];
        out[0] = static_cast<uint8_t>((colsum[0] * 4 + 8) >> 4);
        out[1] = static_cast<uint8_t>((colsum[0] * 3 + colsum[1] + 7) >> 4);
        for (int x = 1; x < w - 1; ++x) {
            out[2 * x] = static_cast<uint8_t>((colsum[x] * 3 + colsum[x - 1] + 8) >> 4);
            out[2 * x + 1] = static_cast<uint8_t>((colsum[x] * 3 + colsum[x + 1] + 7) >> 4);
        }
        out[2 * w - 2] = static_cast<uint8_t>((colsum[w - 1] * 3 + colsum[w - 2] + 8) >> 4);
        out[2 * w - 1] = static_cast<uint8_t>((colsum[w - 1] * 4 + 7) >> 4);
        return;
    }

    const uint8_t *in = row(y / fv);
    for (int x = 0; x < j.width; ++x) out[x] = in[x / fh];
}

/**
 * @brief jdcolor.c's tables: 16 bit fixed point, red and blue rounded in the table, green after the sum
 */
struct ycc_tables_t {
    int cr_r[256], cb_b[256];
    int32_t cr_g[256], cb_g[256];

    ycc_tables_t() {
        constexpr int SCALEBITS = 16;
        constexpr int32_t ONE_HALF = int32_t{1} << (SCALEBITS - 1);
        const auto fix = [](const double x) { return static_cast<int32_t>(x * (1 << SCALEBITS) + 0.5); };
        for (int i = 0; i < 256; ++i) {
            const int32_t x = i - 128;
            cr_r[i] = (fix(1.40200) * x + ONE_HALF) >> SCALEBITS;
            cb_b[i] = (fix(1.77200) * x + ONE_HALF) >> SCALEBITS;
            cr_g[i] = -fix(0.71414) * x;
            cb_g[i] = -fix(0.34414) * x + ONE_HALF;
        }
    }
};

inline uint8_t clamp255(const int v) { return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v)); }

inline uint32_t pack(const int r, const int g, const int b) {
    return 0xFF000000u | static_cast<uint32_t>(r) << 16 | static_cast<uint32_t>(g) << 8 | static_cast<uint32_t>(b);
}

/**
 * @brief one rgb channel from a cmyk jpeg. the values are stored inverted (255 = no ink), what adobe writes and
 *        what browsers and pillow assume for every cmyk jpeg. the formula is pillow's, its rounded division included
 */
inline int cmyk_channel(const int c, const int k) {
    const int t = (255 - c) * k + 128;
    return clamp255(k - (((t >> 8) + t) >> 8));
}

enum color_space_t { SPACE_GRAY, SPACE_YCBCR, SPACE_RGB, SPACE_CMYK, SPACE_YCCK };

/**
 * @brief libjpeg's guess (jdapimin.c): jfif means ycbcr, an adobe marker tells, else the component ids
 */
color_space_t color_space(const jpeg_t &j) {
    if (j.ncomp == 1) return SPACE_GRAY;
    if (j.ncomp == 3) {
        if (j.jfif) return SPACE_YCBCR;
        if (j.adobe) return j.adobe_transform == 0 ? SPACE_RGB : SPACE_YCBCR;
        if (j.comp[0].id == 'R' && j.comp[1].id == 'G' && j.comp[2].id == 'B') return SPACE_RGB;
        return SPACE_YCBCR;
    }
    if (j.adobe) return j.adobe_transform == 0 ? SPACE_CMYK : SPACE_YCCK;
    return SPACE_CMYK;
}

bool finish(jpeg_t &j, image_t *out) {
    if (j.buffered) {
        for (int i = 0; i < j.ncomp; ++i) {
            component_t &c = j.comp[i];
            const size_t plane_stride = static_cast<size_t>(c.stride) * 8;
            c.plane.assign(plane_stride * static_cast<size_t>(c.rows) * 8, 0);
            // a component no scan touched has no quantization table, all zeros, and only zero coefficients: gray
            for (int by = 0; by < c.blocks_h; ++by) {
                for (int bx = 0; bx < c.blocks_w; ++bx) {
                    const int16_t *block = &c.coefficients[(static_cast<size_t>(by) * c.stride + bx) * 64];
                    idct_block(block, c.quant, &c.plane[static_cast<size_t>(by) * 8 * plane_stride + static_cast<size_t>(bx) * 8], plane_stride);
                }
            }
            std::vector<int16_t>().swap(c.coefficients);
        }
    }

    out->width = static_cast<uint32_t>(j.width);
    out->height = static_cast<uint32_t>(j.height);
    out->pixels.resize(static_cast<size_t>(j.width) * j.height);

    const color_space_t space = color_space(j);
    static const ycc_tables_t tables;

    // a few samples of slack: upsampling writes whole pairs, one more than the image width when that is odd
    const size_t row_size = static_cast<size_t>(j.width) + 8;
    std::vector<uint8_t> rows(row_size * static_cast<size_t>(j.ncomp));
    std::vector<int> colsum(static_cast<size_t>(j.width) + 8);

    for (int y = 0; y < j.height; ++y) {
        for (int i = 0; i < j.ncomp; ++i) upsample_row(j, j.comp[i], y, &rows[row_size * i], colsum.data());
        const uint8_t *c0 = &rows[0];
        const uint8_t *c1 = j.ncomp > 1 ? &rows[row_size] : c0;
        const uint8_t *c2 = j.ncomp > 2 ? &rows[row_size * 2] : c0;
        const uint8_t *c3 = j.ncomp > 3 ? &rows[row_size * 3] : c0;
        uint32_t *o = &out->pixels[static_cast<size_t>(y) * j.width];

        for (int x = 0; x < j.width; ++x) {
            switch (space) {
                case SPACE_GRAY: o[x] = pack(c0[x], c0[x], c0[x]); break;
                case SPACE_RGB: o[x] = pack(c0[x], c1[x], c2[x]); break;
                case SPACE_YCBCR: {
                    const int luma = c0[x];
                    const int cb = c1[x];
                    const int cr = c2[x];
                    o[x] = pack(clamp255(luma + tables.cr_r[cr]), clamp255(luma + ((tables.cb_g[cb] + tables.cr_g[cr]) >> 16)),
                                clamp255(luma + tables.cb_b[cb]));
                    break;
                }
                case SPACE_CMYK:
                case SPACE_YCCK: {
                    int cyan = c0[x];
                    int magenta = c1[x];
                    int yellow = c2[x];
                    if (space == SPACE_YCCK) {
                        // libjpeg's ycck_cmyk_convert: the ycc part becomes rgb, cmy is 255 minus that
                        const int luma = cyan;
                        const int cb = magenta;
                        const int cr = yellow;
                        cyan = clamp255(255 - (luma + tables.cr_r[cr]));
                        magenta = clamp255(255 - (luma + ((tables.cb_g[cb] + tables.cr_g[cr]) >> 16)));
                        yellow = clamp255(255 - (luma + tables.cb_b[cb]));
                    }
                    const int key = c3[x];
                    o[x] = pack(cmyk_channel(cyan, key), cmyk_channel(magenta, key), cmyk_channel(yellow, key));
                    break;
                }
            }
        }
    }
    return true;
}

/**
 * @brief the next marker from j.at on, skipping anything that isn't one (libjpeg does too, with a warning)
 * @return the marker code, 0 at the end of the data
 */
int next_marker(jpeg_t &j) {
    while (j.at < j.size) {
        if (j.data[j.at] != 0xFF) {
            ++j.at;
            continue;
        }
        size_t next = j.at + 1;
        while (next < j.size && j.data[next] == 0xFF) ++next;
        if (next >= j.size) break;
        j.at = next + 1;
        if (j.data[next] != 0x00) return j.data[next];
    }
    j.at = j.size;
    return 0;
}

/**
 * @return why a marker can't be decoded, nullptr for the ones that can. checked before the segment length,
 *         like libjpeg does, the length of an unknown marker means nothing
 */
const char *unsupported_marker(const int marker) {
    switch (marker) {
        case 0xC3: case 0xC7: case 0xCB: case 0xCF: return "lossless jpeg is not supported";
        case 0xC5: case 0xC6: case 0xCD: case 0xCE: case 0xDE: case 0xDF: return "hierarchical jpeg is not supported";
        case 0xC9: case 0xCA: return "arithmetic coded jpeg is not supported";
        case 0xC0: case 0xC1: case 0xC2: case 0xC4: case 0xCC: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xFE: return nullptr;
        default: return marker >= 0xE0 && marker <= 0xEF ? nullptr : "unknown jpeg marker"; // APPn are fine
    }
}

} // namespace

bool jpeg_decode(const uint8_t *data, const size_t size, image_t *out, std::string *error) try {
    if (size < 3 || data[0] != 0xFF || data[1] != 0xD8) return fail(error, "not a jpeg file");

    auto state = std::make_unique<jpeg_t>();
    jpeg_t &j = *state;
    j.data = data;
    j.size = size;
    j.at = 2;

    for (;;) {
        const int marker = next_marker(j);
        if (marker == 0) {
            // no EOI: fine when a scan got decoded, libjpeg only warns
            if (j.scans == 0) return fail(error, "truncated jpeg file");
            break;
        }
        if (marker == 0xD9) break;
        if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) continue; // no length: stray RSTn, TEM
        if (marker == 0xD8) return fail(error, "bad jpeg file structure");
        if (const char *reason = unsupported_marker(marker)) return fail(error, reason);

        // a segment cut off by the end of the file ends the image like a missing EOI, once there is one
        if (size - j.at < 2 || read_u16(data + j.at) > size - j.at) {
            if (j.scans > 0) break;
            return fail(error, "truncated jpeg file");
        }
        const size_t segment = read_u16(data + j.at);
        if (segment < 2) return fail(error, "bad jpeg segment length");
        const uint8_t *body = data + j.at + 2;
        const size_t length = segment - 2;
        j.at += segment;

        switch (marker) {
            case 0xC0:
            case 0xC1:
            case 0xC2:
                if (!parse_frame(j, body, length, marker == 0xC2, error)) return false;
                break;
            case 0xC4:
                if (!parse_huffman(j, body, length, error)) return false;
                break;
            case 0xDB:
                if (!parse_quant(j, body, length, error)) return false;
                break;
            case 0xDD:
                if (length != 2) return fail(error, "bad jpeg restart interval");
                j.restart_interval = read_u16(body);
                break;
            case 0xDA:
                if (!decode_scan(j, body, length, error)) return false;
                break;
            case 0xE0:
                if (length >= 14 && std::memcmp(body, "JFIF\0", 5) == 0) j.jfif = true;
                break;
            case 0xEE:
                if (length >= 12 && std::memcmp(body, "Adobe", 5) == 0) {
                    j.adobe = true;
                    j.adobe_transform = body[11];
                }
                break;
            default:
                break; // APPn, COM, DNL (a missing height already failed in the frame header), DAC
        }
    }

    if (!j.have_frame || j.scans == 0) return fail(error, "jpeg has no image data");
    finish(j, out);
    return true;

} catch (const std::bad_alloc &) {
    return fail(error, "not enough memory for the jpeg image");
}
