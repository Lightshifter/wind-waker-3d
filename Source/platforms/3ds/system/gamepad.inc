// Personal HD layout. A region points to RGB565 texels followed by coverage.
// No filesystem reads or game pointers on the LCD thread.
#include "gamepad_atlas.hpp"
using namespace hd;
const u8 *data(int id) { return reinterpret_cast<const u8 *>(touch_art) + regions[id].pos; }
void blend(int x, int y, u16 c, unsigned a) {
    if (!a || unsigned(x) >= 320 || unsigned(y) >= 240)
        return;
    u16 &dst = scratch[x * 240 + 239 - y];
    if (a >= 251) {
        dst = c;
        return;
    }
    unsigned k = (a + 4) >> 3;
    constexpr unsigned mask = 0x07e0f81f;
    unsigned f = (c | (unsigned(c) << 16)) & mask, b = (dst | (unsigned(dst) << 16)) & mask;
    unsigned m = ((f * k + b * (32 - k)) >> 5) & mask;
    dst = u16(m | (m >> 16));
}
void page(int id) {
    static_assert(hd::lcdOrder, "Regenerate the private GamePad atlas");
    std::memcpy(scratch, data(id), sizeof scratch);
}
void stamp(int id, int cx, int cy, int size = 0, int opacity = 255) {
    const auto &r = regions[id];
    const u16 *p = reinterpret_cast<const u16 *>(data(id));
    const u8 *a = reinterpret_cast<const u8 *>(p + r.w * r.h);
    const int w = size ? size : r.w, h = size ? size * r.h / r.w : r.h;
    for (int y = 0; y < h; y++) {
        int row = y * r.h / h * r.w;
        for (int x = 0; x < w; x++) {
            int n = row + (size ? x * r.w / w : x);
            blend(cx + x - w / 2, cy + y - h / 2, p[n], a[n] * opacity / 255);
        }
    }
}
// Each glyph starts with its original advance (64 units per em) and
// signed x/y offsets, followed by tightly cropped outline and face masks.
int textUnits(const char *str) {
    int units = 0;
    for (auto p = (const u8 *)str; *p; ++p)
        units += data(strikes[0].ids[*p])[0];
    return units;
}
void writeLabel(int x, int y, const char *str, u16 face = ink, int width = 297, u16 border = col(0xfff3ce), int height = 16,
                bool alignLeft = false) {
    const int units = textUnits(str);
    if (!units || width <= 0)
        return;
    // Choose the widest strike that fits. Never stretch a small mask to
    // make a heading or drop rows of pixels to make the FPS counter.
    const Strike *font = &strikes[0];
    for (const auto &candidate : strikes) {
        if (candidate.height != height)
            continue;
        font = &candidate;
        if (units * font->width <= width * 64)
            break;
    }
    const int natural = (units * font->width + 32) / 64;
    const int span = std::min(width, natural);
    const int left = alignLeft ? x : x - span / 2;
    // Draw all borders first to keep neighbouring outlines off the strokes.
    for (int pass = 0; pass < 2; ++pass) {
        int pen = 0;
        for (auto p = (const u8 *)str; *p; ++p) {
            const int id = font->ids[*p];
            const auto &r = regions[id];
            const auto glyph = data(id);
            const int ox = left + (pen * span + units / 2) / units + s8(glyph[1]);
            const int oy = y + s8(glyph[2]);
            const auto mask = glyph + 3 + pass * r.w * r.h;
            for (int j = 0; j < r.h; ++j)
                for (int i = 0; i < r.w; ++i) {
                    const int a = mask[j * r.w + i];
                    if (a >= 8)
                        blend(ox + i, oy + j, pass ? face : border, pass ? a : a * 7 / 8);
                }
            pen += glyph[0];
        }
    }
}
void number(int x, int y, int n, int w = 36) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%d", n);
    writeLabel(x, y, buf, white, w, col(0x3f220e), 18);
}
void buttonAt(int x, int y, int shape, const char *label, bool on = false) {
    int id = shape + (on ? 4 : 0);
    stamp(id, x, y);
    writeLabel(x, y, label, on ? ink : col(0x163f55), regions[id].w - 12, on ? col(0xffed9f) : col(0xb4ebff));
}
struct Position {
    int slot, x, y;
};
// The GameCube's own order: three rows of seven.
constexpr Position itemAt(int slot) { return {slot, 37 + 41 * (slot % 7), 95 + 38 * (slot / 7)}; }
constexpr int slotOf(int x, int y) { return x < 17 || x >= 304 || y < 76 || y >= 190 ? -1 : (y - 76) / 38 * 7 + (x - 17) / 41; }
constexpr int hotkey[] = {1, 0, 2};
constexpr int bags[] = {24, 36, 48};
const char *titles[] = {"Telescope",    "Sail",      "Wind Waker",         "Grappling Hook",    "Spoils Bag", "Boomerang", "Deku Leaf",
                        "Tingle Tuner", "Picto Box", "Iron Boots", "Magic Armor", "Bait Bag",   "Bow",       "Bombs",
                        "Bottle",      "Bottle",    "Bottle",         "Bottle",   "Delivery Bag",  "Hookshot",     "Skull Hammer"};
