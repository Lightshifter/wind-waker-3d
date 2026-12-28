#include "terminal.hpp"
#include "port/touch.hpp"
#include "port/minimap.hpp"
#include "port/lcd_effect.hpp"
#include "port/cutscene.hpp"

#include "port/harness.hpp"
#include "port/host.hpp"
#include "port/log.hpp"
#include "port/mixer.hpp"
#include "port/picture.hpp"
#include "port/settings.hpp"
#include "port/tour.hpp"

#include <3ds.h>
#include <sys/iosupport.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>

#include <sys/stat.h>
#include <cerrno>

namespace os { const void* dumpArena(unsigned& size); bool prologue(u16*); }
namespace port { bool dumpRecentLog(const char* path); }

namespace terminal {
namespace {

#define OFF "\x1b[0m"
#define HEAD "\x1b[33;1m"
#define DIM "\x1b[37m"
#define VALUE "\x1b[37;1m"
#define GOOD "\x1b[32;1m"
#define BAD "\x1b[31;1m"
#define KEY "\x1b[36;1m"
#define END OFF "\x1b[K"

// The text has 40 columns and 30 rows of 8 pixels. Nothing is ever written into the last cell: the screen would move up.
constexpr int kListRow = 6, kListRows = 20;

const devoptab_t* gScreen;
Thread gPainter;
LightEvent gChanged;
LightLock gLcd;

enum Page { Stats, Zones, Test };
int gPage;
int gStage, gRoom, gTop;             // Chosen in ZONES: a stage, a room of it; the first line of the list
int gMode;                           // Chosen in TEST
unsigned gRepeat;
char gNotice[40];
u64 gNoticeUntil, gExitUntil;
bool gPadTaken;
volatile bool gOver;

void write(const char* format, va_list args) {
    char text[512];
    const int n = std::vsnprintf(text, sizeof text, format, args);
    if (gScreen && n > 0) gScreen->write_r(nullptr, nullptr, text, std::min<std::size_t>(std::size_t(n), sizeof text - 1));
}
void at(int row, int column, const char* format, ...) __attribute__((format(printf, 3, 4)));
void at(int row, int column, const char* format, ...) {
    print("\x1b[%d;%dH", row, column);
    va_list args;
    va_start(args, format);
    write(format, args);
    va_end(args);
}

u64 inSeconds(unsigned s) { return svcGetSystemTick() + u64(s) * SYSCLOCK_ARM11; }
void changed() { LightEvent_Signal(&gChanged); }
void say(const char* format, ...) __attribute__((format(printf, 1, 2)));
void say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vsnprintf(gNotice, sizeof gNotice, format, args);
    va_end(args);
    gNoticeUntil = inSeconds(4);
}

// ---- Buttons on the screen ----

struct Button { int row, column, height, width; };
constexpr Button kTabs[4]{{2, 1, 3, 10}, {2, 11, 3, 10}, {2, 21, 3, 10}, {2, 31, 3, 9}};
constexpr Button kModes[]{{5, 1, 2, 39}, {7, 1, 2, 39}, {9, 1, 2, 39}, {11, 1, 2, 39}, {13, 1, 2, 39}};
constexpr Button kStart{16, 1, 3, 39}, kPicture{19, 1, 2, 19}, kGoOn{19, 21, 2, 19}, kShape{25, 1, 3, 39};
constexpr tour::Mode kModeOrder[]{tour::Everything, tour::Random, tour::Main, tour::Stages, tour::Rooms};
constexpr const char* kModeNames[]{"TEST EVERYTHING", "MAIN ZONES", "ALL STAGES", "ALL ROOMS", "RANDOM"};

bool hit(const Button& b, int row, int column) { return row >= b.row && row < b.row + b.height && column >= b.column && column < b.column + b.width; }
void button(const Button& b, const char* label, int style) {
    const char* colours = style == 2 ? "\x1b[42m\x1b[30m" : style == 1 ? "\x1b[46m\x1b[30m" : "\x1b[44m\x1b[37;1m";
    char line[41];
    const int length = std::min(int(std::strlen(label)), b.width);
    for (int r = 0; r < b.height; ++r) {
        std::memset(line, ' ', std::size_t(b.width));
        line[b.width] = 0;
        if (r == b.height / 2) std::memcpy(line + (b.width - length) / 2, label, std::size_t(length));
        at(b.row + r, b.column, "%s%s" OFF, colours, line);
    }
}

// ---- Pages ----

void drawStats(const harness::Numbers& n) {
    const float free = 1 - n.game / std::max(n.stepLength, 1.f);
    at(6, 1, HEAD " PERFORMANCE" END);
    at(7, 1, DIM "  Step " VALUE "%5.1f ms %s%5.1f fps" DIM "  free " VALUE "%3.0f%%" END, double(n.game), n.pictures >= 58 ? GOOD : n.pictures >= 48 ? HEAD : BAD, double(n.pictures), double(free * 100));
    at(8, 1, DIM "  Paint " VALUE "%4.1f" DIM " Build " VALUE "%4.1f" DIM " GPU " VALUE "%4.1f" DIM " most " VALUE "%4.1f" END, double(n.paint), double(n.build), double(n.gpu), double(n.mostGame));
    const int speed = int(n.speed * 100 + 0.5f);
    at(9, 1, DIM "  Game speed %s%3d%%" DIM "  repeated pictures " VALUE "%u" END, speed >= 97 ? GOOD : speed >= 85 ? HEAD : BAD, speed, n.late);
    at(10, 1, HEAD " SCENE" END);
    at(11, 1, DIM "  Stage " VALUE "%-8.8s" DIM " room " VALUE "%d" DIM " layer " VALUE "%d" END, n.stage, n.room, n.layer);
    at(12, 1, DIM "  %-30.30s" END, tour::label(n.stage, n.room));
    at(13, 1, DIM "  Draws " VALUE "%u" DIM "  triangles " VALUE "%u" DIM "  lost %s%u" END, n.draws, n.triangles, n.lost ? BAD : VALUE, n.lost);
    at(14, 1, DIM "  Pos " VALUE "%.0f %.0f %.0f" END, double(n.place[0]), double(n.place[1]), double(n.place[2]));
    const mixer::Numbers m = mixer::numbers();
    at(15, 1, DIM "  Sound " VALUE "%2u" DIM " voices" END, m.voices);
    at(16, 1, HEAD " MEMORY" END);
    at(17, 1, DIM "  Linear free " VALUE "%5.1f MB" DIM "  Game heap " VALUE "%5.1f MB" END, double(linearSpaceFree()) / 1048576, double(n.heaps[2]) / 1024);
    at(18, 1, DIM "  Archives " VALUE "%5.1f MB" DIM "  Scene " VALUE "%5.1f MB" END, double(n.heaps[3]) / 1024, double(n.heaps[1]) / 1024);
    at(19, 1, END);
    at(20, 1, HEAD " CONTROLS" END);
    at(21, 1, KEY "  START+SELECT" DIM " automatic test on/off" END);
    at(22, 1, KEY "  L+R+SELECT" DIM " game dump to SD" END);
    at(28, 1, KEY "   TOUCH HERE TO RETURN TO THE GAME" END);
    at(23, 1, KEY "  ZONES" DIM " tab: travel to any stage" END);
    const bool wide = picture::shape() == picture::Shape::Wide;
    button(kShape, wide ? "SCREEN: 5:3 WIDE (touch = 4:3)" : "SCREEN: 4:3 ORIGINAL (touch = 5:3)", wide ? 0 : 2);
}

void drawZones() {
    at(5, 1, DIM " %u stages, %u rooms" END, tour::kStageCount, tour::kRoomCount);
    for (int n = 0; n < kListRows; ++n) {
        const int index = gTop + n;
        if (index >= int(tour::kStageCount)) {
            at(kListRow + n, 1, "\x1b[K");
            continue;
        }
        const tour::Stage& s = tour::kStages[index];
        const bool on = index == gStage;
        const int room = tour::kRooms[s.first + (on ? gRoom : 0)].room;
        at(kListRow + n, 1, "%s%c%-7.7s %-22.22s %c%02d " END, on ? "\x1b[42m\x1b[30m" : index & 1 ? "\x1b[40m\x1b[37;1m" : "\x1b[40m\x1b[37m", on ? '>' : ' ', s.name, on ? tour::label(s.name, room) : s.label, on ? 'r' : 'x', on ? room : int(s.rooms));
    }
    const tour::Stage& s = tour::kStages[gStage];
    const tour::Room& r = tour::kRooms[s.first + gRoom];
    at(26, 1, DIM " Room " VALUE "%d" DIM " (%d/%d) point " VALUE "%d" END, r.room, gRoom + 1, s.rooms, r.point);
    at(27, 1, KEY " A" DIM " go " KEY "<>" DIM " room " KEY "L/R" DIM " page " KEY "B" DIM " back" END);
}

void drawTest() {
    const tour::State t = tour::state();
    char label[48];
    for (unsigned i = 0; i < std::size(kModeOrder); ++i) {
        const tour::Mode mode = kModeOrder[i];
        const bool on = t.running ? t.mode == mode : gMode == int(i);
        std::snprintf(label, sizeof label, "%s %s (%u zones)", !on ? "SELECT:" : t.running ? "RUNNING:" : "SELECTED:", kModeNames[mode], tour::count(mode));
        button(kModes[i], label, on ? 2 : 0);
    }
    button(kStart, t.running ? "STOP TEST" : "START TEST  (or START+SELECT)", t.running ? 1 : 0);
    button(kPicture, "SAVE PICTURE", 0);
    tour::Mode mode;
    unsigned next = 0;
    const bool broken = !t.running && tour::unfinished(mode, next);
    if (broken) std::snprintf(label, sizeof label, "GO ON AT %u", next + 2);
    button(kGoOn, broken ? label : "NOTHING LEFT OPEN", broken ? 1 : 0);
    if (t.running) {
        at(22, 1, HEAD " Zone " VALUE "%u/%u %s" DIM " r%d" END, std::min(t.at + 1, t.count), t.count, t.stage ? t.stage : "", t.room);
        at(23, 1, DIM " %-30.30s" END, t.label ? t.label : "");
        at(24, 1, DIM " Elapsed " VALUE "%u:%02u" DIM "  failed " VALUE "%u" END, unsigned(t.seconds) / 60, unsigned(t.seconds) % 60, t.failures);
        at(25, 1, DIM " tour/%s" END, t.folder);
        at(26, 1, END);
    } else {
        at(22, 1, DIM " Pictures and times are saved in" END);
        at(23, 1, VALUE " /3ds/WindWaker/tour/NNN/" END);
        if (t.count) at(24, 1, GOOD " TESTS FINISHED" DIM ": %u zones, %u failed" END, t.at, t.failures);
        else at(24, 1, END);
        at(25, 1, DIM " Reopen after an interruption to" END);
        at(26, 1, DIM " continue at the next zone." END);
    }
}

void draw(bool clear) {
    const harness::Numbers n = harness::numbers();
    if (clear) print("\x1b[2J");
    at(1, 1, KEY " WIND WAKER DEV" DIM " %-8.8s " VALUE "%4.1ffps %3d%%" END, n.stage ? n.stage : "", double(n.pictures), int(n.speed * 100 + 0.5f));
    button(kTabs[0], "STATS", gPage == Stats ? 2 : 0), button(kTabs[1], "ZONES", gPage == Zones ? 2 : 0);
    button(kTabs[2], "TEST", gPage == Test ? 2 : tour::state().running ? 1 : 0), button(kTabs[3], "EXIT", svcGetSystemTick() < gExitUntil ? 1 : 0);
    if (gPage == Zones) drawZones();
    else if (gPage == Test) drawTest();
    else if (n.stage) drawStats(n);
    if (svcGetSystemTick() < gNoticeUntil) at(29, 1, HEAD " %-38.38s" OFF, gNotice);
    else at(29, 1, "\x1b[K");
    if (u8* pixels = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, nullptr, nullptr)) GSPGPU_FlushDataCache(pixels, 320 * 240 * 2);
}

