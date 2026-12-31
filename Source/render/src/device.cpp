// The GPU as a machine, on libctru's GSP service. No drawing library: jobs go to the GSP module as they are.
//
// A picture is two jobs: run the command list, copy the result to a buffer of the LCD. Emptying the buffers and copying
// the picture where the game shows it again could be jobs of their own, but the list draws them: on the Old 3DS the next
// job waits for the system's turn on the second core, every 2 ms. Only what the CPU wants to read still parts the list.
// One job runs at a time and only its own interrupt ends it. The last copy waits while no LCD buffer is free, which is
// what keeps the pictures at the pace of the screen: everything behind it waits in turn, up to the game.
#include "device.hpp"

#include <3ds.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>

extern "C" {
extern u32 __ctru_linear_heap;
extern u32 __ctru_linear_heap_size;
}

namespace render::device {
namespace {

constexpr unsigned kLcdBuffers = 3;
constexpr unsigned kRow = 256;       // Pixels in a row of the buffers drawn into (the LCD's columns: 240)
constexpr std::size_t kBufferBytes = kRow * kScreenWidth * 4;
constexpr std::size_t kLcdBytes = kScreenHeight * kScreenWidth * 3;
constexpr std::size_t kCopyBytes[kCopies]{128 * 256 * 4, 256 * 512 * 4, 256 * 512 * 4};
constexpr double kTicksPerMs = 268111.856;
constexpr u32 kVideoPhysical = 0x18000000, kVideoVirtual = 0x1F000000;
constexpr u32 kJobEnds[]{GSPGPU_EVENT_PSC0, GSPGPU_EVENT_PSC1, GSPGPU_EVENT_PPF, GSPGPU_EVENT_P3D}; // Interrupts

enum class JobKind : u8 { List = 1, Copy, Transfer };
struct Job {
    u32 words[8];
    u8 events;                       // Interrupts that end it, as bits
    JobKind kind;
    bool last;                       // Of a picture's lists
    unsigned picture;
    unsigned firstQuestion, questions; // Answered when the last list is done
    void* read;                      // What a copy writes for the CPU
    u32 readBytes;
    const u32* audit{};
    float buildMs{};                 // On the transfer job of a normally built picture
    EyeTransfer eye{EyeTransfer::Single};
};

LightLock gLock;
LightEvent gListEvent[unsigned(Waiter::Count)];
volatile unsigned gRefreshes;
Job gJobs[128];
// Four outstanding pictures and the transfer of the preceding one. The
// uploads, at most two copies per non-final list, one transfer.
static_assert(1 + 4 * (1 + kMostLoads + kMostParts + 2 * (kMostParts - 1)) <= std::size(gJobs));
unsigned gHead, gTail;               // Next free place, job being done
u8 gWaiting;                         // Interrupts still to come of the job being done; 0: none runs
bool gStarved;                       // The next job waits for an LCD buffer
u64 gStarted;
std::atomic<unsigned> gListsDone;
std::atomic<bool> gStalled;
void (*gReport)(const char*);

void *gColor, *gDepth, *gCopy[kCopies], *gOutlines;
float gListTime, gCopyTime;          // Of the parts of the picture being drawn
volatile float gJobTime;
Target gScreen, gSilhouettes, gMist, gCopyTargets[kCopies], gGlows[kGlows], gSun;
void* gSunPixels;
void* gGlowPixels[kGlows];
void* gMistPixels;
void* gLcd[kLcdBuffers];
void* gLcdRight[kLcdBuffers];
bool gStereo[kLcdBuffers];
bool gHasStereo;
u32 gFree;                           // LCD buffers nobody uses, as bits
int gShown = -1, gPending = -1, gFilling = -1;
int gReading = -1;                    // Held by a screenshot until its last column has been copied
int gReady[kLcdBuffers];
unsigned gReadyCount, gSwap, gShownBefore;
Times gTimes;
// Work for a picture is complete before the LCD displays it. Keep the costs
// with that buffer so an interval does not count frames still in the queue.
PictureTime gCost[kLcdBuffers];
u32 gLinearPhysical;

struct Question { u16 x, y; u32 depth; bool answered; };
Question gQuestions[256];
unsigned gAsked;

// Reads the depth buffer at the places asked for. Nothing draws in it now: the next job is the copy to the LCD.
void answerAll(unsigned first, unsigned count) {
    for (unsigned n = first; n != first + count; ++n) {
        Question& q = gQuestions[n % std::size(gQuestions)];
        const auto* p = static_cast<const u32*>(gDepth) + depthWord(q.x, q.y);
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, u32(p), 4); // The CPU may remember what was there before
        q.depth = 0xFFFFFF - (*const_cast<const volatile u32*>(p) & 0xFFFFFF);
        q.answered = true;
    }
}

// The last things that happened to jobs, for the report when the GPU stops.
struct Note { u64 tick; const char* what; unsigned number; };
Note gNotes[24];
unsigned gNoted;
#ifdef WW_GPU_TRACE
// When each job was given and when its interrupt came, in microseconds: the first ones of a measurement, for its report.
struct Trace { u32 at; char what; u8 number; } gTrace[600];
unsigned gTraced = std::size(gTrace), gTraceFrom = gTraced;
u64 gTraceStart;
void trace(char what, unsigned number) {
    if (gTraced < std::size(gTrace)) gTrace[gTraced++] = {u32(double(svcGetSystemTick() - gTraceStart) / 268.111856), what, u8(number)};
}
// A line at each call, once the places are full.
void reportTrace(bool startInterval) {
    if (startInterval) gTraced = 0, gTraceFrom = 0, gTraceStart = svcGetSystemTick();
    if (gTraced < std::size(gTrace) || gTraceFrom == gTraced || !gReport) return;
    char line[256];
    int n = std::snprintf(line, sizeof line, "gpu trace:");
    for (; gTraceFrom < gTraced && n < 235; ++gTraceFrom) n += std::snprintf(line + n, sizeof line - n, " %c%u@%lu", gTrace[gTraceFrom].what, gTrace[gTraceFrom].number, (unsigned long)gTrace[gTraceFrom].at);
    std::snprintf(line + n, sizeof line - n, "\n");
    gReport(line);
}
#else
void trace(char, unsigned) {}
void reportTrace(bool) {}
#endif
void note(const char* what, unsigned number) {
    gNotes[gNoted++ % std::size(gNotes)] = {svcGetSystemTick(), what, number};
    trace(what[0], number);
}

float milliseconds(u64 ticks) { return float(double(ticks) / kTicksPerMs); }

// Locked. Hands the next finished picture to the LCD once the one before it is on the screen.
void present() {
    if (gspIsPresentPending(GSP_SCREEN_TOP)) return;
    if (gPending >= 0) {
        if (gShown >= 0 && gShown != gReading) gFree |= 1u << gShown;
        gShown = gPending;
        gPending = -1;
        ++gTimes.shown;
    }
    if (!gReadyCount) return;
    gPending = gReady[0];
    for (unsigned i = 1; i < gReadyCount; ++i) gReady[i - 1] = gReady[i];
    --gReadyCount;
    gSwap ^= 1;
    const bool stereo = gStereo[gPending] && gHasStereo;
    const void* const right = stereo ? gLcdRight[gPending] : gLcd[gPending];
    const u32 mode = GSP_BGR8_OES | (gHasStereo ? BIT(5) : BIT(6)) | (1u << 8);
    gspPresentBuffer(GSP_SCREEN_TOP, gSwap, gLcd[gPending], right, kScreenHeight * 3, mode);
}

// Locked. Starts the next job if none runs.
void kick() {
    gStarved = false;
    if (gStalled || gWaiting || gHead == gTail) return;
    Job& j = gJobs[gTail % std::size(gJobs)];
    if (j.kind == JobKind::Transfer) {
        if (j.eye == EyeTransfer::Right) {
            j.words[2] = u32(gLcdRight[gFilling]);
        } else {
            if (!gFree) {
                gStarved = true;
                return;
            }
            gFilling = __builtin_ctz(gFree);
            gFree &= ~(1u << gFilling);
            j.words[2] = u32(gLcd[gFilling]);
        }
    }
    gWaiting = j.events;
    gStarted = svcGetSystemTick();
    note("start", unsigned(j.kind));
    const Result r = gspSubmitGxCommand(j.words);
    note("given", unsigned(r));
}

#ifdef WW_CHECK_COPIES
// Every 64th picture: are the copies that the list drew last what the buffers hold? The small one is the mean of four, and
// may be one step off.
void checkCopies(unsigned picture) {
    static unsigned lines;
    if (picture % 64 || lines == 60 || !gReport) return;
    const auto* color = static_cast<const u32*>(gColor), *depth = static_cast<const u32*>(gDepth);
    const auto* sharp = static_cast<const u32*>(gCopy[1]), *deep = static_cast<const u32*>(gCopy[2]);
    const auto* soft = static_cast<const u8*>(gCopy[0]);
    for (const void* p : {gColor, gDepth, gCopy[1], gCopy[2]}) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, u32(p), kBufferBytes);
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, u32(soft), kCopyBytes[0]);
    unsigned colors = 0, depths = 0, softs = 0, most = 0, marks = 0, far = 0, colorsSeen = 0;
    for (unsigned i = 0; i < kBufferBytes / 4; ++i) {
        colors += color[i] != sharp[i], depths += depth[i] != deep[i];
        marks += depth[i] >> 24 != 0, far += !(depth[i] & 0xFFFFFF), colorsSeen += i && color[i] != color[i - 1];
    }
    const auto place = [](unsigned x, unsigned y, unsigned width) {
        unsigned in = 0;
        for (unsigned b = 0; b < 3; ++b) in |= (x >> b & 1) << 2 * b | (y >> b & 1) << (2 * b + 1);
        return (y / 8 * width / 8 + x / 8) * 64 + in;
    };
    for (unsigned y = 0; y < kScreenWidth / 2; ++y)
        for (unsigned x = 0; x < kRow / 2; ++x)
            for (unsigned c = 0; c < 3; ++c) {
                unsigned sum = 0;
                for (unsigned k = 0; k < 4; ++k) sum += color[place(2 * x + (k & 1), 2 * y + (k >> 1), kRow)] >> (8 + 8 * c) & 255;
                const int off = int(soft[place(x, y, kRow / 2) * 4 + 1 + c]) * 4 - int(sum);
                softs += std::abs(off) > 4, most = std::max<unsigned>(most, std::abs(off));
            }
    char line[200];
    std::snprintf(line, sizeof line, "copies of picture %u: %u colours, %u depths, %u small ones differ (most %u quarters); %u changes of colour, %u far, %u marked\n", picture, colors, depths, softs, most, colorsSeen, far, marks);
    gReport(line);
    ++lines;
}
#else
void checkCopies(unsigned) {}
#endif

