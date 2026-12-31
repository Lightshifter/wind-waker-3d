#include "port/film.hpp"

#include "port/picture.hpp"
#include "render/hand.hpp"

#include <cmath>
#include <cstring>

namespace film {
namespace {

using std::int32_t, std::int64_t, std::uint8_t, std::uint32_t;

// Where the values of a block's list belong: eight rows of eight, from the slow waves to the fine ones.
constexpr uint8_t kOrder[64]{
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
// The same in a block of four rows of four. What does not belong there goes to a place nobody reads.
struct Places { uint8_t of[64]; };
constexpr Places kQuarter = [] {
    Places p{};
    for (unsigned k = 0; k < 64; ++k) p.of[k] = uint8_t(kOrder[k] % 8 < 4 && kOrder[k] < 32 ? kOrder[k] / 8 * 4 + kOrder[k] % 8 : 16);
    return p;
}();

constexpr unsigned kFraction = 12;                 // Bits behind the point while a block is worked out
constexpr int32_t kMiddle = (128 << kFraction) + (1 << (kFraction - 1)); // Half of the brightest, and half a step

// v times a factor under 4
constexpr int32_t factor(double f) { return int32_t(f * (1 << 29)); }
inline int32_t times(int32_t v, int32_t f) { return int32_t(int64_t(v * 8) * f >> 32); }
constexpr int32_t kRoot2 = factor(1.4142135623730951);

// One row or column of the half-size block: the four slow waves of eight, each already times a factor of its own, so
// that a single multiplication is left.
template <unsigned kStep> inline void wave4(int32_t* v) {
    const int32_t sum = v[0] + v[2 * kStep], difference = v[0] - v[2 * kStep];
    const int32_t outer = v[kStep] + v[3 * kStep], inner = times(v[kStep] - v[3 * kStep], kRoot2) - outer;
    v[0] = sum + outer, v[3 * kStep] = sum - outer;
    v[kStep] = difference + inner, v[2 * kStep] = difference - inner;
}
// The factors: what the waves are worth in the middle of each pair of pixels.
constexpr double kScale4[4]{0.7071067811865476, 0.9238795325112867, 0.7071067811865476, 0.3826834323650898};

// One row or column of eight after Arai, Agui and Nakajima, with five multiplications. kFew: only the first four
// waves are there.
template <unsigned kStep, bool kFew> inline void wave8(int32_t* v) {
    const int32_t a0 = v[0], a1 = v[kStep], a2 = v[2 * kStep], a3 = v[3 * kStep];
    const int32_t a4 = kFew ? 0 : v[4 * kStep], a5 = kFew ? 0 : v[5 * kStep], a6 = kFew ? 0 : v[6 * kStep], a7 = kFew ? 0 : v[7 * kStep];
    const int32_t s = a2 + a6, d = times(a2 - a6, kRoot2) - s;
    const int32_t e0 = a0 + a4 + s, e3 = a0 + a4 - s, e1 = a0 - a4 + d, e2 = a0 - a4 - d;
    const int32_t z13 = a5 + a3, z10 = a5 - a3, z11 = a1 + a7, z12 = a1 - a7;
    const int32_t o7 = z11 + z13, z5 = times(z10 + z12, factor(1.8477590650225735));
    const int32_t o6 = z5 - times(z10, factor(2.613125929752753)) - o7;
    const int32_t o5 = times(z11 - z13, kRoot2) - o6;
    const int32_t o4 = times(z12, factor(1.082392200292394)) - z5 + o5;
    v[0] = e0 + o7, v[7 * kStep] = e0 - o7;
    v[kStep] = e1 + o6, v[6 * kStep] = e1 - o6;
    v[2 * kStep] = e2 + o5, v[5 * kStep] = e2 - o5;
    v[4 * kStep] = e3 + o4, v[3 * kStep] = e3 - o4;
}
constexpr double kScale8[8]{1, 1.3870398453221475, 1.3065629648763766, 1.1758756024193588, 1, 0.7856949583871022, 0.5411961001461971, 0.2758993792829431};

inline uint32_t byteOf(int32_t v) {
    v >>= kFraction;
    return uint32_t(v < 0 ? 0 : v > 255 ? 255 : v);
}
// Four rows of four values, the uppermost first, become a quarter of a tile: 16 texels in the PICA's order, which
// starts at the lowest row.
inline void quarter(const int32_t* v, unsigned stride, uint8_t* pixels) {
    const auto word = [](const int32_t* low, const int32_t* high) {
        return byteOf(low[0]) | byteOf(low[1]) << 8 | byteOf(high[0]) << 16 | byteOf(high[1]) << 24;
    };
    const uint32_t words[4]{word(v + 3 * stride, v + 2 * stride), word(v + 3 * stride + 2, v + 2 * stride + 2), word(v + stride, v), word(v + stride + 2, v + 2)};
    std::memcpy(pixels, words, 16);
}
inline void plain(int32_t v, uint8_t* pixels, unsigned count) {
    const uint32_t word = byteOf(v) * 0x01010101u;
    for (unsigned i = 0; i < count; i += 4) std::memcpy(pixels + i, &word, 4);
}

template <class Bits> inline uint32_t window(const Bits& b) { // The next 25 bits or more, from the top
    uint32_t word;
    std::memcpy(&word, b.data + (b.at >> 3), 4);
    return __builtin_bswap32(word) << (b.at & 7);
}
constexpr int32_t valueOf(uint32_t bits, unsigned size) { return int32_t(bits) - (bits >> (size - 1) ? 0 : (1 << size) - 1); }

} // namespace

Picture::Picture() {
    image = {};
    image.format = native::PixelFormat::L8;
    image.width = 1024, image.height = 256;
    image.widthLog2 = 10, image.heightLog2 = 8;
    image.dataSize = sizeof pixels;
    image.levels = 1;
    image.data = std::int32_t(pixels - reinterpret_cast<uint8_t*>(&image));
}

bool Decoder::codes(const uint8_t* counts, unsigned number, const uint8_t* end) {
    Codes& c = codes_[number];
    unsigned total = 0;
    for (unsigned l = 0; l < 16; ++l) total += counts[l];
    const uint8_t* symbols = counts + 16;
    if (total > 256 || total > unsigned(end - symbols)) return false;
    if (made_ >> number & 1 && !std::memcmp(c.count, counts, 16) && !std::memcmp(c.symbol, symbols, total)) return true;
    std::memcpy(c.count, counts, 16);
    std::memcpy(c.symbol, symbols, total);
    std::memset(c.entry, 0, sizeof c.entry);
    unsigned code = 0, place = 0;
    for (unsigned length = 1; length <= 16; ++length, code <<= 1) {
        const unsigned count = counts[length - 1];
        if (code + count > 1u << length) return false;
        c.offset[length] = int32_t(place) - int32_t(code);
        if (length <= kLook) {
            const unsigned rest = kLook - length; // Bits of the value that are seen together with the code
            for (unsigned i = 0; i < count; ++i) {
                const unsigned symbol = symbols[place + i], size = symbol & 15;
                uint32_t* e = c.entry + ((code + i) << rest);
                const uint32_t zeros = (symbol >> 4) << 8;
                for (unsigned j = 0; j < 1u << rest; ++j)
                    e[j] = size > rest ? length | zeros | size << 12 : (length + size) | zeros | (size ? uint32_t(valueOf(j >> (rest - size), size)) << 16 : 0u);
            }
        }
        place += count, code += count;
        c.last[length] = count ? int32_t((code << (16 - length)) - 1) : -1;
    }
    c.last[17] = 0x10000;
    made_ |= uint8_t(1u << number);
    return true;
}

// Brings a table of steps (part 0 brightness, 1 blue, 2 red) into the form its blocks are worked out with.
void Decoder::steps(unsigned part, const uint8_t* list) {
    if (known_ >> part & 1 && !std::memcmp(list_[part], list, 64)) return;
    std::memcpy(list_[part], list, 64);
    known_ |= uint8_t(1u << part);
    for (unsigned k = 0; k < 64; ++k) {
        const unsigned row = kOrder[k] / 8, column = kOrder[k] % 8;
        double scale = 0;
        if (part) scale = kScale8[row] * kScale8[column] / 8;
        else if (row < 4 && column < 4) scale = kScale4[row] * kScale4[column] / 4;
        step_[part][k] = int32_t(std::lround(list[k] * scale * (1 << kFraction)));
    }
}

// The next value: its zeros in front in bits 8-11, the value in bits 16-31. ~0: no such code.
inline uint32_t Decoder::next(Bits& bits, const Codes& codes) {
    uint32_t ahead = window(bits);
    const uint32_t e = codes.entry[ahead >> (32 - kLook)];
    unsigned length = e & 31, size = e >> 12 & 15;
    if (length && !size) [[likely]] {
        bits.at += length;
        return e;
    }
    uint32_t zeros = e & 0xF00;
    if (!length) {
        const int32_t code = int32_t(ahead >> 16);
        length = kLook + 1;
        while (code > codes.last[length]) ++length;
        if (length > 16) return ~0u;
        const unsigned symbol = codes.symbol[uint8_t((code >> (16 - length)) + codes.offset[length])];
        zeros = (symbol >> 4) << 8, size = symbol & 15;
        if (!size) {
            bits.at += length;
            return zeros;
        }
        bits.at += length, length = 0;
        ahead = window(bits);
    }
    bits.at += length + size;
    return zeros | uint32_t(valueOf(ahead << length >> (32 - size), size)) << 16;
}

bool Decoder::blocks(Bits bits, const uint8_t (&table)[3], uint8_t* pixels) {
    int32_t first[3]{};                            // Of the block before; each picture's part on its own
    alignas(32) int32_t bright[17], color[64];
    for (unsigned row = 0; row < kHeight / 8; ++row) {
        uint8_t* line = pixels + (1024 / 8) * 64 * (256 / 8 - 1 - row);
        for (unsigned column = 0; column < kWidth / 8; ++column, line += 64) {
            const Codes *firsts = &codes_[2 * (table[0] >> 4)], *waves = &codes_[2 * (table[0] & 15) + 1];
            for (unsigned b = 0; b < 4; ++b) {     // Upper left, upper right, lower left, lower right
                uint8_t* to = line + ((b & 1) << 4 | (~b & 2) << 4);
                uint32_t v = next(bits, *firsts);
                if (v == ~0u) return false;
                first[0] += int32_t(v) >> 16;
                std::memset(bright, 0, 64);
                unsigned seen = 0;
                for (unsigned k = 1; k < 64; ++k) {
                    v = next(bits, *waves);
                    const int32_t value = int32_t(v) >> 16;
                    k += v >> 8 & 15;
                    if (!value) {
                        if ((v & 0xF00) == 0xF00) continue; // Sixteen zeros
                        break;                     // The rest is zero
                    }
                    if (k > 63) return false;
                    const unsigned place = kQuarter.of[k];
                    bright[place] = value * step_[0][k];
                    seen |= place ^ 16;
                }
                const int32_t middle = first[0] * step_[0][0] + kMiddle;
                if (!seen) {
                    plain(middle, to, 16);
                    continue;
                }
                bright[0] = middle;
                for (unsigned i = 0; i < 4; ++i) wave4<4>(bright + i);
                for (unsigned i = 0; i < 4; ++i) wave4<1>(bright + 4 * i);
                quarter(bright, 4, to);
            }
            for (unsigned part = 1; part < 3; ++part) {
                uint8_t* to = line + part * (kWidth / 8) * 64;
                firsts = &codes_[2 * (table[part] >> 4)], waves = &codes_[2 * (table[part] & 15) + 1];
                uint32_t v = next(bits, *firsts);
                if (v == ~0u) return false;
                first[part] += int32_t(v) >> 16;
                unsigned last = 0;
                for (unsigned k = 1; k < 64; ++k) {
                    v = next(bits, *waves);
                    const int32_t value = int32_t(v) >> 16;
                    k += v >> 8 & 15;
                    if (!value) {
                        if ((v & 0xF00) == 0xF00) continue;
                        break;
                    }
                    if (k > 63) return false;
                    if (!last) std::memset(color, 0, sizeof color);
                    color[kOrder[k]] = value * step_[part][k];
                    last = k;
                }
                const int32_t middle = first[part] * step_[part][0] + kMiddle;
                if (!last) {
                    plain(middle, to, 64);
                    continue;
                }
                color[0] = middle;
                if (last < 10) {                   // Only slow waves
                    for (unsigned i = 0; i < 4; ++i) wave8<8, true>(color + i);
                    for (unsigned i = 0; i < 8; ++i) wave8<1, true>(color + 8 * i);
                } else {
                    for (unsigned i = 0; i < 8; ++i) wave8<8, false>(color + i);
                    for (unsigned i = 0; i < 8; ++i) wave8<1, false>(color + 8 * i);
                }
                quarter(color, 8, to + 32), quarter(color + 4, 8, to + 48);
                quarter(color + 32, 8, to), quarter(color + 36, 8, to + 16);
            }
            if (bits.at > bits.end) return false;
        }
    }
    return true;
}

bool Decoder::decode(const uint8_t* data, std::size_t size, Picture& picture) {
    const uint8_t *at = data, *const end = data + size;
    const uint8_t* list[4]{};                      // The tables of steps in the data
    unsigned chosen[3]{};
    bool framed = false;
    unsigned there = 0;                            // Tables of codes in this picture's data (bits)
    while (end - at >= 4) {
        if (*at++ != 0xFF) return false;
        while (*at == 0xFF && end - at > 3) ++at;
        const unsigned mark = *at++;
        if (mark == 0xD8) continue;                // The start
        const unsigned length = at[0] << 8 | at[1];
        if (length < 2 || length > std::size_t(end - at)) return false;
        const uint8_t* p = at + 2;
        at += length;
        if (mark == 0xDB) {                        // Steps
            for (; p < at; p += 65) {
                if (at - p < 65 || *p > 3) return false;
                list[*p] = p + 1;
            }
        } else if (mark == 0xC4) {                 // Codes
            while (p < at) {
                const unsigned number = (*p & 15) * 2 + (*p >> 4);
                if (at - p < 17 || number > 3 || !codes(p + 1, number, at)) return false;
                there |= 1u << number;
                const uint8_t* counts = p + 1;
                p += 17;
                for (unsigned l = 0; l < 16; ++l) p += counts[l];
            }
        } else if (mark == 0xC0) {                 // Size and parts: brightness, and two colours at half its size
            static constexpr uint8_t kFrame[6]{8, kDiscHeight >> 8, kDiscHeight & 255, kDiscWidth >> 8, kDiscWidth & 255, 3};
            if (length != 17 || std::memcmp(p, kFrame, 6)) return false;
            for (unsigned part = 0; part < 3; ++part) {
                const uint8_t* q = p + 6 + 3 * part;
                if (q[1] != (part ? 0x11 : 0x22) || q[2] > 3) return false;
                chosen[part] = q[2];
            }
            framed = true;
        } else if (mark == 0xDA) {                 // The blocks
            if (length != 12 || *p != 3 || !framed) return false;
            uint8_t table[3];
            for (unsigned part = 0; part < 3; ++part) {
                table[part] = p[2 + 2 * part];
                if ((table[part] & 0xEE) || !(there >> 2 * (table[part] >> 4) & 1) || !(there >> (2 * (table[part] & 15) + 1) & 1)) return false;
                if (!list[chosen[part]]) return false;
                steps(part, list[chosen[part]]);
            }
            return blocks({at, 0, uint32_t(end - at) * 8}, table, picture.pixels);
        } else if ((mark & 0xF0) != 0xE0 && mark != 0xFE) {
            return false;                          // Neither a remark nor anything the films have
        }
    }
    return false;
}

// Red is the brightness plus 1.402 times the red part, blue plus 1.772 times the blue part, green less 0.344 and 0.714
// times the two, each counted from its middle. A stage cannot hold what lies under black or over white, so half of
// what is to be added is made first, around one half, and added twice: both halves point the same way, and where the
// first one meets black or white the second would have as well.
void draw(const Picture& picture) {
    static constexpr native::Look kLook = [] {
        using namespace render::hand;
        const Half one = keep(Fixed);
        const native::Look l = look({
            {mix(inverse(Image1), Image1, Fixed), one, colorAlpha(C0, Full)}, // 1/2 + (2 C - 1) (blue part - 1/2)
            {mix(inverse(Image2), Image2, Fixed), one, colorAlpha(C1, Full)}, // The same with the red part
            {addSigned(Before, Kept), one, Full},
            // The GPU rounds a mix and takes exactly 128 off a signed sum. Without colour (128) both green parts come
            // out as 127, so two are missing; red and blue are right.
            {add(Before, Fixed), one, colorAlpha(C2, Full)},
            {addSigned(Image0, Before), one, Full},
            {addSigned(Before, Kept), one, Full}});
        return keeping(keeping(l, 0), 3);
    }();
    static constexpr render::Matrix kBlue{{{1, 0, 0, float(kWidth) / 1024}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    static constexpr render::Matrix kRed{{{1, 0, 0, float(2 * kWidth) / 1024}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    static constexpr float kUnit[4][4]{{2, 0, 0, -1}, {0, -2, 0, 1}, {0, 0, 0, -0.5f}, {0, 0, 0, 1}};
    static constexpr auto weight = [](double share) { return std::int16_t((1 + share) / 2 * 255 + 0.5); };
    const bool wide = picture::shape() == picture::Shape::Wide;
    const float vpX = wide ? 0.f : 40.f;
    const float vpW = wide ? 400.f : float(kWidth);
    render::viewport(vpX, 0, vpW, float(kHeight));
    render::scissor(int(vpX), 0, int(vpW), int(kHeight));
    render::flat(kUnit);
    render::Surface s = render::hand::surface(kLook, render::hand::pixels(render::hand::Opaque, render::hand::NoDepth));
    for (auto& image : s.image) image = &picture.image;
    s.texture[1] = &kBlue, s.texture[2] = &kRed;
    const std::int16_t blue[4]{weight(0), weight(-0.344136 / 2), weight(1.772 / 2), 255}, red[4]{weight(1.402 / 2), weight(-0.714136 / 2), weight(0), 255};
    for (unsigned c = 0; c < 4; ++c) s.colors.color[0][c] = blue[c], s.colors.color[1][c] = red[c];
    s.colors.color[2][1] = 2;
    render::Vertex* v = render::quads(render::keepSurface(s), render::world());
    constexpr float kRight = float(kWidth) / 1024, kBottom = float(kHeight) / 256;
    v[0] = {0, 0, 0, 0, 0, {255, 255, 255, 255}};
    v[1] = {1, 0, 0, kRight, 0, {255, 255, 255, 255}};
    v[2] = {1, 1, 0, kRight, kBottom, {255, 255, 255, 255}};
    v[3] = {0, 1, 0, 0, kBottom, {255, 255, 255, 255}};
}

} // namespace film