// The LCD worker runs at a lower priority than the game.
void savePicture();
#include "touch.inc"
void paint(void*) {
    for (int shown = -1; !gOver;) {
        settings::keep(); // The card takes its time: here nobody waits for it
        const int page = gPage;
        LightLock_Lock(&gLcd);
        LightLock_Lock(&panel::mutex);
        const bool cover = panel::effect.cover && !panel::posted.dev;
        const bool repaint = panel::dirty || panel::effect.cover != panel::displayed.cover;
        const bool tint = panel::displayed != panel::effect;
        const bool overlay = panel::shownNotice || panel::notice;
        panel::shownNotice = panel::notice;
        const bool moved = repaint && !overlay && !cover && !tint && !panel::effect.alpha &&
#ifndef WW_GAMEPAD_HD
            panel::frame.fps == panel::posted.fps &&
            panel::frame.battery == panel::posted.battery &&
            panel::frame.charging == panel::posted.charging &&
#endif
            panel::sameMapPage(panel::frame, panel::posted) &&
            panel::moveMap(panel::frame.local, panel::posted.local);
#ifdef WW_GAMEPAD_HD
        const bool counter = moved && panel::frame.fps != panel::posted.fps;
#endif
        if (repaint) panel::copyPage(panel::frame, panel::posted);
        panel::dirty = false;
        panel::displayed = panel::effect;
        LightLock_Unlock(&panel::mutex);
        if (!panel::frame.dev) {
#ifdef WW_GAMEPAD_HD
            if (counter) panel::updateMapRate();
#endif
            if (repaint && cover) panel::drawOpening();
            else if (repaint && !moved) panel::draw();
            else if (tint) panel::present();
            LightLock_Unlock(&gLcd);
            shown = -1;
            LightEvent_WaitTimeout(&gChanged, 500'000'000);
            continue;
        }
        draw(page != shown);
        LightLock_Unlock(&gLcd);
        shown = page;
        LightEvent_WaitTimeout(&gChanged, 500'000'000);
    }
}