void onInterrupt(void* event) {
    LightLock_Lock(&gLock);
    ++gTimes.interrupts[u32(event)];
    note("interrupt", u32(event));
    const u8 bit = u8(1u << u32(event));
    if (!gStalled && (gWaiting & bit)) {
        gWaiting &= u8(~bit);
        if (!gWaiting) {
            const Job& j = gJobs[gTail % std::size(gJobs)];
            const float ms = milliseconds(svcGetSystemTick() - gStarted);
            gJobTime = ms;
            switch (j.kind) {
            case JobKind::Copy:
                gCopyTime += ms;
                if (j.readBytes) flush(j.read, j.readBytes); // The CPU may remember what was there before
                break;
            case JobKind::List:
                gListTime += ms;
                if (!j.last) break;
                answerAll(j.firstQuestion, j.questions);
                checkCopies(j.picture);
                gListsDone = j.picture + 1;
                for (LightEvent& e : gListEvent) LightEvent_Signal(&e);
                break;
            case JobKind::Transfer:
                if (j.eye == EyeTransfer::Left) {
                    gCopyTime += ms;
                } else {
                    gStereo[gFilling] = (j.eye == EyeTransfer::Right);
                    gCost[gFilling] = {j.buildMs, 0, gListTime, gCopyTime, ms};
                    gListTime = gCopyTime = 0;
                    gReady[gReadyCount++] = gFilling;
                    gFilling = -1;
                    present();
                }
                break;
            }
            ++gTail;
            kick();
        }
    }
    LightLock_Unlock(&gLock);
}

