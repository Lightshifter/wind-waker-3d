// Read the same converted TIMG resources that the game uses in its pause menu.
// The archive stays on the game thread. Decoded 48x48 RGB565 + full 8-bit alpha leaves this file.
struct IconRGBA {
    u8 r, g, b, a;
};

static IconRGBA texelRGBA(const native::Image &im, int u, int v) {
    using F = native::PixelFormat;
    unsigned w = 1u << im.widthLog2, h = 1u << im.heightLog2;
    if (unsigned(u) >= w || unsigned(v) >= h)
        return {0, 0, 0, 0};
    auto p = (const unsigned char *)&im + im.data;
    unsigned n = native::texelIndex(unsigned(u), unsigned(v), w);
    if ((im.format == F::LA8 && 2 * n + 2 <= im.dataSize) || (im.format == F::LA4 && n < im.dataSize)) {
        u8 l = im.format == F::LA8 ? p[2 * n + 1] : u8((p[n] >> 4) * 17);
        u8 a = im.format == F::LA8 ? p[2 * n] : u8((p[n] & 15) * 17);
        return {l, l, l, a};
    }
    if (im.format == F::RGBA8 && n * 4 + 4 <= im.dataSize) {
        p += 4 * n;
        return {p[3], p[2], p[1], p[0]};
    }
    if (im.format == F::ETC1A4 && (n / 16 + 1) * 16 <= im.dataSize) {
        p += n / 16 * 16;
        int bit = 4 * (u % 4) + v % 4;
        u8 alpha = u8(((p[bit / 2] >> (bit % 2 * 4)) & 15) * 17);
        if (!alpha)
            return {0, 0, 0, 0};
        std::uint64_t block;
        std::memcpy(&block, p + 8, 8);
        int half = ((block >> 32 & 1) ? v : u) % 4 / 2;
        static constexpr int steps[8][4] = {{2, 8, -2, -8},     {5, 17, -5, -17},   {9, 29, -9, -29},     {13, 42, -13, -42},
                                            {18, 60, -18, -60}, {24, 80, -24, -80}, {33, 106, -33, -106}, {47, 183, -47, -183}};
        int delta = steps[(block >> (half ? 34 : 37)) & 7][(block >> bit & 1) | ((block >> (16 + bit) & 1) << 1)];
        auto component = [&](int shift) -> u8 {
            int b = (block >> shift) & 255;
            int a = (b >> (half ? 0 : 4) & 15) * 17;
            if (block >> 33 & 1) {
                int diff = b & 7;
                int five = (b >> 3) + half * (diff > 3 ? diff - 8 : diff);
                a = five * 8 + (five >> 2);
            }
            return u8(std::clamp(a + delta, 0, 255));
        };
        return {component(56), component(48), component(40), alpha};
    }
    if (n * 2 + 2 > im.dataSize)
        return {0, 0, 0, 0};
    unsigned val = p[n * 2] | p[n * 2 + 1] << 8;
    if (im.format == F::RGBA5551) {
        if (!(val & 1)) return {0, 0, 0, 0};
        u8 r = u8(((val >> 11) & 31) * 255 / 31);
        u8 g = u8(((val >> 6) & 31) * 255 / 31);
        u8 b = u8(((val >> 1) & 31) * 255 / 31);
        return {r, g, b, 255};
    }
    if (im.format == F::RGBA4) {
        u8 a = u8((val & 15) * 17);
        if (!a) return {0, 0, 0, 0};
        u8 r = u8(((val >> 12) & 15) * 17);
        u8 g = u8(((val >> 8) & 15) * 17);
        u8 b = u8(((val >> 4) & 15) * 17);
        return {r, g, b, a};
    }
    if (im.format == F::RGB565) {
        u8 r = u8(((val >> 11) & 31) * 255 / 31);
        u8 g = u8(((val >> 5) & 63) * 255 / 63);
        u8 b = u8((val & 31) * 255 / 31);
        return {r, g, b, 255};
    }
    return {0, 0, 0, 0};
}