// ---- What the owner does ----

// The room to begin with: the first, but on the sea the one with Outset Island.
int firstRoom(int stage) {
    const tour::Stage& s = tour::kStages[stage];
    for (int i = 0; i < s.rooms; ++i)
        if (!std::strcmp(s.name, "sea") && tour::kRooms[s.first + i].room == 44) return i;
    return 0;
}
void choose(int by) {
    gStage = std::clamp(gStage + by, 0, int(tour::kStageCount) - 1), gRoom = firstRoom(gStage);
    if (gStage < gTop) gTop = gStage;
    if (gStage >= gTop + kListRows) gTop = gStage - kListRows + 1;
}
void travel() {
    const tour::Stage& s = tour::kStages[gStage];
    const tour::Room& r = tour::kRooms[s.first + gRoom];
    if (harness::go(s.name, r.room, r.point)) say("Travelling to %s room %d", s.name, r.room), gPage = Stats;
    else say("Not possible yet: wait for the title");
}
void test(bool goOn = false) {
    if (tour::state().running) tour::stop("stopped"), say("The test was stopped");
    else if (tour::start(kModeOrder[gMode], goOn)) say("The test begins"), gPage = Test;
}
void savePicture() {
    static unsigned number;
    char name[24];
    std::snprintf(name, sizeof name, "/picture%03u", number++);
    say(os::savePicture(name) ? "Saved: %s.bmp" : "Could not save %s", name + 1);
}