int itemRegion(int slot, int id) {
    if (slot >= 14 && slot <= 17) {
        constexpr int bottle[] = {0, 5, 6, 7, 9, 8, 1, 3, 4, 2};
        return Item00 + bottle[std::clamp(id - 80, 0, 9)];
    }
    if (slot < 21) {
        constexpr int fixed[] = {Item10, Collect06, Collect15, Item11, Item23, Item17, Item22, -1,     Item12, Item15, Item16,
                                 Item24, Item18,    Item21,    0,      0,      0,      0,      Item25, Item19, Item20};
        return slot == 8 && id == 0x26 ? Item13 : fixed[slot];
    }
    if (id == 0x1f)
        return Item28;
    if (id >= 0x45 && id <= 0x4b) {
        constexpr int trophy[] = {32, 29, 31, 30, 33, 34, 35};
        return Item00 + trophy[id - 0x45];
    }
    if (id == 0x82 || id == 0x83)
        return id == 0x82 ? Item27 : Item26;
    if (id >= 0x8c && id <= 0x9e) {
        constexpr int post[] = {43, 44, 45, 46, 49, 47, 50, 48, 51, 52, 53, 54, 37, 38, 39, 40, 36, 41, 42};
        return Item00 + post[id - 0x8c];
    }
    return -1;
}
void item(int slot, int x, int y, int w, bool assigned = false) {
    const auto &g = frame.game;
    if (!g.playing || unsigned(slot) >= 56 || g.slots[slot] == 255)
        return;
    const bool selected = slot == frame.slot && !assigned;
    if (selected)
        stamp(Aqua, x, y);
    else if (!assigned && std::find(g.buttons, g.buttons + 3, slot) != g.buttons + 3)
        stamp(Gold, x, y);
    int id = itemRegion(slot, g.slots[slot]);
    if (id >= 0)
        stamp(id, x, y, w);
    else if (slot < 21) {
        // Tingle Tuner exists only on GameCube.
        for (int j = 0; j < w; j++)
            for (int i = 0; i < w; i++) {
                auto c = g.icons[slot][(j * touch::State::kIconSide / w) * touch::State::kIconSide + i * touch::State::kIconSide / w];
                if (c)
                    pixel(x + i - w / 2, y + j - w / 2, c);
            }
    }
    int qty = slot == 13 ? g.bombs : slot == 12 ? g.arrows : g.counts[slot];
    if (!assigned && (qty || slot == 12 || slot == 13))
        number(x + 10, y + 10, qty, 20);
}
void hotbar() {
    for (int k = 0; k < 3; k++) {
        int x = 78 + 100 * k;
        if (frame.slot >= 0)
            stamp(Aqua, x, 52, 34, 165);
        item(frame.game.buttons[hotkey[k]], x, 52, 28, true);
    }
}
void inventory() {
    auto &g = frame.game;
    page(Inventory);
    hotbar();
    if (frame.bag >= 0) {
        writeLabel(160, 88, titles[frame.bag == 0 ? 4 : frame.bag == 1 ? 11 : 18]);
        bool empty = true;
        for (int i = 0; i < 8; i++) {
            int slot = bags[frame.bag] + i;
            if (g.slots[slot] != 255)
                empty = false;
            const int x = 79 + (i % 4) * 54, y = 122 + (i / 4) * 44;
            stamp(Cell, x, y, 46);
            item(slot, x, y, 38);
        }
        if (empty)
            writeLabel(160, 144, "Empty bag");
    } else {
        for (int slot = 0; slot < 21; slot++) {
            const auto p = itemAt(slot);
            stamp(Cell, p.x, p.y);
            item(p.slot, p.x, p.y, 34);
        }
    }
    char rupees[10];
    std::snprintf(rupees, sizeof rupees, "%03d", g.playing ? g.rupees : 0);
    writeLabel(59, 213, rupees, ink, 45, white, 18);
    // The last line belongs to the item in hand, else to the two other pages.
    char hint[48] = "";
    if (frame.until > svcGetSystemTick())
        std::snprintf(hint, sizeof hint, "%s", frame.tip);
    else if (frame.slot >= 0)
        std::snprintf(hint, sizeof hint, "%s:  choose Y, X or Z", frame.slot < 21 ? titles[frame.slot] : "Item");
    if (*hint)
        writeLabel(192, 213, hint, ink, 212);
    else if (frame.bag >= 0)
        buttonAt(258, 213, Small0, "Back");
    else {
        buttonAt(172, 213, Small0, "Songs");
        buttonAt(258, 213, Small0, "Equipment");
    }
    if (frame.drag && frame.slot >= 0)
        item(frame.slot, frame.dragX, frame.dragY, 42, true);
}
void notes() {
    page(Music);
    constexpr const char *names[] = {"Wind's Requiem",    "Ballad of Gales", "Command Melody",
                                     "Earth God's Lyric", "Wind God's Aria", "Song of Passing"};
    constexpr int order[] = {0, 1, 2, 5, 3, 4};
    auto &g = frame.game;
    for (int i = 0; i < 6; i++) {
        int n = order[i], x = 87 + i % 2 * 146, y = 72 + i / 2 * 52;
        if (!g.playing || !g.songs[n]) {
            writeLabel(x, y - 21, "Not learned", col(0x967b47));
            stamp(Divider, x, y, 54, 85);
            continue;
        }
        writeLabel(x, y - 21, names[n], ink, 136);
        auto pattern = g.pattern[n];
        int at = x - (int(std::strlen(pattern)) - 1) * 11;
        for (; *pattern; ++pattern, at += 22) {
            constexpr char directions[] = "CURDL";
            auto dir = std::strchr(directions, *pattern);
            if (dir)
                stamp(Note0 + int(dir - directions), at, y);
        }
    }
    buttonAt(160, 211, Wide0, "Back");
}
void gear() {
    const auto &g = frame.game;
    page(Paper);
    writeLabel(160, 52, "Equipment", ink, 160, col(0xfff3ce), 22);
    stamp(Divider, 79, 52);
    stamp(Divider, 241, 52);
    int sword = g.gear[0], shield = g.gear[1];
    for (int i = 0; i < 3; i++)
        stamp(Side, 64 + 96 * i, 106, 83);
    if (g.playing) {
        int blade = sword == 0x38   ? Collect11
                    : sword == 0x39 ? Collect12
                    : sword == 0x3a ? Collect13
                    : sword == 0x3e ? Collect14
                                    : -1;
        if (blade >= 0)
            stamp(blade, 64, 106);
        if (shield == 0x3b || shield == 0x3c)
            stamp(shield == 0x3b ? Collect04 : Collect05, 256, 106);
    }
    stamp(ShardBase, 160, 106);
    constexpr int shifts[][2] = {{-9, -8}, {-20, 16}, {-11, 12}, {14, 3}, {2, -1}, {5, 18}, {24, 18}, {2, -16}};
    if (g.playing)
        for (int i = 0; i < 8; i++)
            if (g.shards[i])
                stamp(Shard0 + i, 160 + shifts[i][0], 106 + shifts[i][1]);
    for (int i = 0; i < 3; i++) {
        int x = 127 + i * 33;
        stamp(PearlBase, x, 166);
        if (g.playing && g.pearls[i])
            stamp(Pearl0 + (i + 2) % 3, x, 166);
    }
    stamp(Heart, 42, 165);
    stamp(Coin, 225, 165);
    if (g.playing) {
        char b[24];
        std::snprintf(b, sizeof b, "%d / %d", (g.hp + 3) / 4, g.maxHp / 4);
        writeLabel(80, 166, b, ink, 57);
        std::snprintf(b, sizeof b, "%d / %d", g.rupees, g.wallet);
        writeLabel(267, 166, b, ink, 63);
    }
    buttonAt(160, 208, Wide0, "Back");
}
int dungeonId(const char *stage) {
    constexpr const char *ids[] = {"majroom", "M_NewD2", "kindan", "Siren", "M_Dai", "kaze"};
    for (int i = 0; i < 6; i++)
        if (!std::strcmp(stage, ids[i]))
            return i;
    return !std::strcmp(stage, "ma2room") || !std::strcmp(stage, "ma3room") ? 0 : -1;
}
int floorTop(const touch::State &s, int chosen) { return std::max(s.lo, std::min(s.hi, std::max(s.lo + 4, chosen + 2))); }
void dungeon() {
    page(Dungeon);
    const auto &g = frame.game;
    constexpr const char *names[] = {"Forsaken Fortress",     "Dragon Roost Cavern", "Forbidden Woods",
                                     "Tower of the Gods", "Earth Temple", "Wind Temple"};
    int index = dungeonId(g.stage);
    stamp(RoomTitle, 68, 52);
    writeLabel(68, 52, index < 0 ? tour::label(g.stage, g.room) : names[index], ink, 90);
    int top = floorTop(g, g.floor), rows = std::min(5, g.hi - g.lo + 1);
    for (int j = 0; j < rows; j++) {
        int f = top - j, y = 82 + (5 - rows) * 12 + j * 24;
        char name[9];
        if (f == 128)
            std::snprintf(name, sizeof name, "1F");
        else
            std::snprintf(name, sizeof name, f < 128 ? "B%d" : "%dF", std::abs(f - 128));
        stamp(Line, 68, y, 0, 98);
        buttonAt(68, y, Floor0, name, f == g.floor);
        if (f == g.current)
            stamp(Link, 26, y);
    }
    if (g.map)
        stamp(Chart, 34, 210);
    if (g.bossKey)
        stamp(Key, 68, 210);
    if (g.compass)
        stamp(Compass, 102, 210);
    // HD uses individual room panes. The game owns discovery and the active
    // room. Register the two maps in normalized floor space and clip against
    // the game's visibility mask before applying the original HD room art.
    constexpr u16 colors[] = {0, col(0xc4a361), col(0xa17737), col(0xcf551f)};
    // Both floor layers are in the same 154-unit coordinate system.
    const auto project = [](int v) { return (v * minimap::side + minimap::side/2) / 154; };
    int cx = 0, cy = 0, n = 0;
    bool visible = false;
    for (int y = 0; y < 154; y++)
        for (int x = 0; x < 154; x++) {
            auto k = g.rooms[y * 154 + x];
            if (!k)
                continue;
            visible = true;
            if (k == 3) {
                cx += x;
                cy += y;
                n++;
            }
            blend(minimap::left + project(x), minimap::top + project(y), colors[k], k == 1 ? 114 : 188);
        }
    for (auto &layer : hd::rooms) {
        if (layer.map != index || layer.floor != g.floor)
            continue;
        auto &r = regions[layer.id];
        auto *src = data(layer.id);
        for (int y = 0; y < r.h; y++)
            for (int x = 0; x < r.w; x++) {
                int u = x + layer.x - r.w / 2, v = y + layer.y - r.h / 2;
                if (unsigned(u) >= 154 || unsigned(v) >= 154)
                    continue;
                auto k = g.rooms[v * 154 + u];
                if (!k)
                    continue;
                int q = y * r.w + x;
                auto val = reinterpret_cast<const u16 *>(src)[q];
                blend(minimap::left + project(u), minimap::top + project(v), (val & 0xf800) > 0xc000 ? col(0xfff3bf) : colors[k], src[2 * r.w * r.h + q] * 4 / 5);
            }
    }
    if (n)
        stamp(You, minimap::left + std::clamp(project(cx / n), 9, minimap::side-10), minimap::top + project(cy / n), 18);
    if (!g.map && !visible)
        writeLabel(213, 134, "Unexplored", ink, 142);
}
void sea() {
    page(Sea);
    const auto &g = frame.game;
    int here = g.playing && g.sea && g.room >= 1 && g.room <= 49 ? g.room - 1 : -1;
    int at = frame.sector >= 0 ? frame.sector : here;
    bool visited = at >= 0 && g.playing && (g.known[at] || at == here);
    stamp(Ribbon, 72, 49);
    if (visited)
        stamp(Place0 + at, 72, 49);
    else
        writeLabel(72, 49, at >= 0 ? "Unexplored" : "Great Sea", ink, 88);
    constexpr int island[] = {0, 3, 10, 12, 19, 22, 25, 39, 40, 43, 44};
    for (int i = 0; i < 49; i++) {
        int x = 148 + i % 7 * 23, y = 49 + i / 7 * 23;
        if (g.playing && (g.known[i] || i == here)) {
            stamp(Known, x, y, 23);
            for (int j = 0; j < 11; j++)
                if (island[j] == i)
                    stamp(Island0 + j, x, y);
        }
        if (i == at)
            stamp(Crest, x, y, 25);
    }
    navigator(137, 38);
    stamp(MapWindow, 72, 125);
    if (g.playing && g.charts) {
        const auto &t = g.treasure[frame.chart % g.charts];
        char title[32];
        std::snprintf(title, sizeof title, t.type ? "Treasure %d" : "Triforce %d", t.type ? t.number - 8 : t.number);
        stamp(BlueBanner, 72, 76);
        writeLabel(72, 76, title, blue, 92, white);
        if (g.charts > 1) {
            stamp(Arrow0, 37, 102);
            stamp(Arrow1, 107, 102);
        }
        stamp(Scroll, 72, 101, 32);
        if (t.open && t.sector >= 0) {
            stamp(ChartSea, 72, 149);
            const auto *p = data(Detail1_0 + t.sector * 4 + t.sample);
            for (int y = 0; y < 60; y++)
                for (int x = 0; x < 60; x++)
                    blend(42 + x, 119 + y, col(0x93baf0), p[y * 60 + x]);
            stamp(t.complete ? Done : Target, 72 + std::clamp(t.x, -28, 28), 149 + std::clamp(t.y, -28, 28));
        } else {
            if (t.decoded)
                buttonAt(72, 145, Small0, "Open");
            else
                writeLabel(72, 145, "Not deciphered", ink, 90);
        }
    } else {
        stamp(Scroll, 72, 96);
        writeLabel(72, 125, "Treasure", ink, 80);
        writeLabel(72, 141, "Charts", ink, 80);
        writeLabel(72, 164, "No charts", blue, 80);
    }
    stamp(Rose, 72, 205);
    stamp(Wind0 + (g.wind & 7), 72, 205);
    writeLabel(38, 205, "W");
    writeLabel(106, 205, "E");
    stamp(Scroll, 147, 216, 21);
    number(167, 216, g.playing ? g.charts : 0);
    stamp(Chest, 191, 216);
    number(211, 216, g.playing ? g.recovered : 0);
    buttonAt(258, 216, Small0, "My island");
}
// The ragged bar, full from the left up to a level.
void meter(int x, int y, int level) {
    stamp(MeterOff, x, y);
    const auto &r = regions[MeterOn];
    const u16 *p = reinterpret_cast<const u16 *>(data(MeterOn));
    const u8 *a = reinterpret_cast<const u8 *>(p + r.w * r.h);
    const int full = level * r.w / settings::kFull;
    for (int j = 0; j < r.h; j++)
        for (int i = 0; i < full; i++)
            blend(x + i - r.w / 2, y + j - r.h / 2, p[j * r.w + i], a[j * r.w + i]);
}
constexpr int valueAt = 229, stepAway = 58;
void options() {
    page(Paper);
    const bool told = frame.until > svcGetSystemTick();
    writeLabel(160, 52, told ? frame.tip : menuNames[frame.menu], ink, told ? 275 : 106, col(0xfff3ce), told ? 16 : 22);
    if (!told) {
        stamp(Divider, 72, 52);
        stamp(Divider, 248, 52);
    }
    if (frame.menu == Home) {
        for (int i = 0; i < 3; i++)
            stamp(Menu0 + i, 160, 88 + i * 42);
        buttonAt(160, 213, Small0, "Terminal");
        return;
    }
    for (int i = 0; i < optionCount(frame.menu); i++) {
        const auto o = option(frame, frame.menu, i);
        const int y = lineAt(frame.menu, i);
        const u16 color = o.usable ? ink : col(0xa58a5c);
        stamp(Row, 160, y, 0, optionCount(frame.menu) > 4 ? 200 : 255);
        writeLabel(30, y, o.label, color, 126, col(0xfff3ce), 16, true);
        if (o.level >= 0) {
            meter(valueAt, y, o.level);
            number(valueAt, y, o.level, 30);
        } else
            writeLabel(valueAt, y, o.value, o.usable ? blue : color, 88);
        if (o.usable) {
            stamp(Step0, valueAt - stepAway, y);
            stamp(Step1, valueAt + stepAway, y);
        }
    }
    if (frame.menu == Graphics) {
        buttonAt(93, 213, Wide0, "Back");
        buttonAt(227, 213, Wide0, "Screenshot");
    } else
        buttonAt(160, 213, Wide0, "Back");
}
void liveMap() {
    const auto& g = frame.game;
    page(Dungeon);
    // A wash under the artwork tapers into the printed paper. Never draw
    // on the inner frame lines. Map updates only touch the square inside.
    if (frame.local.coast) {
        for (int x = 143; x <= 281; ++x) {
            const int edgeX = std::min(x - 142, 282 - x);
            for (int y = 52; y <= 210; ++y) {
                if (minimap::contains(x, y)) continue;
                const int edgeY = std::min(y - 51, 211 - y);
                const int opacity = std::min({14, 2 * edgeX, edgeY});
                blend(x, y, col(0x5dabb3), opacity * 8);
            }
        }
    }
    localTerrain();
    stamp(Ribbon, 68, 52);
    if (g.sea && g.room >= 1 && g.room <= 49)
        stamp(Place0 + g.room - 1, 68, 52);
    else
        writeLabel(68, 52, "Local map", ink, 93);
    if (g.sea) {
        stamp(Rose, 68, 100);
        stamp(Wind0 + (g.wind & 7), 68, 100);
        writeLabel(34, 100, "W");
        writeLabel(102, 100, "E");
    } else {
        stamp(Link, 68, 88);
        if (g.current && g.floor) {
            char floor[16];
            const int f = g.current - 128;
            if (f) std::snprintf(floor, sizeof floor, f < 0 ? "B%d" : "%dF", std::abs(f));
            else std::strcpy(floor, "1F");
            writeLabel(68, 114, floor);
        } else {
            char label[24];
            std::snprintf(label, sizeof label, "Room %d", g.room + 1);
            writeLabel(68, 114, label);
        }
    }
    buttonAt(68, 149, Small0, frame.local.zoom ? "Zoom out" : "Zoom in");
    buttonAt(68, 193, Small0, g.floor ? "Floors" : "Charts");
}
// On a local map the rate sits below the frame on unmodified page texels.
// A new reading must not redraw all 76,800 pixels or block the game thread.
void drawRate(bool besideWallet) {
    if (frame.fps < 0) return;
    char rate[16];
    rateText(rate);
    if (besideWallet) writeLabel(106, 213, rate, blue, 42, col(0xfff3ce), 12);
    else writeLabel(160, 233, rate, white, 46, col(0x1c1008), 12);
}
void updateMapRate() {
    constexpr int left = 130, right = 190, rows = 18;
    const auto* paper = reinterpret_cast<const u16*>(data(Dungeon));
    auto* lcd = reinterpret_cast<u16*>(gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, nullptr, nullptr));
    if (!lcd) return;
    for (int x = left; x < right; ++x)
        std::memcpy(scratch + x*240, paper + x*240, rows * sizeof(u16));
    drawRate(false);
    for (int x = left; x < right; ++x)
        std::memcpy(lcd + x*240, scratch + x*240, rows * sizeof(u16));
    GSPGPU_FlushDataCache(lcd + left*240, ((right-left-1)*240 + rows) * sizeof(u16));
}
void draw() {
    if (frame.tab == 2)
        options();
    else if (frame.tab == 1) {
        if (localMap(frame))
            liveMap();
        else if (frame.game.floor)
            dungeon();
        else
            sea();
    } else if (frame.songs)
        notes();
    else if (frame.gear)
        gear();
    else
        inventory();
    constexpr int centers[] = {60, 160, 260};
    for (int i = 0; i < 3; i++)
        stamp(Tab00 + i * 2 + (frame.tab == i), centers[i], 21);
    drawRate(frame.tab == 0 && !frame.gear && !frame.songs && frame.slot < 0 && frame.until <= svcGetSystemTick());
    present();
}
void tip(const char *m) {
    std::snprintf(ui.tip, sizeof ui.tip, "%s", m);
    ui.until = inSeconds(2);
}
void cancel() {
    ui.slot = ui.bag = -1;
    ui.menu = Home;
    ui.gear = ui.songs = ui.drag = false;
    ui.until = 0;
}
void assign(int x) {
    if (x < 10 || x >= 310 || ui.slot < 0)
        return;
    int b = hotkey[(x - 10) / 100];
    if (touch::equip(ui.slot, b)) {
        cancel();
        tip("Equipped");
    } else
        tip("Not now");
}
void tap(int x, int y) {
    auto &s = ui.game;
    if (y <= 34) {
        cancel();
        ui.tab = x < 110 ? 0 : x < 210 ? 1 : 2;
        ui.chartView = false;
        ui.floor = 0;
        ui.sector = -1;
        ui.chart = 0;
        return;
    }
    if (ui.tab == 2) {
        if (ui.menu == Home) {
            if (y >= 67 && y < 193 && x >= 60 && x < 260)
                ui.menu = Graphics + (y - 67) / 42, ui.until = 0;
            else if (y >= 197 && x >= 116 && x < 204)
                ui.dev = true;
        } else if (y >= 196) {
            if (ui.menu == Graphics && x >= 160) {
                savePicture();
                tip(std::strstr(gNotice, "Saved:") ? "Screenshot saved" : "Screenshot failed");
            } else if (ui.menu == Graphics || (x >= 98 && x < 222))
                ui.menu = ui.menu == Gyro ? Controls : Home, ui.until = 0;
        } else if (const int line = lineOf(ui.menu, y); line >= 0 && ui.menu == Controls && line == 5) {
            ui.menu = Gyro, ui.until = 0;
        } else if (const int line = lineOf(ui.menu, y); line >= 0 && x >= 150) {
            // On a bar the place counts, beside it and on a word the side.
            const int half = regions[MeterOn].w / 2;
            const bool bar = option(ui, ui.menu, line).level >= 0 && std::abs(x - valueAt) <= half + 4;
            const int level = std::clamp((x - valueAt + half) * settings::kFull + half, 0, settings::kFull * 2 * half) / (2 * half);
            ui.until = 0;
            if (const char *notice = choose(ui, ui.menu, line, x < valueAt ? -1 : 1, bar ? level : -1))
                tip(notice);
        }
        return;
    }
    if (ui.tab == 1) {
        if (localTap(x, y)) return;
        if (s.floor) {
            if (x < 122) {
                int rows = std::min(5, s.hi - s.lo + 1), top = floorTop(s, s.floor);
                int dy = y - (70 + (5 - rows) * 12);
                if (dy >= 0 && dy < rows * 24)
                    ui.floor = top - dy / 24;
                if (y >= 196)
                    ui.floor = 0;
            }
        } else if (x >= 137 && x < 298 && y >= 38 && y < 199) {
            ui.sector = (y - 38) / 23 * 7 + (x - 137) / 23;
        } else if (x < 128 && s.playing && s.charts && y >= 120 && y <= 175) {
            auto &chart = s.treasure[ui.chart % s.charts];
            if (chart.decoded && !chart.open)
                touch::openChart(chart);
        } else if (x < 128 && y >= 87 && y <= 119 && s.charts) {
            ui.chart = (ui.chart + s.charts + (x < 72 ? -1 : 1)) % s.charts;
        } else if (x >= 215 && y >= 199)
            ui.sector = -1;
        return;
    }
    if (ui.gear || ui.songs) {
        if (y >= 191)
            cancel();
        return;
    }
    if (y < 74) {
        assign(x);
        return;
    }
    if (y >= 196 && ui.slot < 0 && ui.until <= svcGetSystemTick() && x >= 130) {
        const bool right = x >= 215;
        if (ui.bag >= 0) {
            if (right)
                cancel();
            return;
        }
        cancel();
        (right ? ui.gear : ui.songs) = true;
        return;
    }
    if (!s.playing)
        return;
    int hit = -1;
    if (ui.bag >= 0) {
        if (x >= 52 && x < 268 && y >= 99 && y < 189)
            hit = bags[ui.bag] + (x - 52) / 54 + 4 * ((y - 99) / 45);
    } else {
        hit = slotOf(x, y);
    }
    ui.until = 0;
    ui.slot = hit >= 0 && s.slots[hit] != 255 && ui.slot != hit ? hit : -1;
    if (ui.slot == 4 || ui.slot == 11 || ui.slot == 18) {
        ui.bag = ui.slot == 4 ? 0 : ui.slot == 11 ? 1 : 2;
        ui.slot = -1;
    }
}
bool stroke(bool down, bool held) {
    static bool moving;
    static int beginX, beginY;
    if (held) {
        touchPosition t;
        hidTouchRead(&t);
        if (down) {
            tap(t.px, t.py);
            moving = ui.slot >= 0 && t.py >= 74;
            beginX = t.px;
            beginY = t.py;
            return true;
        }
        if (!moving)
            return false;
        if (!ui.drag && std::abs(t.px - beginX) + std::abs(t.py - beginY) < 8)
            return false;
        if (ui.drag && ui.dragX == t.px && ui.dragY == t.py)
            return false;
        ui.drag = true;
        ui.dragX = t.px;
        ui.dragY = t.py;
        return true;
    }
    moving = false;
    if (!ui.drag)
        return false;
    ui.drag = false;
    if (ui.dragY >= 34 && ui.dragY < 74)
        assign(ui.dragX);
    return true;
}