void onRefresh(void*) {
    // libctru's event thread shares core 0 with the game's sound, which would come first (0x1A after 0x19). It takes
    // microseconds. On an Old 3DS this gains nothing that can be measured: the waits are on core 1, see renderer.md.
    static bool raised = false;
    if (!raised) raised = R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, 0x18));
    LightLock_Lock(&gLock);
    ++gTimes.interrupts[GSPGPU_EVENT_VBlank0];
    trace('v', 0);
    gTimes.refreshTick = svcGetSystemTick();
    present();
    if (gTimes.shown && gTimes.shown == gShownBefore) ++gTimes.late; // The screen shows the same picture again
    if (gTimes.shown != gShownBefore && gShown >= 0) {
        const PictureTime& cost = gCost[gShown];
        gTimes.displayed = cost;
        if (cost.build > 0 && cost.gpu() > 0) {
            ++gTimes.timed;
            gTimes.peakBuild = std::max(gTimes.peakBuild, cost.build);
            if (cost.gpu() > gTimes.peakGpu) {
                gTimes.peakGpu = cost.gpu();
                gTimes.slowest = cost;
            }
        }
    }
    gShownBefore = gTimes.shown;
    if (gStarved) kick();
    LightLock_Unlock(&gLock);
    gRefreshes = gRefreshes + 1;
    syncArbitrateAddress(const_cast<s32*>(reinterpret_cast<const volatile s32*>(&gRefreshes)), ARBITRATION_SIGNAL, -1); // Everybody who waits
}