// Called between two game steps. Only copy the game's arena (never the
// system's address space). COMPLETE is the last write, even on a nearly full SD.
bool dumpGame() {
    char path[160], name[96];
    std::snprintf(path, sizeof path, "%s/dumps", os::folder());
    if (mkdir(path, 0777) && errno != EEXIST) return false;
    const auto stamp = osGetTime();
    for (unsigned i = 0; ; ++i) {
        std::snprintf(name, sizeof name, "/dumps/ww-%llu-%02u", stamp, i);
        std::snprintf(path, sizeof path, "%s%s", os::folder(), name);
        if (!mkdir(path, 0777)) break;
        if (errno != EEXIST || i == 99) return false;
    }
    const auto file = [&](const char* leaf) {
        std::snprintf(path, sizeof path, "%s/%s", name, leaf);
        return path;
    };
    const bool top = os::savePicture(file("top"));
    const bool bottom = os::saveBottom(file("bottom"));
    unsigned size = 0;
    const void* arena = os::dumpArena(size);
    const auto& view = panel::ui.game;
    char info[512];
    std::snprintf(info, sizeof info,
        "Wind Waker 3D beta-01\ndisc=%s\nhardware=%s\nhd=%d\nstage=%.11s\nroom=%d\n"
        "cover=%d\nfps=%d\narena=%p\nbytes=%u\ntop=%d\nbottom=%d\n",
        WW_DISC_ID, os::old3ds() ? "Old" : "New", settings::now.hd, view.stage, view.room,
        panel::effect.cover, panel::ui.fps, arena, size, top, bottom);
    port::log("Dump %s: %s", name, info);
    std::snprintf(path, sizeof path, "%s%s/log.txt", os::folder(), name);
    const bool log = port::dumpRecentLog(path);
    const bool meta = os::saveFile(file("info.txt"), info, std::strlen(info), "", 0);
    if (!log || !meta || !top || !bottom || !arena || !size) return false;
    FS_ArchiveResource space{};
    if (R_SUCCEEDED(FSUSER_GetSdmcArchiveResource(&space)) &&
        u64(space.freeClusters) * space.clusterSize < size + 65536u) return false;
    if (!os::saveFile(file("arena.bin"), "", 0, arena, size)) return false;
    return os::saveFile(file("COMPLETE"), "beta-01\n", 8, "", 0);
}

