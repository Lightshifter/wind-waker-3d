// The program: starts the console, the renderer and the services the game expects, then the game itself.
//
// Everything of the port lies in sdmc:/3ds/WindWaker: the data that Tools/convert makes from the owner's disc
// (data.waker), the memory card (memorycard.gci), the log (log.txt) and, for tests, a plan (plan.txt, see
// port/harness.hpp) and its results (out).
#include "port/harness.hpp"
#include "port/burst.hpp"
#include "port/hd.hpp"
#include "port/host.hpp"
#include "port/log.hpp"
#include "port/mixer.hpp"
#include "port/picture.hpp"
#include "port/settings.hpp"
#include "render/render.hpp"
#include "system/terminal.hpp"

namespace dusk::native {
void gyroAimStart(bool enabled);
void gyroAimScan(bool gameOwnsPad);
}

#include <3ds.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#if WW_SURVEY_ZLIB
#include <zlib.h>
#endif

#ifdef WW_HD_LIGHT
extern "C" const unsigned hd_light[], hd_tints[];
#endif
extern "C" {
// The game's heaps and the sound memory are linear memory, which the graphics chip and the sound chip read; the rest is
// what the port itself needs.
u32 __stacksize__ = 256 * 1024;
// libctru gives the rest of what the console allows to the linear heap: about 50 MB on an Old 3DS, 95 on a New one.
u32 __ctru_heap_size = 4352 * 1024, __ctru_linear_heap_size = 0;

int ww_game_main(int argc, char* argv[]);

// forge.test runs a build on the console; only its test builds have these.
unsigned ft_frames(void) __attribute__((weak));
const char* ww_lcd_plan(unsigned) __attribute__((weak));
const char* ww_chip_check(unsigned) __attribute__((weak)); // Its fault, or nothing
int ft_begin(void) __attribute__((weak));
int ft_finish(int passed, const char* detail) __attribute__((weak));
void ft_abort(const char* detail) __attribute__((weak, noreturn));
unsigned ft_game_progress(void) { return harness::steps(); }
}

namespace {

using port::log;

constexpr const char* kFolder = "sdmc:/3ds/WindWaker";
constexpr std::size_t kArena = 61 * 1024 * 1024, kAram = 0x4000 + 0xA00000 + 0x40000;

bool gForge, gEmulator, gOld;
bool gSurvey, gSilentTest;
std::string gOutput;
aptHookCookie gHook;

// What the game prints goes to the log.
ssize_t printed(struct _reent*, void*, const char* text, std::size_t size) {
    port::logBytes(text, size);
    return ssize_t(size);
}

void suspended(APT_HookType what, void*) {
    if (what == APTHOOK_ONSUSPEND || what == APTHOOK_ONSLEEP) render::finish();
}

// The end of the program. The game's own threads stop where they next need each other; nothing of the C++ library is
// taken down under them.
[[noreturn]] void leave(int code) {
    terminal::stop();
    render::stop();
    log("end\n");
    port::stopLog();
    gfxExit();
    _exit(code);
}

// Says in the log what every thread of the game does when the game stands still.
void watch(void*) {
    unsigned last = 0, still = 0;
    while (true) {
        svcSleepThread(1'000'000'000);
        const unsigned now = harness::steps();
        still = now == last ? still + 1 : 0;
        last = now;
        if (still == 20) {
            char doing[64];
            harness::doing(doing, sizeof doing);
            log("no step for 20 seconds, after step %u: %s\n", now, doing);
            os::describeThreads([](const char* line) { log("  %s\n", line); });
            port::flushLog();
        }
        if (gForge && render::stopped()) os::stop("the GPU stopped");
        if (still == 60 && gForge) os::stop("no step for a minute");
    }
}

std::string textFile(const std::string& path) {
    std::string text;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        char part[1024];
        for (std::size_t n; (n = std::fread(part, 1, sizeof part, f)) > 0;) text.append(part, n);
        std::fclose(f);
    }
    return text;
}

} // namespace