void add(const Job& j) {
    gJobs[gHead % std::size(gJobs)] = j;
    ++gHead;
}

ListSink gSink;
unsigned gToKeep;

void reportStall() {
    const Job& j = gJobs[gTail % std::size(gJobs)];
    if (gSink) {
        unsigned first = gTail, part = 0;
        while (first && gTail - first < 3 * kMostParts + kMostLoads && gJobs[(first - 1) % std::size(gJobs)].picture == j.picture) --first;
        for (; first <= gTail; ++first)
            if (const Job& l = gJobs[first % std::size(gJobs)]; l.kind == JobKind::List) {
                const u32* words = reinterpret_cast<const u32*>(l.words[1]);
                const unsigned count = l.words[2] / 4;
                if (l.audit) {
                    const bool same = !std::memcmp(words, l.audit, l.words[2]);
                    if (gReport) gReport(same ? "GPU list unchanged since submission\n" : "GPU list changed since submission; original in part + 10\n");
                    if (!same) gSink(l.picture, part + 10, l.audit, count);
                }
                gSink(l.picture, part++, words, count);
            }
    }
    if (!gReport) return;
    const unsigned(&n)[6] = gTimes.interrupts;
    char line[160];
    std::snprintf(line, sizeof line, "The GPU stopped: picture %u, job %u, interrupts %02x still to come; seen %u %u %u %u %u %u\n", j.picture, unsigned(j.kind), gWaiting,
                  n[0], n[1], n[2], n[3], n[4], n[5]);
    gReport(line);
    for (unsigned i = gNoted > std::size(gNotes) ? gNoted - std::size(gNotes) : 0; i < gNoted; ++i) {
        const Note& x = gNotes[i % std::size(gNotes)];
        std::snprintf(line, sizeof line, "  %9.3f ms ago: %s %x\n", milliseconds(svcGetSystemTick() - x.tick), x.what, x.number);
        gReport(line);
    }
}

// Both waiters can time out on the same job. Hold gLock through the dump and
// publish the stop only when the files are closed: the watchdog can exit then.
void checkStallLocked() {
    if (gStalled || !gWaiting || milliseconds(svcGetSystemTick() - gStarted) <= 4000) return;
    reportStall();
    gStalled = true;
    for (LightEvent& e : gListEvent) LightEvent_Signal(&e);
}

} // namespace