bool touched(int row, int column) {
    for (int n = 0; n < 3; ++n)
        if (hit(kTabs[n], row, column)) return gPage = n, false;
    if (hit(kTabs[3], row, column)) {
        if (svcGetSystemTick() < gExitUntil) return true;
        gExitUntil = inSeconds(3);
        say("Touch EXIT again to leave the game");
    } else if (gPage == Stats) {
        if (hit(kShape, row, column) && panel::choose(panel::ui, panel::Graphics, 0, 1)) say("Kept: from the next start on");
    } else if (gPage == Zones) {
        const int index = gTop + row - kListRow;
        if (row < kListRow || row >= kListRow + kListRows || index >= int(tour::kStageCount)) return false;
        if (index == gStage) travel();
        else gStage = index, gRoom = firstRoom(index);
    } else {
        for (unsigned i = 0; i < std::size(kModes); ++i)
            if (hit(kModes[i], row, column) && !tour::state().running) gMode = int(i);
        if (hit(kStart, row, column)) test();
        else if (hit(kPicture, row, column)) savePicture();
        else if (hit(kGoOn, row, column) && !tour::state().running) test(true);
    }
    return false;
}

} // namespace

void open() {
    consoleInit(GFX_BOTTOM, nullptr);
    gScreen = devoptab_list[STD_OUT];
}

void print(const char* format, ...) {
    va_list args;
    va_start(args, format);
    write(format, args);
    va_end(args);
}

