// Included in terminal.cpp. Only the game thread reads game objects. The lower
// LCD thread takes a copy of the published state before drawing.
namespace panel {
extern "C" const u16 touch_art[];
#ifdef WW_OPENING_PAGE
extern "C" const u16 opening_art[];
#else
u16 engraving[320 * 240];
#endif
struct View {
    bool chartView = false, roomPlan = false, roomZoom = false;
    int fps = -1;
    int tab = 0, menu = 0, slot = -1, sector = -1, floor = 0;
    bool songs = false, dev = false;
    int chart = 0, bag = -1, dragX = 0, dragY = 0;
    bool gear = false, drag = false;
    char tip[48] = {};
    u64 until = 0;
    touch::State game;
    minimap::Frame local;
};
View ui, posted, frame;
bool zoomRequested, dirty = true;
int dumpNotice, notice, shownNotice;
u64 dumpUntil;
lcd_effect::Effect effect{0,255,false,true}, displayed{};
bool localMap(const View& v) { return v.tab == 1 && v.local.valid && !v.chartView; }
bool sameMapPage(const View& a, const View& b) {
    return !a.dev && !b.dev && localMap(a) && localMap(b) &&
           a.game.room == b.game.room && a.game.sea == b.game.sea &&
           a.game.current == b.game.current && a.game.floor == b.game.floor &&
           a.game.wind == b.game.wind && a.local.zoom == b.local.zoom &&
           a.roomPlan == b.roomPlan && a.local.coast == b.local.coast && !std::strcmp(a.game.stage, b.game.stage);
}
// Only transfer the large arrays needed by the active page. This keeps
// a map update independent of inventory icon memory and vice versa.
// `rows`: dst has the map as it was before the rows from..to were written.
void copyPage(View& dst, const View& src, bool rows = false) {
    constexpr auto header = offsetof(View, game) + offsetof(touch::State, icons);
    std::memcpy(static_cast<void*>(&dst), &src, header);
    if (src.tab == 0) {
#ifdef WW_GAMEPAD_HD
        std::memcpy(dst.game.icons[7], src.game.icons[7], sizeof src.game.icons[7]);
#else
        std::memcpy(dst.game.icons, src.game.icons, sizeof src.game.icons);
#endif
    }
    dst.local.valid = false;
    if (localMap(src) && rows) {
        const auto& map = src.local;
        std::memcpy(static_cast<void*>(&dst.local), &map, offsetof(minimap::Frame, pixels));
        std::memcpy(dst.local.pixels + map.from * minimap::side, map.pixels + map.from * minimap::side, (map.to - map.from) * minimap::side * sizeof(u16));
    } else if (localMap(src)) dst.local = src.local;
    else if (src.tab == 1 && src.game.floor)
        std::memcpy(dst.game.rooms, src.game.rooms, sizeof src.game.rooms);
}
void present();
LightLock mutex;
u16 scratch[320 * 240];
constexpr u16 col(unsigned v) { return ((v >> 8) & 0xf800) | ((v >> 5) & 0x7e0) | ((v >> 3) & 31); }
constexpr u16 ink = col(0x583619), blue = col(0x145879), gold = col(0xffcf43), white = 65535;
void pixel(int x, int y, u16 c) {
    if (unsigned(x) < 320 && unsigned(y) < 240)
        scratch[x * 240 + 239 - y] = c;
}
// Both the initial page and the partial-update path use the exact same
// paper texel at a given LCD address. Moving the player never drags the grain.
u16 mapTexel(int x, int y, unsigned pigment);
// The border and controls are stationary as the cursor moves. Compare tiles
// in source order, transpose only changed tiles, and flush the affected LCD columns.
bool moveMap(const minimap::Frame& oldMap, const minimap::Frame& nextMap) {
    auto *lcd = reinterpret_cast<u16*>(gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, nullptr, nullptr));
    if (!lcd) return false;
    int left = minimap::side, right = 0;
    for (int y = 0; y < minimap::side; y += 8) {
        const int row = y * minimap::side;
        if (!std::memcmp(oldMap.pixels + row, nextMap.pixels + row, 8 * minimap::side * 2)) continue;
        for (int x = 0; x < minimap::side; x += 8) {
            bool match = true;
            for (int j = 0; j < 8 && match; ++j) {
                const int at = row + j * minimap::side + x;
                match = !std::memcmp(oldMap.pixels + at, nextMap.pixels + at, 16);
            }
            if (match) continue;
            left = std::min(left, x);
            right = std::max(right, x + 8);
            for (int i = 0; i < 8; ++i)
                for (int j = 0; j < 8; ++j)
                    pixel(minimap::left + x + i, minimap::top + y + j, mapTexel(x+i, y+j, nextMap.pixels[row + j * minimap::side + x + i]));
        }
    }
    if (left < right) {
        const int at = (minimap::left + left) * 240;
        const unsigned bytes = (right - left) * 240 * sizeof(u16);
        std::memcpy(lcd + at, scratch + at, bytes);
        GSPGPU_FlushDataCache(lcd + at, bytes);
    }
    return true;
}
void localTerrain() {
    for (int x = 0; x < minimap::side; ++x)
        for (int y = 0; y < minimap::side; ++y)
            pixel(minimap::left + x, minimap::top + y, mapTexel(x, y, frame.local.pixels[y * minimap::side + x]));
}
// The original triangular player cursor, now positioned within the
// sector instead of snapping to its centre. Keep it inside the chart.
void navigator(int left, int top) {
    const auto& g = frame.game;
    if (!g.playing || !g.sea) return;
    const int x = left + std::clamp(g.chartX, 7, 153);
    const int y = top + std::clamp(g.chartY, 7, 153);
    for (int j = -7; j <= 7; ++j)
        for (int i = -7; i <= 7; ++i) {
            const int along = i * g.forwardX + j * g.forwardY;
            const int across = std::abs(i * g.forwardY - j * g.forwardX);
            const int edge = std::min(along + 3 * 256, (6 * 256 - along) * 4 / 9 - across);
            if (edge >= -215)
                pixel(x + i, y + j, edge < 0 ? col(0x352414) : col(0xffea28));
        }
}
bool localTap(int x, int y) {
    if (!localMap(ui)) return false;
    if (x < 125 && y >= 173 && y <= 220) ui.chartView = true;
    else if (x < 125 && y >= 125 && y < 173 && ui.game.ready) {
        if (ui.roomPlan) ui.roomZoom = !ui.roomZoom;
        else zoomRequested = true;
    }
    return true;
}
#include "options.inc"
#ifdef WW_GAMEPAD_HD
#include "gamepad.inc"
#else
// Wind Waker Great Sea nautical navy, warm parchment & antique gold palette.
constexpr u16 navyDeep = col(0x0b1c29), navyMid = col(0x163347), navyLight = col(0x285470), navyEdge = col(0x071119);
constexpr u16 parchBase = col(0xe5d0a2), parchLight = col(0xf6ecd3), parchMid = col(0xd0b580), parchDark = col(0xab8e5a), parchEdge = col(0x7a5e34);
constexpr u16 goldBright = col(0xffd94a), goldMid = col(0xd9a12b), goldDeep = col(0x8a5b10);
constexpr u16 tealBright = col(0x3cb3c4), tealMid = col(0x1a758a), tealDeep = col(0x0f4959), tealInk = col(0x0b4359);
constexpr u16 selFill = col(0x14657a), selInner = col(0x1e839c);
constexpr u16 inkDark = col(0x2e1a0c), inkMuted = col(0x634930), cream = col(0xfff9ea), slateMuted = col(0x786d5b), coral = col(0xd95436);