bool start(void (*report)(const char*)) {
    gReport = report;
    LightLock_Init(&gLock);
    for (LightEvent& e : gListEvent) LightEvent_Init(&e, RESET_ONESHOT);
    gHead = gTail = 0;
    gListsDone = 0;
    gWaiting = 0;
    gStalled = gStarved = false;
    gShown = gPending = gFilling = gReading = -1;
    gReadyCount = gShownBefore = 0;
    gTimes = {};
    gLinearPhysical = osConvertVirtToPhys(reinterpret_cast<void*>(__ctru_linear_heap));
    // The two buffers a pixel is written to at once lie in different banks of the memory.
    gColor = vramAllocAt(kBufferBytes, VRAM_ALLOC_A);
    gDepth = vramAllocAt(kBufferBytes, VRAM_ALLOC_B);
    if (!gColor || !gDepth) return false;
    // Place gOutlines (256 KB) before gCopy[0] (128 KB) in Bank A so gCopy[0] starts at +656 KB,
    // completely past gColor's 256x512 (512 KB) texture footprint during drawCopy, while keeping
    // gColor/gDepth at kBufferBytes (400 KB) and preserving the exact bank totals and VideoMemory headroom.
    constexpr std::size_t kOutlineBytes = 256 * 512 * 2;
    if (!(gOutlines = vramAllocAt(kOutlineBytes, VRAM_ALLOC_A))) return false;
    if (!(gCopy[0] = vramAllocAt(kCopyBytes[0], VRAM_ALLOC_A))) return false;
    // The two whole copies are seldom made, and lie together: a New 3DS has the sun's image in their place until then.
    static_assert(kCopies == 3 && kCopyBytes[1] + kCopyBytes[2] == kSunSize * kSunSize * 4);
    if (!(gCopy[1] = vramMemAlign(kCopyBytes[1] + kCopyBytes[2], 128))) return false;
    gCopy[2] = static_cast<u8*>(gCopy[1]) + kCopyBytes[1];
    std::memset(gCopy[0], 0, kCopyBytes[0]);
    std::memset(gCopy[1], 0, kCopyBytes[1] + kCopyBytes[2]);
    flush(gCopy[0], kCopyBytes[0]);
    flush(gCopy[1], kCopyBytes[1] + kCopyBytes[2]);
    for (void*& p : gLcd)
        if (!(p = linearMemAlign(kLcdBytes, 128))) return false;
    gHasStereo = true;
    for (unsigned i = 0; i < kLcdBuffers; ++i) {
        gStereo[i] = false;
        if (!(gLcdRight[i] = linearMemAlign(kLcdBytes, 128))) gHasStereo = false;
    }
    if (!gHasStereo) {
        for (void*& p : gLcdRight)
            if (p) linearFree(p), p = nullptr;
    }
    gFree = (1u << kLcdBuffers) - 1;
    gScreen = {osConvertVirtToPhys(gColor), osConvertVirtToPhys(gDepth), kRow, kScreenWidth};
    // As high as the textures that show them, so that a quad's coordinates mean the same row in both. All are RGBA8:
    // the New 3DS did not draw the small one right as RGB8 (WW_CHECK_COPIES), Azahar did.
    for (unsigned i = 0; i < kCopies; ++i)
        gCopyTargets[i] = {osConvertVirtToPhys(gCopy[i]), gScreen.depth, u16(i ? 256 : 128), u16(i ? 512 : 256), 2};
    gSilhouettes = {osConvertVirtToPhys(gOutlines), osConvertVirtToPhys(gDepth), 256, 512, 0x00040000};
    gMistPixels = vramAlloc(4u << (kMistX + kMistY));
    if (gMistPixels && !(u32(gMistPixels) & 127))
        gMist = {osConvertVirtToPhys(gMistPixels), gScreen.depth, 1u << kMistX, 1u << kMistY};
    else {
        if (gMistPixels) vramFree(gMistPixels);
        gMistPixels = nullptr;
        gMist = {};
    }
    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    for (unsigned i = 0; i < kGlows && isNew; ++i) {
        const bool large = i == 0 || i == 3;
        const u16 width = large ? 128 : 64, height = large ? 256 : 128;
        if (!(gGlowPixels[i] = vramMemAlign(width * height * 4, 128))) break;
        gGlows[i] = {osConvertVirtToPhys(gGlowPixels[i]), gScreen.depth, width, height};
    }
    if (isNew && (gSunPixels = gCopy[1]))
        gSun = {osConvertVirtToPhys(gSunPixels), gScreen.depth, u16(kSunSize), u16(kSunSize)};
    gAsked = 0;
    for (const u32 e : kJobEnds) gspSetEventCallback(GSPGPU_Event(e), onInterrupt, reinterpret_cast<void*>(e), false);
    gspSetEventCallback(GSPGPU_EVENT_VBlank0, onRefresh, nullptr, false);
    return true;
}