bool tap(int x, int y) {
    if (!gPainter || panel::ui.dev || unsigned(x) >= 320 || unsigned(y) >= 240) return false;
    if (panel::effect.cover) return true; // A tap on a movie cannot equip an item.
    panel::tap(x, y);
    panel::update(true);
    return true;
}

bool readBottom(unsigned char* bgr) {
    if (!gPainter || !bgr) return false;
    const auto& v = panel::ui;
    port::log("lcd: %s %d tab %d view %s zoom %d floor %d wallet %d effect %u cloth %d\n",
        v.game.stage, v.game.room, v.tab, panel::effect.cover ? "opening" : panel::localMap(v) ? (v.roomPlan ? "room" : "local") : v.tab != 1 ? "panel" : v.game.floor ? "floor" : "sea",
        int(panel::localMap(v) && v.local.zoom), v.game.floor, v.game.rupees, unsigned(panel::effect.alpha), int(panel::effect.cloth));
    // A dump records the last presented LCD, including the developer page.
    // Never hand the worker a pointer which a timeout could leave dangling.
    LightLock_Lock(&gLcd);
    const auto* lcd = reinterpret_cast<const u16*>(gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, nullptr, nullptr));
    if (lcd) {
        for (int y = 0; y < 240; ++y)
            for (int x = 0; x < 320; ++x) {
                const unsigned c = lcd[x * 240 + y];
                *bgr++ = (c & 31) * 255 / 31;
                *bgr++ = ((c >> 5) & 63) * 255 / 63;
                *bgr++ = (c >> 11) * 255 / 31;
            }
    }
    LightLock_Unlock(&gLcd);
    return lcd != nullptr;
}

void start() {
#ifndef WW_OPENING_PAGE
    if (!os::prologue(panel::engraving)) port::log("Opening engraving unavailable\n");
#endif
    LightLock_Init(&gLcd);
    LightLock_Init(&panel::mutex);
    LightEvent_Init(&gChanged, RESET_ONESHOT);
    panel::batteryInit();
    choose(0);
    gPainter = threadCreate(paint, nullptr, 20 * 1024, os::old3ds() ? 0x31 : 0x30, os::old3ds() ? 0 : 2, false);
    if (!gPainter) port::log("no thread for the lower screen\n");
}