namespace os {

bool old3ds() { return gOld; }
void testDump() { if (gEmulator) terminal::exerciseDump(); }
bool silentTest() { return gSilentTest; }

void turn() {
    if (!aptMainLoop()) leave(0);
    hidScanInput();
    dusk::native::gyroAimScan(true);
    if (terminal::turn()) leave(0);
}
void finishLcd() { terminal::finishLcd(); }

const char* folder() { return kFolder; }
bool makeFolder(const char* path) { return mkdir(path, 0777) == 0; }

bool saveFile(const char* name, const void* head, std::size_t headSize, const void* bytes, std::size_t size) {
    std::FILE* f = std::fopen((name[0] == '/' ? std::string(kFolder) + name : gOutput + "/" + name).c_str(), "wb");
    if (!f) return false;
    // Pass large contiguous screen dumps to the filesystem in a single
    // write instead of many small stdio buffer flushes on the SD card.
    std::setvbuf(f, nullptr, _IONBF, 0);
    const bool good = std::fwrite(head, 1, headSize, f) == headSize && std::fwrite(bytes, 1, size, f) == size;
    return std::fclose(f) == 0 && good;
}

bool tap(int x, int y) { return terminal::tap(x, y); }

static void bmpHead(u8* head, unsigned width) {
    const unsigned bytes = width * 240 * 3;
    std::memset(head, 0, 54);
    const auto put = [&](unsigned at, u32 v) { std::memcpy(head + at, &v, 4); };
    head[0] = 'B', head[1] = 'M';
    put(2, 54 + bytes), put(10, 54), put(14, 40), put(18, width), put(22, 240), put(26, 1 | 24 << 16), put(34, bytes);
}

#if WW_SURVEY_ZLIB
// The pictures of a test. Packing and writing one takes a second or more, so a thread does it that runs when nobody else
// does, and the game goes on. Each entry can be read on its own after a crash: name, length, the head of a BMP, then
// zlib of the differences from one pixel to the next.
struct Shot { char name[48]; unsigned width; u8* pixels; };
constexpr unsigned kShots = 6;
Shot gShots[kShots];
std::atomic<unsigned> gTaken, gKept;
std::atomic<bool> gShotsGood{true};
LightSemaphore gShotsLeft;
bool gShotThread;

void keepShots(void*);
static bool startShots() {
    if (gShotThread) return true;
    LightSemaphore_Init(&gShotsLeft, 0, kShots);
    if (!threadCreate(keepShots, nullptr, 16 * 1024, 0x3C, gOld ? 0 : 2, true)) return false;
    gShotThread = true;
    return true;
}

bool keepShot(const Shot& shot) {
    constexpr unsigned headerSize = 48 + sizeof(u32) + 54;
    static u64 offsets[2];
    static auto* archive = static_cast<u8*>(std::malloc(headerSize + compressBound(render::kCaptureBytes)));
    if (!archive) return false;
    const bool bottom = shot.width == 320;
    for (unsigned y = 0; y < 240; ++y) {
        u8* row = shot.pixels + y * shot.width * 3;
        for (int i = int(shot.width) * 3 - 1; i >= 3; --i) row[i] -= row[i - 3];
    }
    uLongf size = compressBound(render::kCaptureBytes);
    if (compress2(archive + headerSize, &size, shot.pixels, shot.width * 240 * 3, Z_BEST_SPEED) != Z_OK) return false;
    static_assert(sizeof(size) == 4);
    std::memcpy(archive, shot.name, 48);
    std::memcpy(archive + 48, &size, sizeof size);
    bmpHead(archive + 52, shot.width);
    // One write and one flush for each picture.
    const std::string path = gOutput + (bottom ? "/bottom.bin" : "/survey.bin");
    Handle file;
    if (R_FAILED(FSUSER_OpenFileDirectly(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""),
        fsMakePath(PATH_ASCII, path.c_str() + 5), FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) return false;
    u64& at = offsets[bottom];
    u32 written = 0;
    bool good = (at || R_SUCCEEDED(FSFILE_SetSize(file, 0))) &&
        R_SUCCEEDED(FSFILE_Write(file, &written, at, archive, headerSize + size, FS_WRITE_FLUSH)) &&
        written == headerSize + size;
    if (R_FAILED(FSFILE_Close(file))) good = false;
    if (good) at += written;
    return good;
}

void keepShots(void*) {
    for (;;) {
        LightSemaphore_Acquire(&gShotsLeft, 1);
        if (!keepShot(gShots[gKept % kShots])) gShotsGood = false;
        ++gKept;
    }
}

// All of them are on the card, or the time is over.
void awaitShots(unsigned left = 0) {
    for (unsigned n = 0; n < 1500 && gTaken - gKept > left; ++n) svcSleepThread(10'000'000);
}
#else
void awaitShots(unsigned = 0) {}
#endif

static bool saveScreen(const char* name, bool bottom) {
    const unsigned width = bottom ? 320 : 400;
#if WW_SURVEY_ZLIB
    if (gSurvey && name[0] != '/') {
        if (std::strlen(name) >= sizeof(Shot::name)) return false;
        if (!startShots()) return false;
        // An Old 3DS has no memory to spare for a queue.
        awaitShots(gOld ? 0 : kShots - 1);
        if (gTaken - gKept >= kShots) return false;
        Shot& shot = gShots[gTaken % kShots];
        if (gOld) shot.pixels = gShots[0].pixels;
        if (!shot.pixels) shot.pixels = static_cast<u8*>(std::malloc(render::kCaptureBytes));
        if (gOld) gShots[0].pixels = shot.pixels;
        if (!shot.pixels || !(bottom ? terminal::readBottom(shot.pixels) : render::capture(shot.pixels))) return false;
        std::memset(shot.name, 0, sizeof shot.name);
        std::strcpy(shot.name, name);
        shot.width = width;
        ++gTaken;
        LightSemaphore_Release(&gShotsLeft, 1);
        return gShotsGood;
    }
#endif
    static u8* pixels = static_cast<u8*>(std::malloc(render::kCaptureBytes));
    if (!pixels || !(bottom ? terminal::readBottom(pixels) : render::capture(pixels))) return false;
    u8 head[54];
    bmpHead(head, width);
    return saveFile((std::string(name) + ".bmp").c_str(), head, sizeof head, pixels, width * 240 * 3);
}
bool savePicture(const char* name) { return saveScreen(name, false); }
bool saveBottom(const char* name) { return saveScreen(name, true); }

#if WW_SURVEY_ZLIB
// Reserve three slots first, publish only after the reader is finished. In
// particular the SD writer cannot stall capture between the first and last.
static struct {
    Thread thread;
    unsigned shown[3], tick[3];
    bool good;
} burst;

bool beginBurst(const char* name) {
    if (!gSurvey || gOld || burst.thread || !startShots()) return false;
    awaitShots(kShots - 3);
    if (gTaken - gKept > kShots - 3) return false;
    for (unsigned i = 0; i < 3; ++i) {
        Shot& s = gShots[(gTaken + i) % kShots];
        if (!s.pixels) s.pixels = static_cast<u8*>(std::malloc(render::kCaptureBytes));
        if (!s.pixels) return false;
        std::memset(s.name, 0, sizeof s.name);
        std::snprintf(s.name, sizeof s.name, "%.40s_%c", name, 'a' + i);
        s.width = 400;
    }
    burst.good = false;
    burst.thread = threadCreate([](void*) {
        // Reserving slots may have drained all queued drawings. Let the game
        // submit fresh ones. A repeated LCD refresh is not a second picture.
        const unsigned from = render::refreshes();
        render::waitRefresh(from + 4);
        for (unsigned i = 0; i < 3;) {
            const unsigned next = render::refreshes() + 1;
            if (next - from > 16) return;
            render::waitRefresh(next);
            burst.tick[i] = render::refreshes();
            if (!render::captureNumbered(gShots[(gTaken + i) % kShots].pixels, burst.shown[i])) return;
            if (!i || burst.shown[i] != burst.shown[i - 1]) ++i;
        }
        burst.good = true;
    }, nullptr, 8 * 1024, 0x19, 2, false);
    return burst.thread != nullptr;
}

bool finishBurst() {
    if (!burst.thread) return true;
    if (threadJoin(burst.thread, 1'000'000'000) != 0) return false;
    threadFree(burst.thread);
    burst.thread = nullptr;
    if (!burst.good) return false;
    log("burst %s: shown %u %u %u\n", gShots[gTaken % kShots].name, burst.shown[0], burst.shown[1], burst.shown[2]);
    log("refresh %s: %u %u %u\n", gShots[gTaken % kShots].name, burst.tick[0], burst.tick[1], burst.tick[2]);
    gTaken += 3;
    LightSemaphore_Release(&gShotsLeft, 3);
    return gShotsGood;
}
#else
bool beginBurst(const char*) { return false; }
bool finishBurst() { return true; }
#endif

void keepLists(unsigned pictures) {
    render::keepLists([](unsigned picture, unsigned part, const std::uint32_t* words, std::size_t count) {
        char name[40];
        std::snprintf(name, sizeof name, "list-%05u-%u.bin", picture, part);
        const u32 head[2]{u32(words), u32(count)};
        saveFile(name, reinterpret_cast<const u8*>(head), sizeof head, reinterpret_cast<const u8*>(words), count * 4);
    }, pictures);
}

void endTest(bool passed, const char* detail) {
    if (const unsigned crooked = render::numbers().crooked) log("%u times an image was left out because of its address\n", crooked), passed = false, detail = "images at wrong addresses";
    if (render::stopped()) passed = false, detail = "the GPU stopped";
    render::finish();
    awaitShots();
#if WW_SURVEY_ZLIB
    if (passed && (!gShotsGood || gTaken != gKept)) passed = false, detail = "incomplete screen archive";
#endif
    log("test %s: %s\n", passed ? "passed" : "failed", detail);
    port::flushLog();
    if (gForge) ft_finish(passed, detail);
    leave(passed ? 0 : 1);
}

void stop(const char* why) {
    static std::atomic_flag again = ATOMIC_FLAG_INIT;
    if (again.test_and_set()) while (true) svcSleepThread(1'000'000'000);
    log("STOPPED: %s\n", why);
    os::describeThreads([](const char* line) { log("  %s\n", line); });
    port::flushLog();
    if (gForge) ft_abort(why); // Nobody is there to press a button, and the other threads may stand still for good
    terminal::stop();
    terminal::print("\x1b[2J\x1b[2;1H\x1b[31;1m The game had to stop:\x1b[0m\n\n%s\n\nThe file log.txt in %s\nsays more.\n\n\x1b[36;1mSTART\x1b[0m: leave\n", why, kFolder + 5);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
    leave(1);
}

void restart(const void* bytes, std::size_t size) {
    log("the game starts again\n");
    static u8 argument[0x300], signature[0x20];
    std::memcpy(argument, bytes, std::min(size, sizeof argument));
    aptSetChainloaderToSelf();
    aptSetChainloaderArgs(argument, sizeof argument, signature);
    leave(0);
}

} // namespace os

// Test builds: sectors from Tools/convert/patch.py go into the data file before it is opened. The same patch twice does no
// harm, so one that was cut off is simply written again.
static void patchData() {
    const char *const path = "sdmc:/3ds/WindWaker/data.patch", *const data = "sdmc:/3ds/WindWaker/data.waker";
    FILE* from = std::fopen(path, "rb");
    if (!from) return;
    struct Head { char magic[8]; u32 size, table, runs, sectors; } head{};
    u32 now[16]{}, written = 0, runs = 0;
    static u8 part[64 * 512];
    FILE* to = std::fopen(data, "r+b");
    bool good = to && std::fread(&head, sizeof head, 1, from) == 1 && !std::memcmp(head.magic, "WWPATCH1", 8) &&
                std::fread(now, sizeof now, 1, to) == 1 && now[11] == head.size && now[15] == head.table;
    if (!good) log("the patch of the data file is for another one\n");
    for (; good && runs < head.runs; ++runs) {
        u32 run[2];
        good = std::fread(run, sizeof run, 1, from) == 1 && !(run[0] % 512) && !(run[1] % 512) && run[0] >= 512 &&
               run[0] < head.size && run[1] <= head.size - run[0] && !std::fseek(to, long(run[0]), SEEK_SET);
        for (u32 left = good ? run[1] : 0; good && left;) {
            const u32 n = std::min<u32>(left, sizeof part);
            good = std::fread(part, n, 1, from) == 1 && std::fwrite(part, n, 1, to) == 1;
            left -= n, written += n / 512;
        }
    }
    if (to && std::fclose(to)) good = false;
    std::fclose(from);
    log("data file patched: %lu of %lu sectors, %s\n", (unsigned long)written, (unsigned long)head.sectors, good ? "good" : "NOT COMPLETE");
    if (good && written == head.sectors) std::remove(path);
}

int main() {
    osSetSpeedupEnable(true); // 804 MHz and the second-level cache; an Old 3DS has neither and is left alone
    gForge = ft_begin && ft_begin();
    s64 emulator = 0;
    gEmulator = R_SUCCEEDED(svcGetSystemInfo(&emulator, 0x20000, 0)) && emulator;
    mkdir("sdmc:/3ds", 0777);
    mkdir(kFolder, 0777);
    gOutput = gForge ? "sdmc:/3ds/forge.test/out" : std::string(kFolder) + "/out";
    if (!gForge) mkdir(gOutput.c_str(), 0777);
    port::startLog((gForge ? gOutput + "/log.txt" : std::string(kFolder) + "/log.txt").c_str());
    port::catchCrashes(harness::doing);

    gfxInit(GSP_BGR8_OES, GSP_RGB565_OES, false);
    gfxSet3D(true);
    terminal::open();
    static devoptab_t toLog{};
    toLog.name = "log";
    toLog.write_r = printed;
    devoptab_list[STD_OUT] = devoptab_list[STD_ERR] = &toLog;
    std::setvbuf(stdout, nullptr, _IOLBF, 512);
    std::setvbuf(stderr, nullptr, _IOLBF, 512);

    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    gOld = !isNew;
    if (isNew) irrstInit();
    aptHook(&gHook, suspended, nullptr);
    // Not the free memory of the region (osGetMemRegionFree): that question can stop the console's kernel.
    log("The Wind Waker for the %s 3DS. New 3DS: %s%s. Free: %lu KB linear, %lu KB video memory\n", isNew ? "New" : "Old", isNew ? "yes" : "no", gEmulator ? ", emulated" : "", linearSpaceFree() / 1024, vramSpaceFree() / 1024);

    os::startThreads();
    if (gOld) {
        const Result result = APT_SetAppCpuTimeLimit(80);
        u32 percent = 0;
        APT_GetAppCpuTimeLimit(&percent);
        log("Old 3DS: core 1 budget %lu%% (result %08lx)\n", percent, (unsigned long)result);
    }
    if (gForge) patchData();
    if (gForge && ft_frames && ft_frames() == 8100) {
        struct stat st{};
        if (!stat("sdmc:/3ds/WindWaker/data.waker", &st))
            log("Card data.waker: %llu bytes\n", (unsigned long long)st.st_size);
        else log("No data.waker on SD\n");
        FS_ArchiveResource card{};
        if (R_SUCCEEDED(FSUSER_GetSdmcArchiveResource(&card)))
            log("SD free: %llu MiB\n", (unsigned long long)card.freeClusters * card.clusterSize / 1048576);
        const char* problem = os::openData("sdmc:/3ds/WindWaker/data.waker");
        log("SD data check: %s\n", problem ? problem : "verified");
        port::flushLog();
        ft_finish(!problem, problem ? problem : "verified game data");
        port::stopLog();
        gfxExit();
        _exit(problem ? 1 : 0);
    }
    if (gForge && ww_chip_check && ft_frames && ft_frames() >= 8101 && ft_frames() <= 8109) {
        // The sound chip's program without the game.
        const char* problem = ww_chip_check(ft_frames());
        log("chip check: %s\n", problem ? problem : "all alike");
        port::flushLog();
        ft_finish(!problem, problem ? problem : "all alike");
        port::stopLog();
        gfxExit();
        _exit(problem ? 1 : 0);
    }
    const std::size_t arena = gOld ? 43520 * 1024 : kArena;
    if (linearSpaceFree() < arena + kAram + 9 * 1024 * 1024 || !os::startMemory(arena, kAram))
        os::stop("Insufficient memory for this version.");
    if (!render::start([](const char* line) { log("%s", line); })) os::stop("The graphics did not start.");
    os::keepLists(0);
    const unsigned test = gForge && ft_frames ? ft_frames() : 0;
    const char* builtin = test && ww_lcd_plan ? ww_lcd_plan(test) : nullptr;
    if (gForge && (test >= 100000 || (test >= 8200 && test <= 8210) || (test >= 8300 && test <= 8305) ||
                   (test >= 8400 && test <= 8402) || (test >= 8500 && test <= 8519) || (test >= 8600 && test <= 8699)) && !builtin)
        os::endTest(false, "invalid screen test range");
    if (builtin) log("Panel test %u\n", test);
    static const std::string plan = builtin ? std::string(builtin)
        : gForge || gEmulator ? textFile(std::string(kFolder) + "/plan.txt") : std::string();
    const bool testCard = plan.starts_with("# test-card\n");
    // Keep the controls reproducible. The ordinary room route and the
    // installed game use the same scheduling on physical Old hardware.
    const bool comparing = gForge && testCard && test >= 8500 && test <= 8512;
    if (gOld && !gEmulator) {
        if (!comparing || test >= 8508) mixer::setOldSchedule(mixer::OldSchedule::Adaptive);
        else if (test == 8507) mixer::setOldSchedule(mixer::OldSchedule::Worker);
    }
    if (!testCard || plan.find("\n# defaults\n") == std::string::npos)
        settings::load((std::string(kFolder) + "/settings.txt").c_str());
    dusk::native::gyroAimStart(true); // The sensors always run; the Options switch decides whether aiming uses them
#ifdef WW_HD_LIGHT
#ifdef WW_HD_TINTS
    hd::provide(hd_light, hd_tints);
#else
    hd::provide(hd_light, nullptr);
#endif
#endif
    if (settings::now.original) picture::setShape(picture::Shape::Original);
    if (const char* wrong = os::openData((std::string(kFolder) + "/data.waker").c_str())) os::stop(wrong);
    gSilentTest = testCard && plan.find("\n# silent\n") != std::string::npos;
    gSurvey = testCard && plan.find("\n# packed\n") != std::string::npos;
    const char* save = WW_VERSION == 3 ? (testCard ? "/survey-pal.gci" : "/memorycard-pal.gci")
                                       : (testCard ? "/survey.gci" : "/memorycard.gci");
    const bool fresh = gForge && testCard && test == 8401;
    os::saveTo(fresh ? "" : (std::string(kFolder) + save).c_str());
    if (testCard) log("Using isolated %s%s\n", save + 1, fresh ? " (RAM only)" : "");

    static u8 argument[0x300], signature[0x20];
    u64 sender = 0;
    bool received = false;
    if (R_SUCCEEDED(APT_ReceiveDeliverArg(argument, sizeof argument, signature, &sender, &received)) && received) os::restored(argument, sizeof argument);

    hooks::start();
    harness::start(plan.empty() ? nullptr : plan.c_str());
    terminal::start();
    log("%.0f ms: ready. Left: %lu KB linear. Plan: %u bytes\n", os::milliseconds(), linearSpaceFree() / 1024, unsigned(plan.size()));
    threadCreate(watch, nullptr, 8 * 1024, 0x19, -2, true);

    ww_game_main(0, nullptr);
    leave(0);
}
