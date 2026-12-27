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
void pill(int x, int y, int w, int h, u16 c, int r = 4) {
    for (int j = 0; j < h; j++) {
        int d = std::min(j, h - j - 1);
        int pad = d >= r ? 0 : (r - d) * (r - d) / r;
        for (int i = pad; i < w - pad; i++)
            pixel(x + i, y + j, c);
    }
}
void text(int x, int y, const char *str, u16 color = ink, int big = 0, int limit = 300) {
    auto font = (const u8 *)(touch_art + 320 * 240 + 68 * 68) + big * 256 * 361;
    int width = 0;
    for (auto p = (const u8 *)str; *p; ++p)
        width += font[*p * 361];
    int left = x - std::min(width, limit) / 2;
    for (auto p = (const u8 *)str; *p; ++p) {
        auto g = font + *p * 361;
        if (left + g[0] > x + limit / 2 + 1)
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
void sprite(int n, int x, int y, int size = 32) {
    for (int j = 0; j < size; j++)
        for (int i = 0; i < size; i++) {
            u16 c = n == 22 ? touch_art[76800 + j * 68 + i] : frame.game.icons[n][j * 32 / size * 32 + i * 32 / size];
            if (c)
                pixel(x + i - size / 2, y + j - size / 2, c);
        }
}
void button(int x, int y, int w, const char *s, bool on = false) {
    pill(x, y + 2, w, 28, col(0xa88658));
    pill(x, y, w, 28, white);
    pill(x + 1, y + 1, w - 2, 26, on ? gold : col(0x72cee6));
    pill(x + 3, y + 2, w - 6, 10, on ? col(0xffe890) : col(0x9ee3f1));
    text(x + w / 2, y + 14, s, on ? ink : blue, 0, w - 4);
}
const char *names[] = {"Telescope", "Sail",      "Wind Waker", "Grappling Hook",    "Spoils Bag", "Boomerang", "Deku Leaf",
                       "Tingle",   "Picto Box", "Iron Boots",  "Magic Armor", "Bait",     "Bow",       "Bombs",
                       "Bottle",   "Bottle",    "Bottle", "Bottle",   "Charts",   "Hookshot",     "Skull Hammer"};
void notes(const touch::State &s) {
    const char *titles[] = {"Wind's Requiem", "Ballad of Gales", "Command Melody",
                            "Earth God's Lyric",    "Wind God's Aria",       "Song of Passing"};
    const auto &seq = s.pattern;
    for (int i = 0; i < 6; i++) {
        constexpr int order[] = {0, 1, 2, 5, 3, 4};
        int n = order[i], x = 86 + i % 2 * 148, y = 47 + i / 2 * 52;
        text(x, y, s.songs[n] ? titles[n] : "Not learned");
        pill(x - 71, y + 10, 142, 29, col(0xe1d2a9));
        if (!s.songs[n]) {
            text(x, y + 24, "-");
            continue;
        }
        int at = x - (int(std::strlen(seq[n])) - 1) * 11;
        for (auto p = seq[n]; *p; p++, at += 22) {
            for (int k = -10; k <= 10; k++)
                for (int l = -10; l <= 10; l++) {
                    int d = std::abs(k) + std::abs(l);
                    if (d <= 10)
                        pixel(at + k, y + 24 + l, d == 10 ? white : d == 9 ? ink : gold);
                }
            int cx = at + (*p == 'L' ? -5 : *p == 'R' ? 5 : 0), cy = y + 24 + (*p == 'U' ? -5 : *p == 'D' ? 5 : 0);
            pill(cx - 3, cy - 3, 7, 7, ink, 3);
        }
    }
    button(84, 197, 152, "Back to inventory");
}
void inventory(const touch::State &s) {
    if (frame.songs) {
        notes(s);
        return;
    }
    const char *keys[] = {"X", "Y", "ZL / ZR"};
    for (int i = 0; i < 3; i++) {
        int x = 14 + i * 99;
        pill(x, 38, 94, 34, frame.slot >= 0 ? gold : col(0x727569));
        pill(x + 2, 40, 90, 30, col(0xa9aa9b));
        pill(x + 5, 43, i == 2 ? 48 : 25, 24, white, 10);
        text(x + (i == 2 ? 29 : 17), 55, keys[i], ink, i != 2);
        int b = s.buttons[i];
        if (s.playing && b >= 0 && b < 21 && s.slots[b] != 255)
            sprite(b, x + 68, 55);
        else
            text(x + 68, 55, "-");
    }
    // Continuous folded bands, with a separate halo for assigned items.
    for (int y = 77; y < 190; ++y) {
        int shift = std::abs(y - 133) * 2 / 5;
        for (int x = 12; x < 308; ++x) {
            int u = x - shift;
            if (u < 6 || x + shift > 313)
                continue;
            if (u < 84 || (u > 93 && u < 139) || u > 148)
                pixel(x, y, col(0xcecfc1));
            else if (u < 88 || u > 143)
                pixel(x, y, col(0xdfd3ad));
        }
    }
    for (int i = 0; i < 21; i++) {
        int x = 34 + (i % 7) * 42, y = 95 + i / 7 * 38;
        bool has = s.playing && s.slots[i] != 255;
        if (has && (i == s.buttons[0] || i == s.buttons[1] || i == s.buttons[2] || i == frame.slot)) {
            for (int a = -18; a <= 18; a++)
                for (int b = -18; b <= 18; b++) {
                    int r = a * a + b * b;
                    if (r < 330)
                        pixel(x + a, y + b,
                              i == frame.slot ? gold
                              : r < 190       ? col(0xffec68)
                              : r < 260       ? col(0xf8e78a)
                                              : col(0xe5df9f));
                }
        }
        if (has) {
            sprite(i, x, y);
            if (i == 12 || i == 13) {
                char n[8];
                std::snprintf(n, sizeof n, "%d", i == 12 ? s.arrows : s.bombs);
                pill(x - 1, y + 4, 20, 14, blue);
                text(x + 9, y + 11, n, white);
            }
        } else
            pill(x - 1, y - 1, 3, 3, col(0xaba999), 1);
    }
    sprite(21, 26, 210, 24);
    char money[12];
    std::snprintf(money, sizeof money, "%04d", s.playing ? s.rupees : 0);
    text(61, 210, money, ink, 1);
    button(210, 196, 96, "Songs");
    text(146, 210,
         frame.until > svcGetSystemTick() ? frame.tip
         : frame.slot >= 0                ? names[frame.slot]
         : s.playing                      ? "Tap an item"
                                          : "No game loaded",
         blue, 0, 122);
}
void chart(const touch::State &s) {
    int a = frame.sector >= 0 ? frame.sector : s.playing && s.sea ? s.room - 1 : -1;
    pill(139, 42, 168, 168, col(0xb39863));
    pill(141, 44, 164, 164, col(0xefdba5));
    if (s.floor) {
        const u16 colors[] = {col(0xefdba5), col(0xcab782), col(0x947344), col(0xde5030)};
        for (int y = 0; y < 154; y++)
            for (int x = 0; x < 154; x++)
                pixel(146 + x, 49 + y, colors[s.rooms[y * 154 + x]]);
        text(75, 54, "Dungeon", ink, 1);
        char f[32];
        std::snprintf(f, sizeof f, s.floor < 128 ? "B%d" : "%dF", s.floor < 128 ? 128 - s.floor : s.floor - 127);
        button(15, 75, 33, "-");
        button(52, 75, 46, f, true);
        button(102, 75, 33, "+");
        button(16, 114, 117, "Current floor");
        text(75, 161, s.map ? "Map found" : "No map");
        text(75, 183, s.compass ? "Compass found" : "No compass");
        text(160, 219, !std::strcmp(s.stage, "M_NewD2") ? "Dragon Roost Cavern" : tour::label(s.stage, s.room));
        return;
    }
    for (int i = 0; i < 49; i++) {
        int x = 143 + i % 7 * 23, y = 46 + i / 7 * 23;
        bool known = s.playing && s.known[i];
        pill(x, y, 22, 22, i == a ? gold : known ? col(0x8bced5) : col(0xd4bf90), 1);
        if (known) {
            pill(x + 6, y + 7, 10, 8, col(0x557561));
            pill(x + 10, y + 5, 6, 6, col(0x719342));
        }
    }
    navigator(143, 46);
    text(75, 55, "Great Sea", ink, 1);
    sprite(22, 75, 105, 68);
    char buf[24] = "Pick a sector";
    if (a >= 0 && a < 49)
        std::snprintf(buf, sizeof buf, "Sector %c%d", 'A' + a / 7, 1 + a % 7);
    text(74, 156, buf, blue, 1);
    button(15, 177, 116, "My location");
    text(160, 219,
         a >= 0 && a < 49
             ? (s.playing && (s.known[a] || (s.sea && s.room == a + 1)) ? (a == 43 ? "Outset Island" : tour::label("sea", a + 1))
                                                                        : "Unexplored sector")
         : s.playing ? tour::label(s.stage, s.room)
                     : "No game loaded");
}
constexpr int valueAt = 232, stepAway = 62;
void options() {
    text(160, 52, frame.until > svcGetSystemTick() ? frame.tip : menuNames[frame.menu], ink, 1);
    if (frame.menu == Home) {
        for (int i = 0; i < 3; i++)
            button(65, 74 + i * 42, 190, menuNames[i + 1]);
        button(112, 200, 96, "Terminal");
        return;
    }
    for (int i = 0; i < optionCount(frame.menu); i++) {
        const auto o = option(frame, frame.menu, i);
        const int y = lineAt(frame.menu, i);
        pill(19, y - 11, 282, 23, col(0xded0aa));
        text(90, y, o.label, ink, 0, 132);
        if (o.level >= 0) {
            char number[16];
            std::snprintf(number, sizeof number, "%d", o.level);
            pill(valueAt - 42, y - 7, 84, 14, col(0xb39863));
            if (o.level)
                pill(valueAt - 42, y - 7, 84 * o.level / settings::kFull, 14, gold);
            text(valueAt, y, number);
        } else
            text(valueAt, y, o.value, blue, 0, 96);
        if (o.usable) {
            text(valueAt - stepAway, y, "<", ink, 1);
            text(valueAt + stepAway, y, ">", ink, 1);
        }
    }
    button(frame.menu == Graphics ? 40 : 105, 200, 110, "Back");
    if (frame.menu == Graphics)
        button(170, 200, 110, "Screenshot");
}
void draw() {
    auto &s = frame.game;
    for (int x = 0; x < 320; x++)
        for (int y = 0; y < 240; y++) {
            int src = 34 + y * 206 / 240;
            pixel(x, y, y < 7 + (x * 13 % 5) / 2 ? col(0x345664) : touch_art[src * 320 + x]);
        }
    const char *tabs[] = {"ITEMS", "MAP", "OPTIONS"};
    for (int i = 0; i < 3; i++) {
        // Each cloth tab has its own position, bevel and shadow.
        bool selected = i == frame.tab;
        constexpr int centers[]{60, 160, 260};
        int x = centers[i], y = selected ? 16 : 11;
        int half = 46 + (selected ? 1 : -1);
        for (int u = -half; u <= half; ++u) {
            int h = (selected ? 34 : 26) + std::abs(u) / 26;
            int tx = 55 + i * 105 + u * 43 / half;
            for (int v = 0; v < h + 3; v++) {
                int d = std::min(half - std::abs(u), h - v - 1);
                u16 c = touch_art[(v * 24 / h) * 320 + tx];
                if (d < 0)
                    c = d == -1 ? col(0x907e60) : col(0xd0c4a1);
                else if (d == 0)
                    c = white;
                else if (d == 1)
                    c = touch_art[24 * 320 + tx];
                else if (d == 2)
                    c = touch_art[25 * 320 + tx];
                pixel(x + u, v, c);
            }
        }
        for (int u = -1; u <= 1; u++)
            for (int v = -1; v <= 1; v++)
                text(x + u, y + v, tabs[i], i == 0 ? blue : i == 1 ? col(0x9d580b) : col(0x347523), 1);
        text(x, y, tabs[i], white, 1);
    }
    if (frame.tab == 0)
        inventory(s);
    else if (localMap(frame)) {
        localTerrain();
        text(68, 61, "Local map", ink, 1);
        sprite(22, 68, 101, 52);
        button(15, 132, 105, frame.local.zoom ? "Zoom out" : "Zoom in");
        button(15, 180, 105, s.floor ? "Floors" : "Charts");
    } else if (frame.tab == 1)
        chart(s);
    else
        options();
    if (frame.fps >= 0) {
        char rate[16];
        rateText(rate);
        text(160, 233, rate);
    }
    present();
}
void tip(const char *msg) {
    std::snprintf(ui.tip, sizeof ui.tip, "%s", msg);
    ui.until = inSeconds(2);
}
void tap(int x, int y) {
    auto &s = ui.game;
    if (y < 34) {
        ui.tab = x < 110 ? 0 : x < 210 ? 1 : 2;
        ui.chartView = false;
        ui.menu = Home;
        ui.songs = false;
        ui.slot = ui.sector = -1;
        ui.floor = 0;
        ui.until = 0;
        return;
    }
    if (ui.tab == 2) {
        if (ui.menu == Home) {
            if (y >= 67 && y < 193 && x >= 65 && x < 255)
                ui.menu = Graphics + (y - 67) / 42, ui.until = 0;
            else if (y >= 197 && x >= 112 && x < 208)
                ui.dev = true;
        } else if (y >= 197) {
            if (ui.menu == Graphics && x >= 160) {
                savePicture();
                tip(std::strstr(gNotice, "Saved:") ? "Screenshot saved" : "Screenshot failed");
            } else if (ui.menu == Graphics || (x >= 105 && x < 215))
                ui.menu = Home, ui.until = 0;
        } else if (const int line = lineOf(ui.menu, y); line >= 0 && x >= 150) {
            const bool bar = option(ui, ui.menu, line).level >= 0 && std::abs(x - valueAt) <= 46;
            const int level = std::clamp((x - valueAt + 42) * settings::kFull + 42, 0, settings::kFull * 84) / 84;
            ui.until = 0;
            if (const char *notice = choose(ui, ui.menu, line, x < valueAt ? -1 : 1, bar ? level : -1))
                tip(notice);
        }
    } else if (ui.tab == 1) {
        if (localTap(x, y)) return;
        if (s.floor) {
            if (y >= 74 && y < 106 && x < 137)
                ui.floor = std::clamp(s.floor + (x < 50 ? -1 : x > 100 ? 1 : 0), s.lo, s.hi);
            if (y >= 112 && y <= 146 && x < 137)
                ui.floor = 0;
        } else if (x >= 143 && x < 304 && y >= 46 && y < 207)
            ui.sector = (y - 46) / 23 * 7 + (x - 143) / 23;
        else if (x < 137 && y >= 175 && y < 210)
            ui.sector = -1;
    } else if (ui.songs) {
        if (y >= 194)
            ui.songs = false;
    } else if (y >= 194 && x >= 208) {
        ui.songs = true;
        ui.slot = -1;
    } else if (y >= 77 && y < 191 && x >= 13 && x < 307) {
        int i = (y - 77) / 38 * 7 + (x - 13) / 42;
        ui.until = 0;
        ui.slot = s.playing && s.slots[i] != 255 && ui.slot != i ? i : -1;
        if (ui.slot == 4 || ui.slot == 11 || ui.slot == 18) {
            ui.slot = -1;
            tip("Bag: press START");
        }
    } else if (y >= 36 && y < 75 && ui.slot >= 0 && x >= 14 && x < 311) {
        tip(touch::equip(ui.slot, (x - 14) / 99) ? "Equipped" : "Not now");
        ui.slot = -1;
    }
}
#endif
u16 mapTexel(int x, int y, unsigned pigment) {
#ifdef WW_GAMEPAD_HD
    const auto* paper = reinterpret_cast<const u16*>(data(Dungeon));
    const unsigned base = paper[(minimap::left+x)*240 + 239-minimap::top-y];
#else
    const unsigned base = touch_art[(34 + (minimap::top+y)*206/240)*320 + minimap::left+x];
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