void stop() {
    gspSetEventCallback(GSPGPU_EVENT_VBlank0, nullptr, nullptr, false);
    for (const u32 e : kJobEnds) gspSetEventCallback(GSPGPU_Event(e), nullptr, nullptr, false);
    for (void*& p : gLcd)
        if (p) linearFree(p), p = nullptr;
    for (void*& p : gLcdRight)
        if (p) linearFree(p), p = nullptr;
    gHasStereo = false;
    vramFree(gCopy[0]), vramFree(gCopy[1]);
    for (void*& p : gCopy) p = nullptr;
    if (gMistPixels) vramFree(gMistPixels);
    gMistPixels = nullptr;
    gSunPixels = nullptr;
    for (void*& p : gGlowPixels) {
        if (p) vramFree(p);
        p = nullptr;
    }
    vramFree(gOutlines);
    gOutlines = nullptr;
    vramFree(gColor);
    vramFree(gDepth);
    gColor = gDepth = nullptr;
}

bool stereoAvailable() { return gHasStereo; }
const Target& screen() { return gScreen; }
const Target& silhouettes() { return gSilhouettes; }
const Target& mist() { return gMist; }
const Target& copyTarget(unsigned copy) { return gCopyTargets[copy]; }
void* picturePlace(bool depth) { return depth ? gDepth : gColor; }
void* mistPlace() { return gMistPixels; }
const Target& sun() { return gSun; }
void* sunPlace() { return gSunPixels; }
const Target& glow(unsigned n) { return gGlows[n]; }
void* glowPlace(unsigned n) { return gGlowPixels[n]; }
void* silhouettePlace() { return gOutlines; }
void* copyPlace(unsigned copy) { return gCopy[copy]; }

u32 physical(const void* p) {
    const u32 v = u32(p), offset = v - __ctru_linear_heap;
    return offset < __ctru_linear_heap_size ? offset + gLinearPhysical : osConvertVirtToPhys(p);
}
void* linear(std::size_t size, std::size_t align) { return linearMemAlign(size, align); }
void releaseLinear(void* p) { linearFree(p); }
void flush(const void* p, std::size_t size) {
    if (size && R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, u32(p), size))) GSPGPU_FlushDataCache(p, size);
}

namespace {

constexpr u32 kWhole = kScreenWidth << 16 | kRow, kToRgb8 = 1u << 12, kToRgb565 = 2u << 12, kTiled = 1u << 5, kHalf = 2u << 24;
constexpr u32 kUsed = kScreenWidth << 16 | kScreenHeight, kNarrower = 1u << 2; // Leaves out the 16 pixels a row has too many

void addLoad(unsigned picture, const Load& l) {
    add({{0x01000104, u32(l.from), l.to - kVideoPhysical + kVideoVirtual, l.bytes, 0, 0, 1u << 3, 0}, 1u << GSPGPU_EVENT_PPF, JobKind::Copy, false, picture, 0, 0});
}
void addList(unsigned picture, const u32* words, std::size_t count, bool last, unsigned firstQuestion, unsigned questions) {
    add({{0x01000101, u32(words), count * 4, 0, 0, 0, 0, 0}, 1u << GSPGPU_EVENT_P3D, JobKind::List, last, picture, firstQuestion, questions});
}
void addCopy(unsigned picture, const Part& p) {
    const u32 color = u32(gColor), depth = u32(gDepth);
    if (p.copy == kRead) {
        constexpr u32 bytes = kScreenWidth * kScreenHeight * 2;
        flush(p.to, bytes);
        add({{0x01000103, color, u32(p.to), kWhole, kUsed, kToRgb565 | kNarrower, 0, 0}, 1u << GSPGPU_EVENT_PPF, JobKind::Copy, false, picture, 0, 0, p.to, bytes});
    } else if (p.copy == kReadDepth) {
        const u32 bytes = p.columns * kRow * 4;
        flush(p.to, bytes);
        add({{0x01000104, depth + p.first * kRow * 4, u32(p.to), bytes, 0, 0, 1u << 3, 0}, 1u << GSPGPU_EVENT_PPF, JobKind::Copy, false, picture, 0, 0, p.to, bytes});
    }
    if (p.copy >= kCopies) return;
    const u32 to = u32(gCopy[p.copy]);
    // From tiles to tiles the unit only works when it halves the picture: at full size it leaves out every second row of
    // tiles. So a copy at full size is one of the bytes as they are.
    if (p.copy) add({{0x01000104, p.copy == kDepthCopy ? depth : color, to, kBufferBytes, 0, 0, 1u << 3, 0}, 1u << GSPGPU_EVENT_PPF, JobKind::Copy, false, picture, 0, 0});
    else add({{0x01000103, color, to, kWhole, kWhole, kTiled | kHalf, 0, 0}, 1u << GSPGPU_EVENT_PPF, JobKind::Copy, false, picture, 0, 0});
}
void addTransfer(unsigned picture, EyeTransfer eye = EyeTransfer::Single) {
    Job j{{0x01000103, u32(gColor), 0, kWhole, kUsed, kToRgb8 | kNarrower, 0, 0}, 1u << GSPGPU_EVENT_PPF, JobKind::Transfer, false, picture, 0, 0};
    j.eye = eye;
    add(j);
}

} // namespace