u16 bgCache[320 * 240];
bool bgReady = false;

u16 parchmentPixel(int x, int y) {
    // Subtle deterministic paper grain + soft edge vignette, computed once into bgCache.
    unsigned h = unsigned(x * 374761393u + y * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    int grain = int((h >> 24) & 7) - 3;
    int fiber = ((x + y * 3) & 7) == 0 ? -2 : 0;
    int edge = (x < 10 || x >= 310 || y < 38 || y >= 212) ? -6 : 0;
    int delta = grain + fiber + edge;
    int r = std::clamp(0xe5 + delta, 0, 255);
    int g = std::clamp(0xd0 + delta, 0, 255);
    int b = std::clamp(0xa2 + delta * 3 / 4, 0, 255);
    return col((unsigned(r) << 16) | (unsigned(g) << 8) | unsigned(b));
}

void hline(int x, int y, int w, u16 c) {
    if (unsigned(y) >= 240) return;
    int x0 = std::max(0, x), x1 = std::min(320, x + w);
    for (int xx = x0; xx < x1; ++xx)
        scratch[xx * 240 + 239 - y] = c;
}

void vline(int x, int y, int h, u16 c) {
    if (unsigned(x) >= 320) return;
    int y0 = std::max(0, y), y1 = std::min(240, y + h);
    if (y0 < y1)
        std::fill_n(scratch + x * 240 + (240 - y1), y1 - y0, c);
}

void pill(int x, int y, int w, int h, u16 c, int r = 4) {
    for (int j = 0; j < h; j++) {
        int d = std::min(j, h - j - 1);
        int pad = d >= r ? 0 : (r - d) * (r - d) / r;
        hline(x + pad, y + j, w - pad * 2, c);
    }
}

void tabShape(int x, int y, int w, int h, u16 c, int r = 5) {
    for (int j = 0; j < h; j++) {
        int pad = j >= r ? 0 : (r - j) * (r - j) / r;
        hline(x + pad, y + j, w - pad * 2, c);
    }
}

void card(int x, int y, int w, int h, u16 fill, u16 border, int r = 4) {
    pill(x, y, w, h, border, r);
    pill(x + 1, y + 1, w - 2, h - 2, fill, std::max(1, r - 1));
}

void ensureBg() {
    if (bgReady) return;
    for (int x = 0; x < 320; ++x)
        for (int y = 0; y < 240; ++y) {
            u16 c = y < 32 ? navyDeep : y >= 218 ? navyDeep : parchmentPixel(x, y);
            scratch[x * 240 + 239 - y] = c;
        }
    // Top rail sheen + gold rule.
    hline(0, 0, 320, navyMid);
    hline(0, 30, 320, goldMid);
    hline(0, 31, 320, goldDeep);
    // Subtle ornamental inner frame on the parchment canvas.
    hline(6, 34, 308, parchDark);
    hline(6, 214, 308, parchDark);
    vline(5, 35, 179, parchDark);
    vline(314, 35, 179, parchDark);
    // Clean Wind Waker antique-gold corner filigree brackets.
    auto corner = [](int cx, int cy, int dx, int dy) {
        for (int i = 0; i < 6; ++i) {
            pixel(cx + i * dx, cy, goldMid);
            pixel(cx, cy + i * dy, goldMid);
        }
        pixel(cx + dx, cy + dy, goldDeep);
        pixel(cx + 2 * dx, cy + 2 * dy, goldMid);
    };
    corner(5, 34, 1, 1);
    corner(314, 34, -1, 1);
    corner(5, 214, 1, -1);
    corner(314, 214, -1, -1);
    // Footer top gold divider + bevel.
    hline(0, 218, 320, goldMid);
    hline(0, 219, 320, navyLight);
    std::memcpy(bgCache, scratch, sizeof bgCache);
    bgReady = true;
}

void drawGlyphs(int left, int y, int maxRight, const char *str, u16 color, int big) {
    auto font = (const u8 *)(touch_art + 320 * 240 + 68 * 68) + big * 256 * 361;
    for (auto p = (const u8 *)str; *p; ++p) {
        auto g = font + *p * 361;
        if (left + g[0] > maxRight)
            break;
        for (int j = 0; j < 20; j++)
            for (int i = 0; i < 18; i++) {
                int a = g[1 + j * 18 + i], xx = left + i, yy = y + j - 16 + (big ? 6 : 4);
                if (!a || unsigned(xx) >= 320 || unsigned(yy) >= 240)
                    continue;
                u16 bg = scratch[xx * 240 + 239 - yy];
                unsigned k = (a + 4) >> 3;
                unsigned fg = (color | (unsigned(color) << 16)) & 0x07e0f81f, back = (bg | (unsigned(bg) << 16)) & 0x07e0f81f;
                unsigned mix = ((fg * k + back * (32 - k)) >> 5) & 0x07e0f81f;
                pixel(xx, yy, mix | (mix >> 16));
            }
        left += g[0];
    }
}

void text(int x, int y, const char *str, u16 color = inkDark, int big = 0, int limit = 300) {
    auto font = (const u8 *)(touch_art + 320 * 240 + 68 * 68) + big * 256 * 361;
    int width = 0;
    for (auto p = (const u8 *)str; *p; ++p)
        width += font[*p * 361];
    int left = x - std::min(width, limit) / 2;
    drawGlyphs(left, y, x + limit / 2 + 1, str, color, big);
}

void textLeft(int left, int y, const char *str, u16 color = inkDark, int big = 0, int limit = 300) {
    drawGlyphs(left, y, left + limit, str, color, big);
}

void sprite(int n, int x, int y, int size = 32) {
    for (int j = 0; j < size; j++)
        for (int i = 0; i < size; i++) {
            u16 c = n == 22 ? touch_art[76800 + (j * 68 / size) * 68 + (i * 68 / size)]
                            : frame.game.icons[n][(j * 32 / size) * 32 + (i * 32 / size)];
            if (c)
                pixel(x + i - size / 2, y + j - size / 2, c);
        }
}

void button(int x, int y, int w, const char *s, bool on = false, int h = 26, bool subtle = false) {
    pill(x, y + 1, w, h, subtle ? navyEdge : parchEdge, 5);
    u16 border = subtle ? navyLight : on ? goldDeep : tealDeep;
    u16 fill = subtle ? navyMid : on ? goldMid : tealMid;
    u16 sheen = subtle ? navyLight : on ? goldBright : tealBright;
    u16 fg = on ? inkDark : cream;
    pill(x, y, w, h, border, 5);
    pill(x + 1, y + 1, w - 2, h - 2, fill, 4);
    hline(x + 4, y + 1, w - 8, sheen);
    text(x + w / 2, y + h / 2, s, fg, 0, w - 8);
}

void sectionBanner(int x, int y, int w, const char *title, u16 titleColor = cream) {
    pill(x, y, w, 20, goldMid, 4);
    pill(x + 1, y + 1, w - 2, 18, navyMid, 3);
    hline(x + 4, y + 1, w - 8, navyLight);
    text(x + w / 2, y + 10, title, titleColor, 0, w - 10);
}

void musicNote(int x, int y, u16 c) {
    // Crisp 7x9 eighth note icon for the Songs button.
    pill(x, y + 5, 4, 3, c, 1);
    vline(x + 3, y, 7, c);
    hline(x + 4, y, 3, c);
    hline(x + 4, y + 1, 3, c);
    pixel(x + 6, y + 2, c);
}

const char *names[] = {"Telescope", "Sail",      "Wind Waker", "Grappling Hook", "Spoils Bag", "Boomerang", "Deku Leaf",
                       "Tingle",    "Picto Box", "Iron Boots", "Magic Armor",    "Bait Bag",   "Hero's Bow", "Bombs",
                       "Bottle",    "Bottle",    "Bottle",     "Bottle",         "Delivery Bag", "Hookshot", "Skull Hammer"};

void notes(const touch::State &s) {
    const char *titles[] = {"Wind's Requiem", "Ballad of Gales", "Command Melody",
                            "Earth God's Lyric", "Wind God's Aria", "Song of Passing"};
    const auto &seq = s.pattern;
    for (int i = 0; i < 6; i++) {
        constexpr int order[] = {0, 1, 2, 5, 3, 4};
        int n = order[i];
        int x = 12 + (i % 2) * 152, y = 40 + (i / 2) * 47;
        card(x, y, 144, 42, parchLight, parchEdge, 4);
        tabShape(x + 1, y + 1, 142, 15, s.songs[n] ? navyMid : slateMuted, 3);
        text(x + 72, y + 8, s.songs[n] ? titles[n] : "Not learned", cream, 0, 136);
        pill(x + 5, y + 19, 134, 19, parchMid, 3);
        if (!s.songs[n]) {
            text(x + 72, y + 28, "-", inkMuted);
            continue;
        }
        int len = int(std::strlen(seq[n]));
        int at = x + 72 - (len - 1) * 10;
        for (auto p = seq[n]; *p; p++, at += 20) {
            for (int k = -8; k <= 8; k++)
                for (int l = -8; l <= 8; l++) {
                    int d = std::abs(k) + std::abs(l);
                    if (d <= 8)
                        pixel(at + k, y + 28 + l, d == 8 ? goldDeep : d == 7 ? cream : goldBright);
                }
            int cx = at + (*p == 'L' ? -4 : *p == 'R' ? 4 : 0);
            int cy = y + 28 + (*p == 'U' ? -4 : *p == 'D' ? 4 : 0);
            pill(cx - 2, cy - 2, 5, 5, navyDeep, 2);
        }
    }
    button(84, 186, 152, "Back to Inventory", false, 25);
}

void inventory(const touch::State &s) {
    if (frame.songs) {
        notes(s);
        return;
    }
    const char *keys[] = {"X", "Y", "ZL/ZR"};
    const char *shortKeys[] = {"X", "Y", "Z"};
    // Top equipped-item bar (3 clean Wind Waker nautical slots).
    for (int i = 0; i < 3; i++) {
        int x = 10 + i * 102, y = 38;
        bool inviting = frame.slot >= 0;
        pill(x, y + 1, 96, 32, parchEdge, 5);
        if (inviting) {
            pill(x, y, 96, 32, navyDeep, 5);
            pill(x + 1, y + 1, 94, 30, goldBright, 4);
            pill(x + 3, y + 3, 90, 26, selFill, 3);
        } else {
            card(x, y, 96, 32, navyMid, goldMid, 5);
            hline(x + 4, y + 1, 88, navyLight);
        }
        int bw = i == 2 ? 44 : 24;
        card(x + 5, y + 5, bw, 22, cream, inviting ? goldDeep : goldMid, 5);
        text(x + 5 + bw / 2, y + 16, keys[i], navyDeep, i != 2, bw - 4);
        int wellX = x + (i == 2 ? 56 : 48), wellW = i == 2 ? 34 : 42;
        card(wellX, y + 4, wellW, 24, navyDeep, inviting ? goldMid : navyLight, 4);
        int b = s.buttons[i];
        int cx = wellX + wellW / 2;
        if (s.playing && b >= 0 && b < 21 && s.slots[b] != 255)
            sprite(b, cx, y + 16, 24);
        else
            text(cx, y + 16, "-", col(0x5d7d92));
    }
    // Recessed 7x3 item grid tray.
    card(10, 75, 300, 107, parchMid, parchEdge, 5);
    for (int i = 0; i < 21; i++) {
        int sx = 15 + (i % 7) * 42, sy = 78 + (i / 7) * 34;
        bool has = s.playing && s.slots[i] != 255;
        int eqIdx = -1;
        if (has) {
            for (int k = 0; k < 3; ++k)
                if (s.buttons[k] == i) eqIdx = k;
        }
        bool sel = has && i == frame.slot;
        if (!has) {
            card(sx, sy, 38, 31, col(0xc4a975), col(0x9e8352), 4);
            // Subtle empty-slot diamond pip.
            pixel(sx + 19, sy + 14, col(0x957b4c));
            hline(sx + 18, sy + 15, 3, col(0x957b4c));
            pixel(sx + 19, sy + 16, col(0x957b4c));
            continue;
        }
        if (sel) {
            // Unmistakable high-contrast deep sea-teal well with bold navy + gold double frame.
            pill(sx, sy, 38, 31, navyDeep, 4);
            pill(sx + 1, sy + 1, 36, 29, goldBright, 3);
            pill(sx + 3, sy + 3, 32, 25, selFill, 2);
            hline(sx + 5, sy + 3, 28, selInner);
        } else if (eqIdx >= 0) {
            pill(sx, sy + 1, 38, 31, parchDark, 4);
            pill(sx, sy, 38, 31, goldDeep, 4);
            pill(sx + 1, sy + 1, 36, 29, goldMid, 3);
            pill(sx + 2, sy + 2, 34, 27, col(0xf8e7ad), 2);
        } else {
            pill(sx, sy + 1, 38, 31, parchDark, 4);
            card(sx, sy, 38, 31, parchLight, parchEdge, 4);
        }
        sprite(i, sx + 19, sy + 15, 26);
        if (eqIdx >= 0) {
            pill(sx + 1, sy + 1, 13, 13, navyDeep, 3);
            text(sx + 7, sy + 8, shortKeys[eqIdx], goldBright, 0, 12);
        }
        if (i == 12 || i == 13) {
            char n[8];
            std::snprintf(n, sizeof n, "%d", i == 12 ? s.arrows : s.bombs);
            pill(sx + 17, sy + 18, 20, 12, navyDeep, 3);
            text(sx + 27, sy + 24, n, cream, 0, 19);
        }
    }
    // Bottom action strip: high-contrast state prompt + Songs button.
    bool selMode = frame.slot >= 0;
    bool hasTip = frame.until > svcGetSystemTick();
    if (selMode) {
        pill(10, 186, 194, 25, navyDeep, 4);
        pill(11, 187, 192, 23, goldMid, 3);
        pill(12, 188, 190, 21, selFill, 2);
    } else {
        card(10, 186, 194, 25, parchLight, parchEdge, 4);
    }
    const char *prompt = hasTip    ? frame.tip
                         : selMode ? "Tap X, Y or ZL/ZR"
                         : s.playing ? "Tap an item to equip"
                                     : "No game loaded";
    text(107, 198, prompt, selMode ? cream : hasTip ? goldDeep : inkDark, 0, 186);
    button(210, 186, 100, "   Songs", false, 25);
    musicNote(234, 194, goldBright);
}

void chart(const touch::State &s) {
    int a = frame.sector >= 0 ? frame.sector : s.playing && s.sea ? s.room - 1 : -1;
    // Ornate nautical map frame on the right.
    pill(138, 39, 171, 171, navyMid, 5);
    pill(140, 41, 167, 167, goldMid, 4);
    pill(142, 43, 163, 163, parchLight, 3);
    if (s.floor) {
        const u16 colors[] = {parchLight, col(0xcbb686), col(0x8c6d42), coral};
        for (int y = 0; y < 154; y++)
            for (int x = 0; x < 154; x++)
                pixel(146 + x, 47 + y, colors[s.rooms[y * 154 + x]]);
        sectionBanner(12, 40, 120, "Dungeon");
        char f[32];
        std::snprintf(f, sizeof f, s.floor < 128 ? "B%d" : "%dF", s.floor < 128 ? 128 - s.floor : s.floor - 127);
        button(14, 68, 32, "-", false, 26);
        button(50, 68, 44, f, true, 26);
        button(98, 68, 32, "+", false, 26);
        button(14, 104, 116, "Current Floor", false, 26);
        auto badge = [](int y, bool ok, const char *yesTxt, const char *noTxt) {
            card(14, y, 116, 24, ok ? parchLight : parchMid, ok ? goldMid : parchDark, 4);
            pill(21, y + 8, 8, 8, ok ? goldMid : slateMuted, 4);
            textLeft(34, y + 12, ok ? yesTxt : noTxt, ok ? inkDark : inkMuted, 0, 92);
        };
        badge(142, s.map, "Map Found", "No Map");
        badge(172, s.compass, "Compass Found", "No Compass");
        return;
    }
    for (int i = 0; i < 49; i++) {
        int x = 143 + (i % 7) * 23, y = 44 + (i / 7) * 23;
        bool known = s.playing && s.known[i];
        bool active = i == a;
        u16 cellBg = active ? goldBright : known ? col(0x5eaeb9) : col(0xd9c496);
        pill(x, y, 22, 22, active ? goldDeep : col(0xb79f70), 2);
        pill(x + 1, y + 1, 20, 20, cellBg, 1);
        if (known) {
            if (!active) hline(x + 2, y + 2, 18, col(0x7ac3cc));
            pill(x + 5, y + 7, 10, 8, col(0x4b7459), 2);
            pill(x + 9, y + 5, 7, 6, col(0x6e9a45), 2);
        }
    }
    navigator(143, 44);
    sectionBanner(12, 40, 120, "Great Sea");
    sprite(22, 72, 97, 56);
    char buf[24] = "Pick a sector";
    if (a >= 0 && a < 49)
        std::snprintf(buf, sizeof buf, "Sector %c%d", 'A' + a / 7, 1 + a % 7);
    card(14, 134, 116, 24, parchLight, parchEdge, 4);
    text(72, 146, buf, tealInk, 0, 108);
    button(14, 168, 116, "My Location", false, 26);
}

constexpr int valueAt = 229, stepAway = 60;
int optRowH(int menu) { return optionCount(menu) > 4 ? 23 : 27; }
int optPitch(int menu) { return optionCount(menu) > 4 ? 25 : 30; }
int optRowY(int menu, int line) { return (optionCount(menu) > 4 ? 63 : 66) + line * optPitch(menu); }
int optRowOf(int menu, int y) {
    const int top = optionCount(menu) > 4 ? 63 : 66;
    const int pitch = optPitch(menu);
    if (y < top) return -1;
    const int line = (y - top) / pitch;
    return line < optionCount(menu) ? line : -1;
}

void options() {
    bool hasTip = frame.until > svcGetSystemTick();
    sectionBanner(12, 38, 296, hasTip ? frame.tip : menuNames[frame.menu], hasTip ? goldBright : cream);
    if (frame.menu == Home) {
        const char *subtitles[] = {"Aspect ratio, HD, blur & FPS", "Audio output & volume levels", "Target lock & camera axes"};
        for (int i = 0; i < 3; i++) {
            int y = 66 + i * 39;
            pill(24, y + 1, 272, 33, parchDark, 5);
            card(24, y, 272, 33, parchLight, goldMid, 5);
            pill(25, y + 1, 6, 31, tealMid, 2);
            textLeft(40, y + 11, menuNames[i + 1], inkDark, 1, 210);
            textLeft(40, y + 24, subtitles[i], inkMuted, 0, 220);
            text(280, y + 16, ">", tealInk, 1);
        }
        button(102, 187, 116, "Terminal", false, 24, true);
        return;
    }
    const int rh = optRowH(frame.menu);
    for (int i = 0; i < optionCount(frame.menu); i++) {
        const auto o = option(frame, frame.menu, i);
        const int y = optRowY(frame.menu, i);
        const int cy = y + rh / 2;
        card(12, y, 296, rh, parchLight, parchEdge, 4);
        textLeft(22, cy, o.label, o.usable ? inkDark : inkMuted, 0, 134);
        if (o.level >= 0) {
            char number[16];
            std::snprintf(number, sizeof number, "%d", o.level);
            pill(valueAt - 44, cy - 7, 88, 14, navyMid, 4);
            if (o.level) {
                int fw = std::max(6, 86 * o.level / settings::kFull);
                pill(valueAt - 43, cy - 6, fw, 12, goldMid, 3);
                hline(valueAt - 41, cy - 5, std::max(0, fw - 4), goldBright);
            }
            text(valueAt, cy, number, o.level >= settings::kFull / 2 ? inkDark : cream, 0, 32);
        } else {
            bool isOn = !std::strcmp(o.value, "On") || !std::strcmp(o.value, "Yes");
            bool isOff = !std::strcmp(o.value, "Off") || !std::strcmp(o.value, "No");
            u16 pillBg = !o.usable ? parchMid : isOn ? tealMid : isOff ? slateMuted : navyMid;
            u16 pillFg = !o.usable ? inkMuted : isOn || isOff ? cream : goldBright;
            pill(valueAt - 48, cy - 8, 96, 16, pillBg, 4);
            text(valueAt, cy, o.value, pillFg, 0, 90);
        }
        if (o.usable) {
            text(valueAt - stepAway, cy, "<", navyMid, 1);
            text(valueAt + stepAway, cy, ">", navyMid, 1);
        }
    }
    if (frame.menu == Graphics) {
        button(32, 188, 118, "Back", false, 24);
        button(170, 188, 118, "Screenshot", false, 24, true);
    } else {
        button(102, 188, 116, "Back", false, 24);
    }
}

void drawFooter(const touch::State &s) {
    const int maxRight = frame.fps >= 0 ? 250 : 312;
    if (frame.tab == 0) {
        if (frame.songs) {
            textLeft(12, 229, "Wind Waker Melodies", cream, 0, maxRight - 14);
        } else {
            sprite(21, 17, 229, 18);
            char money[12];
            std::snprintf(money, sizeof money, "%04d", s.playing ? s.rupees : 0);
            textLeft(29, 229, money, goldBright, 1, 50);
            vline(78, 222, 14, goldDeep);
            const char *info = frame.slot >= 0 ? names[frame.slot]
                             : s.playing       ? "Inventory"
                                               : "No game loaded";
            textLeft(86, 229, info, cream, 0, maxRight - 88);
        }
    } else if (frame.tab == 1) {
        const char *loc = "No game loaded";
        if (localMap(frame)) {
            loc = !std::strcmp(s.stage, "M_NewD2") ? "Dragon Roost Cavern" : tour::label(s.stage, s.room);
        } else if (s.floor) {
            loc = !std::strcmp(s.stage, "M_NewD2") ? "Dragon Roost Cavern" : tour::label(s.stage, s.room);
        } else {
            int a = frame.sector >= 0 ? frame.sector : s.playing && s.sea ? s.room - 1 : -1;
            loc = a >= 0 && a < 49
                      ? (s.playing && (s.known[a] || (s.sea && s.room == a + 1))
                             ? (a == 43 ? "Outset Island" : tour::label("sea", a + 1))
                             : "Unexplored sector")
                  : s.playing ? tour::label(s.stage, s.room)
                              : "No game loaded";
        }
        textLeft(12, 229, loc, cream, 0, maxRight - 14);
    } else {
        const char *sub = frame.menu == Home ? "Wind Waker 3D" : menuNames[frame.menu];
        textLeft(12, 229, sub, col(0x9fb8c8), 0, maxRight - 14);
    }
    if (frame.fps >= 0) {
        char rate[16];
        rateText(rate);
        card(256, 221, 58, 16, navyMid, tealMid, 4);
        text(285, 229, rate, goldBright, 0, 54);
    }
}

void draw() {
    auto &s = frame.game;
    ensureBg();
    std::memcpy(scratch, bgCache, sizeof scratch);
    const char *tabs[] = {"ITEMS", "MAP", "OPTIONS"};
    for (int i = 0; i < 3; i++) {
        bool selected = i == frame.tab;
        int x = 6 + i * 104, w = 100;
        if (selected) {
            tabShape(x, 3, w, 29, goldMid, 5);
            tabShape(x + 1, 4, w - 2, 28, parchBase, 4);
            tabShape(x + 1, 4, w - 2, 11, parchLight, 4);
            hline(x + 5, 4, w - 10, goldBright);
            hline(x + 4, 5, w - 8, goldBright);
            text(x + w / 2, 18, tabs[i], inkDark, 1, w - 8);
        } else {
            tabShape(x, 6, w, 24, navyLight, 4);
            tabShape(x + 1, 7, w - 2, 23, navyMid, 3);
            text(x + w / 2, 18, tabs[i], col(0xc8d8e2), 1, w - 8);
        }
    }
    if (frame.tab == 0)
        inventory(s);
    else if (localMap(frame)) {
        // Ornate frame around the 128x128 live minimap at (149, 68).
        pill(minimap::left - 6, minimap::top - 6, minimap::side + 12, minimap::side + 12, navyMid, 5);
        pill(minimap::left - 4, minimap::top - 4, minimap::side + 8, minimap::side + 8, goldMid, 4);
        pill(minimap::left - 2, minimap::top - 2, minimap::side + 4, minimap::side + 4, parchDark, 2);
        localTerrain();
        sectionBanner(14, 40, 110, "Local Map");
        sprite(22, 69, 95, 50);
        button(14, 132, 110, frame.local.zoom ? "Zoom Out" : "Zoom In", false, 26);
        button(14, 174, 110, s.floor ? "Floors" : "Sea Chart", false, 26);
    } else if (frame.tab == 1)
        chart(s);
    else
        options();
    drawFooter(s);
    present();
}

void tip(const char *msg) {
    std::snprintf(ui.tip, sizeof ui.tip, "%s", msg);
    ui.until = inSeconds(2);
}

void tap(int x, int y) {
    auto &s = ui.game;
    if (y < 32) {
        ui.tab = x < 108 ? 0 : x < 212 ? 1 : 2;
        ui.chartView = false;
        ui.menu = Home;
        ui.songs = false;
        ui.slot = ui.sector = -1;
        ui.floor = 0;
        ui.until = 0;
        return;
    }
    if (y >= 218) return;
    if (ui.tab == 2) {
        if (ui.menu == Home) {
            if (y >= 64 && y < 181 && x >= 24 && x < 296)
                ui.menu = Graphics + (y - 64) / 39, ui.until = 0;
            else if (y >= 185 && x >= 100 && x < 220)
                ui.dev = true;
        } else if (y >= 186) {
            if (ui.menu == Graphics && x >= 165) {
                savePicture();
                tip(std::strstr(gNotice, "Saved:") ? "Screenshot saved" : "Screenshot failed");
            } else if ((ui.menu == Graphics && x < 155) || (ui.menu != Graphics && x >= 100 && x < 220))
                ui.menu = Home, ui.until = 0;
        } else if (const int line = optRowOf(ui.menu, y); line >= 0 && x >= 156) {
            const bool bar = option(ui, ui.menu, line).level >= 0 && std::abs(x - valueAt) <= 46;
            const int level = std::clamp((x - valueAt + 44) * settings::kFull + 44, 0, settings::kFull * 88) / 88;
            ui.until = 0;
            if (const char *notice = choose(ui, ui.menu, line, x < valueAt ? -1 : 1, bar ? level : -1))
                tip(notice);
        }
    } else if (ui.tab == 1) {
        if (localTap(x, y)) return;
        if (s.floor) {
            if (y >= 66 && y < 98 && x >= 12 && x < 134)
                ui.floor = std::clamp(s.floor + (x < 48 ? -1 : x > 96 ? 1 : 0), s.lo, s.hi);
            if (y >= 102 && y <= 134 && x >= 12 && x < 134)
                ui.floor = 0;
        } else if (x >= 143 && x < 304 && y >= 44 && y < 205)
            ui.sector = (y - 44) / 23 * 7 + (x - 143) / 23;
        else if (x >= 12 && x < 134 && y >= 166 && y < 198)
            ui.sector = -1;
    } else if (ui.songs) {
        if (y >= 184)
            ui.songs = false;
    } else if (y >= 184 && x >= 208) {
        ui.songs = true;
        ui.slot = -1;
    } else if (y >= 76 && y < 182 && x >= 13 && x < 307) {
        int colIdx = std::clamp((x - 13) / 42, 0, 6);
        int rowIdx = std::clamp((y - 76) / 34, 0, 2);
        int i = rowIdx * 7 + colIdx;
        ui.until = 0;
        ui.slot = s.playing && s.slots[i] != 255 && ui.slot != i ? i : -1;
        if (ui.slot == 4 || ui.slot == 11 || ui.slot == 18) {
            ui.slot = -1;
            tip("Bag: press START");
        }
    } else if (y >= 36 && y < 73 && ui.slot >= 0 && x >= 10 && x < 310) {
        int btn = std::clamp((x - 10) / 102, 0, 2);
        tip(touch::equip(ui.slot, btn) ? "Equipped" : "Not now");
        ui.slot = -1;
    }
}
#endif
u16 mapTexel(int x, int y, unsigned pigment) {
#ifdef WW_GAMEPAD_HD
    const auto* paper = reinterpret_cast<const u16*>(data(Dungeon));
    const unsigned base = paper[(minimap::left+x)*240 + 239-minimap::top-y];
#else
    ensureBg();
    const unsigned base = bgCache[(minimap::left + x) * 240 + 239 - (minimap::top + y)];
#endif
    if (!pigment) return u16(base);
    const bool water = pigment == minimap::seaWash;
    if (water) pigment = col(0x5dabb3);
    const unsigned opacity = water ? 14 : 28;
    constexpr unsigned mask = 0x07e0f81f;
    const unsigned fg = (pigment | (pigment << 16)) & mask, bg = (base | (base << 16)) & mask;
    const unsigned c = ((fg * opacity + bg * (32-opacity)) >> 5) & mask;
    return u16(c | (c >> 16));
}
void present() {
    auto *lcd = reinterpret_cast<u16*>(gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, nullptr, nullptr));
    if (!lcd) return;
    const auto fx = displayed;
    if (!fx.alpha) std::memcpy(lcd, scratch, sizeof scratch);
    else if (fx.cloth) lcd_effect::applyCloth(fx, lcd, scratch);
    else if (fx.alpha == 255) std::fill_n(lcd, 320 * 240, fx.color);
    else {
        // Fuse tinting with the final copy. Never accumulate tint on the base page.
        constexpr unsigned mask = 0x07e0f81f;
        const unsigned k = (fx.alpha + 4) >> 3, c = fx.color;
        const unsigned fg = ((c | (c << 16)) & mask) * k;
        for (unsigned i = 0; i < 320 * 240; ++i) {
            const unsigned b = scratch[i], bg = (b | (b << 16)) & mask;
            const unsigned v = ((fg + bg * (32 - k)) >> 5) & mask;
            lcd[i] = u16(v | (v >> 16));
        }
    }
    if (shownNotice) {
        const char* label = shownNotice == 1 ? "Dump saved" : "Dump incomplete";
        // Restore the clean base after compositing so a prompt never sticks.
        static u16 saved[192 * 32];
        for (int x = 64; x < 256; ++x) {
            auto* line = scratch + x * 240 + 8;
            std::copy_n(line, 32, saved + (x - 64) * 32);
            std::fill_n(line, 32, col(0x102638));
        }
#ifdef WW_GAMEPAD_HD
        writeLabel(160, 216, label, white, 175, col(0x102638));
#else
        text(160, 216, label, white, 0, 175);
#endif
        for (int x = 64; x < 256; ++x) {
            const int at = x * 240 + 8;
            std::copy_n(scratch + at, 32, lcd + at);
            std::copy_n(saved + (x - 64) * 32, 32, scratch + at);
        }
    }
    GSPGPU_FlushDataCache(lcd, sizeof scratch);
}
void drawOpening() {
#ifdef WW_OPENING_PAGE
    const u8* indices = reinterpret_cast<const u8*>(opening_art + 256);
    for (unsigned i = 0; i < 320*240; ++i) scratch[i] = opening_art[indices[i]];
#else
    std::copy_n(engraving, 320*240, scratch);
#endif
    present();
}
void update(bool force) {
    static u64 next;
    if (effect.cover && !ui.dev) return;
    if (!force && svcGetSystemTick() < next) return;
    const bool mapPage = ui.tab == 1 && !ui.dev;
    next = svcGetSystemTick() + SYSCLOCK_ARM11 / (mapPage && !ui.chartView ? 15 : 5);
    auto &s = ui.game;
    int room = s.room;
    bool playing = s.playing;
    char stage[12];
    std::memcpy(stage, s.stage, 12);
    const int before = s.rupees, previousRate = ui.fps;
    const auto sample = harness::numbers();
    ui.fps = !settings::now.rate ? -1 : sample.step < 30 ? 0 : std::clamp(int(sample.pictures + .5f), 0, 99);
    minimap::enable(mapPage && !ui.chartView);
    const bool reused = minimap::read(ui.local);
    touch::read(s, mapPage, ui.floor, mapPage && !ui.chartView);
    if (!s.playing) ui.local.valid = false;
    if (playing != s.playing || room != s.room || std::strcmp(stage, s.stage)) {
        ui.slot = ui.sector = ui.bag = -1;
        ui.drag = false;
        ui.chart = ui.floor = 0;
        ui.chartView = ui.roomZoom = false;
    }
    // Interaction can be locked by a cutscene even after the room is registered.
    // Keep showing the dimmed room instead of switching to the ocean chart.
    ui.roomPlan = mapPage && !ui.chartView && !ui.local.valid && s.playing && !s.sea &&
                  minimap::roomPlan(ui.local, ui.roomZoom);
    if (mapPage && !ui.chartView && !ui.local.valid && s.playing)
        touch::read(s, true, ui.floor, false);
    // posted has one writer. Both threads only read it until publication below.
    // It gets every map that ui gets, so it holds the last one for as long as its own is valid.
    const bool rows = localMap(posted) && localMap(ui) && ui.roomPlan;
    const int from = rows ? ui.local.from * minimap::side : 0;
    const std::size_t size = (rows ? (ui.local.to - ui.local.from) * minimap::side : std::size(ui.local.pixels)) * sizeof(u16);
    if (!force && ui.fps == posted.fps && sameMapPage(ui, posted) &&
        (reused || !size || !std::memcmp(ui.local.pixels + from, posted.local.pixels + from, size))) return;
    if (!force && mapPage && !posted.dev && posted.tab==1 && ui.fps==posted.fps &&
        ui.sector==posted.sector && ui.chart==posted.chart && !localMap(ui) && !localMap(posted) &&
        touch::sameSea(ui.game,posted.game)) return;
    LightLock_Lock(&mutex);
    copyPage(posted, ui, rows);
    dirty = true;
    LightLock_Unlock(&mutex);
    if (force || mapPage || previousRate != ui.fps || before != s.rupees || playing != s.playing)
        changed();
}
} // namespace panel