static IconRGBA sampleBilinear(const native::Image &im, int x, int y, int dstSide) {
    int srcW = std::max(1, int(im.width >> im.halved));
    int srcH = std::max(1, int(im.height >> im.halved));
    int texH = 1 << im.heightLog2;
    if (srcW == dstSide && srcH == dstSide)
        return texelRGBA(im, x, texH - 1 - y);
    int fx = ((x * 2 + 1) * srcW * 128) / dstSide - 128;
    int fy = ((y * 2 + 1) * srcH * 128) / dstSide - 128;
    int u0 = std::clamp(fx >> 8, 0, srcW - 1);
    int v0 = std::clamp(fy >> 8, 0, srcH - 1);
    int u1 = std::min(u0 + 1, srcW - 1);
    int v1 = std::min(v0 + 1, srcH - 1);
    int wx = std::clamp(fx & 255, 0, 255);
    int wy = std::clamp(fy & 255, 0, 255);
    auto c00 = texelRGBA(im, u0, texH - 1 - v0);
    auto c10 = texelRGBA(im, u1, texH - 1 - v0);
    auto c01 = texelRGBA(im, u0, texH - 1 - v1);
    auto c11 = texelRGBA(im, u1, texH - 1 - v1);
    unsigned w00 = unsigned((256 - wx) * (256 - wy));
    unsigned w10 = unsigned(wx * (256 - wy));
    unsigned w01 = unsigned((256 - wx) * wy);
    unsigned w11 = unsigned(wx * wy);
    unsigned a = (c00.a * w00 + c10.a * w10 + c01.a * w01 + c11.a * w11 + 32768) >> 16;
    if (!a) return {0, 0, 0, 0};
    unsigned wa00 = w00 * c00.a, wa10 = w10 * c10.a, wa01 = w01 * c01.a, wa11 = w11 * c11.a;
    unsigned wsum = wa00 + wa10 + wa01 + wa11;
    if (!wsum) return {0, 0, 0, 0};
    u8 r = u8((c00.r * wa00 + c10.r * wa10 + c01.r * wa01 + c11.r * wa11 + wsum / 2) / wsum);
    u8 g = u8((c00.g * wa00 + c10.g * wa10 + c01.g * wa01 + c11.g * wa11 + wsum / 2) / wsum);
    u8 b = u8((c00.b * wa00 + c10.b * wa10 + c01.b * wa01 + c11.b * wa11 + wsum / 2) / wsum);
    return {r, g, b, u8(a)};
}

static void icons(State &s) {
    static int cached[22];
    alignas(128) static u8 buffer[PORT_ICON_ROOM];
    auto arc = dComIfGp_getItemIconArchive();
    if (!arc)
        return;
    constexpr int side = State::kIconSide;
    for (int i = 0; i < 22; i++) {
        int id = i == 21 ? int(dItemNo_GREEN_RUPEE_e) : s.slots[i];
        if (id == 255 || cached[i] == id + 1)
            continue;
        if (id == dItemNo_MAGIC_ARROW_e || id == dItemNo_LIGHT_ARROW_e)
            id = dItemNo_BOW_e;
        const char *name = dItem_data::getTexture(id);
        if (!name || !JKRReadTypeResource(buffer, sizeof buffer, 'TIMG', name, arc))
            continue;
        auto &im = *(const native::Image *)buffer;
        if (im.data < 32 || unsigned(im.data) > sizeof buffer || im.dataSize > sizeof buffer - im.data || im.widthLog2 > 10 ||
            im.heightLog2 > 10 || im.halved > 1)
            continue;
        for (int y = 0; y < side; y++)
            for (int x = 0; x < side; x++) {
                auto c = sampleBilinear(im, x, y, side);
                if (!c.a) {
                    s.icons[i][y * side + x] = 0;
                    s.iconAlpha[i][y * side + x] = 0;
                    continue;
                }
                unsigned r = c.r, g = c.g, b = c.b;
                if (i == 21) {
                    r = r * 2 / 5;
                    b = b * 2 / 5;
                }
                s.icons[i][y * side + x] = u16(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3) | 1);
                s.iconAlpha[i][y * side + x] = c.a;
            }
        cached[i] = (i == 21 ? id : s.slots[i]) + 1;
    }
}