void submit(unsigned picture, const Load* loads, unsigned loadCount, const Part* parts, unsigned count, unsigned firstQuestion, unsigned questions, float buildMs, EyeTransfer eye) {
    if (gToKeep && gSink) {
        for (unsigned i = 0; i < count; ++i) gSink(picture, i, parts[i].words, parts[i].count);
        --gToKeep;
    }
    LightLock_Lock(&gLock);
    if (gStalled) {
        LightLock_Unlock(&gLock);
        return;
    }
    for (unsigned i = 0; i < loadCount; ++i) addLoad(picture, loads[i]);
    for (unsigned i = 0; i < count; ++i) {
        addList(picture, parts[i].words, parts[i].count, i + 1 == count, firstQuestion, questions);
        gJobs[(gHead - 1) % std::size(gJobs)].audit = parts[i].audit;
        addCopy(picture, parts[i]);
        if (parts[i].second != kNoCopy) addCopy(picture, {nullptr, 0, parts[i].second});
    }
    addTransfer(picture, eye);
    gJobs[(gHead - 1) % std::size(gJobs)].buildMs = buildMs;
    kick();
    LightLock_Unlock(&gLock);
}

bool submitSlowly(unsigned picture, const Load* loads, unsigned loadCount, const Part* parts, unsigned count, float* microseconds, unsigned most) {
    constexpr std::size_t kRoom = 48 * 1024;
    auto* one = static_cast<u32*>(linearMemAlign(kRoom * 4, 16));
    if (!one) return false;
    const auto idle = [] {
        for (;;) {
            LightLock_Lock(&gLock);
            checkStallLocked();
            const bool nothing = gHead == gTail && !gWaiting;
            LightLock_Unlock(&gLock);
            svcSleepThread(200'000);
            if (nothing || gStalled) return;
        }
    };
    const auto run = [&](auto&& job) {
        LightLock_Lock(&gLock);
        if (!gStalled) {
            job();
            kick();
        }
        LightLock_Unlock(&gLock);
        idle();
        return float(gJobTime);
    };
    const auto end = [&](std::size_t n) {
        one[n] = 1, one[n + 1] = commandHead(reg::PictureFlush, 15, 0, false); // Its pixels to the memory
        one[n + 2] = 0x12345678, one[n + 3] = commandHead(reg::Finalize, 15, 0, false);
        n += 4;
        while (n % 4) one[n] = 0x12345678, one[n + 1] = commandHead(reg::Finalize, 15, 0, false), n += 2;
        flush(one, n * 4);
        return n;
    };
    idle();
    float empty = 1e9f;
    for (unsigned i = 0; i < 16; ++i) empty = std::min(empty, run([&] { addList(picture, one, end(0), false, 0, 0); }));
    for (unsigned i = 0; i < loadCount; ++i) run([&] { addLoad(picture, loads[i]); });
    unsigned draw = 0;
    bool fine = true;
    for (unsigned i = 0; i < count; ++i) {
        const u32* w = parts[i].words;
        std::size_t from = 0, at = 0;
        bool drawn = false;
        while (!gStalled && at < parts[i].count) {
            const u32 head = w[at + 1], r = head & 0xFFFF, further = head >> 20 & 0xFF;
            // What follows a drawing and belongs to it: indexed() and arrays() in painter.cpp.
            if (drawn && r != reg::StartDraw && r != reg::GeometryConfig && r != reg::GeometryConfig2 && r != reg::VertexFunction && r != reg::PrimitiveConfig) {
                const std::size_t n = at - from;
                if (n + 8 > kRoom) fine = false;
                else {
                    std::copy(w + from, w + at, one);
                    const float ms = run([&] { addList(picture, one, end(n), false, 0, 0); });
                    if (draw < most) microseconds[draw] = (ms - empty) * 1000;
                }
                ++draw;
                from = at;
                drawn = false;
            }
            if (r == reg::DrawArrays || r == reg::DrawElements) drawn = true;
            at += 2 + further + (further & 1);
        }
        if (gStalled) return false; // The hung job may still be reading one; keep it until exit.
        std::size_t n = parts[i].count - from;
        while (n >= 2 && w[from + n - 1] == commandHead(reg::Finalize, 15, 0, false)) n -= 2; // end() writes it again
        if (n + 8 > kRoom) fine = false;
        else {
            std::copy(w + from, w + from + n, one);
            run([&] { addList(picture, one, end(n), i + 1 == count, 0, 0); }); // Its length has to be a multiple of 16 bytes too
        }
        if (parts[i].copy != kNoCopy) run([&] { addCopy(picture, parts[i]); });
        if (parts[i].second != kNoCopy) run([&] { addCopy(picture, {nullptr, 0, parts[i].second}); });
    }
    run([&] { addTransfer(picture); });
    if (gStalled) return false;
    linearFree(one);
    return fine;
}

unsigned ask(unsigned x, unsigned y) {
    gQuestions[gAsked % std::size(gQuestions)] = {u16(x), u16(y), 0, false};
    return gAsked++;
}
bool answer(unsigned question, u32& depth) {
    if (gAsked - question - 1 >= std::size(gQuestions)) return false; // Not asked yet, or long ago
    LightLock_Lock(&gLock);
    const Question q = gQuestions[question % std::size(gQuestions)];
    LightLock_Unlock(&gLock);
    if (q.answered) depth = q.depth;
    return q.answered;
}

void keepLists(ListSink sink, unsigned pictures) { gSink = sink, gToKeep = pictures; }
unsigned listsDone() { return gListsDone; }
bool stalled() { return gStalled; }

// The GPU stopped when one job has been running for four seconds. The wait's own time limit says nothing by itself:
// it can end early (the emulator does that).
void waitList(unsigned picture, Waiter who) {
    while (!gStalled && int(gListsDone - picture) <= 0) {
        if (LightEvent_WaitTimeout(&gListEvent[unsigned(who)], 1'000'000'000ll) == 0) continue;
        LightLock_Lock(&gLock);
        checkStallLocked();
        LightLock_Unlock(&gLock);
    }
}

unsigned refreshes() { return gRefreshes; }
void waitRefresh(unsigned count) {
    while (int(gRefreshes - count) < 0) syncArbitrateAddress(const_cast<s32*>(reinterpret_cast<const volatile s32*>(&gRefreshes)), ARBITRATION_WAIT_IF_LESS_THAN, s32(count));
}

Times times(bool startInterval) {
    LightLock_Lock(&gLock);
    if (startInterval) {
        gTimes.timed = 0;
        gTimes.peakBuild = gTimes.peakGpu = 0;
        gTimes.slowest = {};
    }
    Times t = gTimes;
    t.shown = gShownBefore; // present() may have run again between refreshes
    LightLock_Unlock(&gLock);
    reportTrace(startInterval);
    return t;
}

bool capture(std::uint8_t* rows, unsigned* shown) {
    LightLock_Lock(&gLock);
    // A refresh can retire the displayed buffer during the column-to-row
    // copy. Keep it out of the transfer pool without blocking the IRQ thread.
    const int n = gReading < 0 ? gShown : -1;
    if (n >= 0) gReading = n;
    if (shown) *shown = gTimes.shown;
    LightLock_Unlock(&gLock);
    if (n < 0) return false;
    GSPGPU_InvalidateDataCache(gLcd[n], kLcdBytes);
    const auto* from = static_cast<const std::uint8_t*>(gLcd[n]);
    for (unsigned x = 0; x < kScreenWidth; ++x)
        for (unsigned y = 0; y < kScreenHeight; ++y) {
            const std::uint8_t* p = from + (x * kScreenHeight + y) * 3;
            std::uint8_t* q = rows + (y * kScreenWidth + x) * 3;
            q[0] = p[0], q[1] = p[1], q[2] = p[2];
        }
    LightLock_Lock(&gLock);
    gReading = -1;
    if (gShown != n) {
        gFree |= 1u << n;
        if (gStarved) kick();
    }
    LightLock_Unlock(&gLock);
    return true;
}

} // namespace render::device