void stop() {
    gOver = true;
    if (gPainter) {
        changed();
        threadJoin(gPainter, 1'000'000'000);
    }
    panel::batteryExit();
}

static bool input(u32 down, u32 held) {
    bool leave = false;
    bool gesture = false;
    constexpr u32 dumpKeys = KEY_L | KEY_R | KEY_SELECT;
    static bool dumping;
    if (!dumping && (held & dumpKeys) == dumpKeys && (down & dumpKeys)) {
        dumping = true;
        os::blockPad(true);
        const bool saved = dumpGame();
        say("%s", saved ? "Dump saved" : "Dump incomplete");
        panel::dumpNotice = saved ? 1 : -1;
        panel::dumpUntil = inSeconds(3);
        changed();
    }
    if (dumping) {
        if (held & dumpKeys) return false;
        dumping = false;
        os::blockPad(gPadTaken);
    }
    if (panel::effect.cover && !panel::ui.dev) return false;
    if (os::old3ds()) {
        static bool camera;
        static int x, y;
        if (down & KEY_TOUCH) {
            touchPosition t;
            hidTouchRead(&t);
            camera = !panel::ui.dev && !panel::ui.chartView && panel::ui.tab == 1 && minimap::contains(t.px, t.py);
            x = t.px;
            y = t.py;
        }
        if (camera && (held & KEY_TOUCH) && panel::ui.tab == 1 && !panel::ui.dev) {
            touchPosition t;
            hidTouchRead(&t);
            os::touchCamera(t.px - x, t.py - y);
        } else if (camera) {
            camera = false;
            os::touchCamera(0, 0);
        }
    }
#ifdef WW_GAMEPAD_HD
    if (!panel::ui.dev) gesture = panel::stroke(down & KEY_TOUCH, held & KEY_TOUCH);
    else
#endif
    if (down & KEY_TOUCH) {
        touchPosition t;
        hidTouchRead(&t);
        if (!panel::ui.dev) panel::tap(t.px, t.py);
        else if (t.py < 8 || (gPage == Stats && t.py >= 216)) gPage = Stats, panel::ui.dev = false;
        else leave = touched(t.py / 8 + 1, t.px / 8 + 1);
        changed();
    }
    if (held & KEY_SELECT) {
        if (down & KEY_START) test(), changed();
    } else if (gPage != Stats && !tour::state().running && down & KEY_B) gPage = Stats, changed();
    else if (gPage == Zones) {
        const u32 moves = held & (KEY_DUP | KEY_DDOWN);
        gRepeat = moves ? gRepeat + 1 : 0;
        if (moves && (gRepeat == 1 || (gRepeat > 8 && gRepeat % 2 == 0))) choose(moves & KEY_DUP ? -1 : 1);
        if (down & KEY_L) choose(-kListRows);
        if (down & KEY_R) choose(kListRows);
        const int rooms = tour::kStages[gStage].rooms;
        if (down & KEY_DLEFT) gRoom = (gRoom + rooms - 1) % rooms;
        if (down & KEY_DRIGHT) gRoom = (gRoom + 1) % rooms;
        if (down & KEY_A) travel();
        if (moves || down) changed();
    }
    // The pages use the buttons themselves; the game gets them back once they are let go.
    const bool reserveSelect = !os::old3ds() || panel::ui.dev || (held & KEY_START) || (held & (KEY_L | KEY_R)) == (KEY_L | KEY_R);
    const bool mine = gPage != Stats || tour::state().running || (reserveSelect && (held & KEY_SELECT));
    if (mine != gPadTaken && (mine || !held)) os::blockPad(gPadTaken = mine);
    panel::update(down != 0 || gesture);
    return leave;
}

bool turn() { return input(hidKeysDown(), hidKeysHeld()); }

// The Azahar test plan drives the exact HID chord through its press,
// held and released states. It never writes to the player's save.
void exerciseDump() {
    constexpr u32 keys = KEY_L | KEY_R | KEY_SELECT;
    input(keys, keys);
    input(0, keys);
    input(0, 0);
}

void finishLcd() {
    auto next = lcd_effect::sample();
    const int notice = svcGetSystemTick() < panel::dumpUntil ? panel::dumpNotice : 0;
    if (auto alpha = cutscene::skip.alpha(); alpha && alpha >= next.alpha)
        next = {0, alpha, false, next.cover};
    cutscene::skip.nextFrame();
    if (notice != panel::notice) {
        LightLock_Lock(&panel::mutex);
        panel::notice = notice;
        panel::dirty = true;
        LightLock_Unlock(&panel::mutex);
        changed();
    }
    if (next == panel::effect) return;
    const bool leaving = panel::effect.cover && !next.cover;
    if (next.cover && !panel::effect.cover) {
        os::touchCamera(0,0);
        panel::ui.drag = panel::zoomRequested = false;
        panel::ui.slot = panel::ui.bag = -1;
        minimap::enable(false);
    }
    LightLock_Lock(&panel::mutex);
    panel::effect = next;
    LightLock_Unlock(&panel::mutex);
    if (leaving) panel::update(true);
    else changed();
}

bool walletVisible() {
    return gPainter && !panel::ui.dev && panel::ui.tab == 0 && !panel::ui.songs;
}
bool zoom() {
    const bool requested = panel::zoomRequested;
    panel::zoomRequested = false;
    return requested;
}
} // namespace terminal

namespace touch {
bool showsWallet() { return terminal::walletVisible(); }
bool takeZoom() { return terminal::zoom(); }
} // namespace touch
