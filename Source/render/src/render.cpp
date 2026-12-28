#include "render/hand.hpp"
#include "render/audit.hpp"
#include "render/mist.hpp"
#include "device.hpp"
#include "matrix.hpp"
#include "check_lists.hpp"
#include "painter.hpp"
#include "program_words.h"
#include "sight.hpp"

#include <3ds.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const unsigned char wwVertexPrograms[];
extern const unsigned int wwVertexPrograms_size;

namespace render {

Current current;                     // No constructor: whatever is made before main() may ask
namespace {

// Three steps are alive at a time: the one the game writes, the one the second core turns into commands, and the
// one before that, whose matrices the second still needs.
constexpr unsigned kSteps = 3, kLists = 4;
constexpr std::size_t kStepBytes = 1536 * 1024, kListWords = 160 * 1024;
constexpr double kTicksPerMs = 268111.856;

// What a camera was when it was last used.
struct Last {
    Matrix view;
    float place[3], projection[4][4], origin[3];
    unsigned step;
    bool there;
    const Eye* eye;                  // Of that step
    const Pose* world;
};

// Shows nothing: for a camera that found no room any more.
constexpr Eye kLostEye{kUnit, kUnit, {{0, 0, 0, 2}, {0, 0, 0, 2}, {0, 0, 0, 0}, {0, 0, 0, 1}}, {}, false, true};

void* gStepMemory;
u32* gListMemory;
std::atomic<u32*> gAuditMemory{};
Record gRecords[kSteps];
Last gLast[unsigned(Slot::Count)];
unsigned& gStep = current.step;     // The step the game draws; those before it are handed over
unsigned gPictures;                  // Pictures of all steps begun
bool gInStep;
const Surface* gKept;                // The last surface keepSurface() kept in this step
float (&gOrigin)[3] = current.origin; // Where the vertices of world() count from
float (&gEyePlace)[3] = current.eyePlace;
Pose gUnitWorld{&kUnit, nullptr, nullptr, 1, false, false, 0, 0}; // The painter writes in it
const Pose*& gWorld = current.world; // Null before the first step
unsigned gCopies;                    // Of the picture, in this step
std::uint8_t* gQuads;                // Where the step's next quads go, and how many bytes are left there
std::size_t gQuadsLeft;
BatchEntry* gQuadEntry;              // The draw that the last quads belong to
std::uint16_t* gShared;              // The same for the indices of shared()
std::size_t gSharedLeft;
std::uint32_t gSharedFirst;          // Vertices that the draw has already
constexpr std::size_t kSharedRoom = 8 * kMostPattern;
const Eye* gEye;                     // Of the last camera() or flat(); null: unknown

Sight gSight;                        // For vertices of world()
const Eye* gSightEye;                // Whose it is
constexpr std::size_t kQuadRoom = 4 * kMostQuads * kMostStride;
alignas(8) std::uint8_t gNowhere[kQuadRoom]; // Quads there was no room for

Fixed gFixed;
void* gFixedMemory;
Thread gThread;
LightSemaphore gHanded;
std::atomic<bool> gBuilding{};
LightEvent gBuiltEvent;
volatile unsigned gBuilt;            // Steps whose commands are written
volatile bool gStop;
Count gCount;
VideoMemory* gVideo;                 // The painter's
unsigned gLost;
bool gDirectMist;

Record& record() { return gRecords[gStep % kSteps]; }

// The images and indices every picture uses.
bool makeFixed() {
    constexpr std::size_t kRamp = 256 * 8 * 2, kWhite = 8 * 8 * 2, kIndices = kQuads * 6 * 2;
    constexpr std::size_t kHeads = 640, kLampSide = 32, kLampBytes = kLampSide * kLampSide * 2;
    constexpr auto size = kHeads + 2 * kRamp + kLampBytes + kWhite + kIndices + 4 * sizeof(Vertex);
    auto* memory = static_cast<u8*>(gFixedMemory = device::linear(size, 128));
    if (!memory) return false;
    std::memset(memory, 0, kHeads);
    static_assert((8 + 2 * device::kCopies + device::kGlows) * sizeof(native::Image) <= kHeads);
    auto* images = reinterpret_cast<native::Image*>(memory);
    u8* pixels = memory + kHeads;
    const auto image = [&](native::Image& t, unsigned width, unsigned widthLog2) {
        t.format = native::PixelFormat::LA8;
        t.alpha = 2;
        t.width = u16(width), t.height = 8;
        t.widthLog2 = u8(widthLog2), t.heightLog2 = 3;
        t.minFilter = t.magFilter = 1;
        t.levels = 1;
        t.dataSize = width * 16;
        t.data = std::int32_t(pixels - reinterpret_cast<u8*>(&t));
    };
    image(images[0], 256, 8);
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 256; ++x) {
            u8* p = pixels + native::texelIndex(x, y, 256) * 2;
            p[0] = u8(x), p[1] = 255; // Alpha, then grey
        }
    pixels += kRamp;
    native::Image& slow = images[6 + 2 * device::kCopies + device::kGlows];
    image(slow, 256, 8);
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 256; ++x) {
            const float share = float(x) / 255;
            u8* p = pixels + native::texelIndex(x, y, 256) * 2;
            p[0] = u8(share * std::sqrt(share) * 255 + 0.5f), p[1] = 255;
        }
    pixels += kRamp;
    // How a lamp's light falls off to both sides of the middle. It is taken twice, for right and up and for the depth,
    // and the product of the two is nearly the same in all directions.
    native::Image& lamp = images[7 + 2 * device::kCopies + device::kGlows];
    image(lamp, kLampSide, 5);
    lamp.height = kLampSide, lamp.heightLog2 = 5, lamp.dataSize = kLampBytes;
    for (unsigned y = 0; y < kLampSide; ++y)
        for (unsigned x = 0; x < kLampSide; ++x) {
            const auto along = [](unsigned n) {
                const float away = std::fabs((float(n) + 0.5f) / (kLampSide / 2.f) - 1);
                return std::max((std::exp(-2.6f * away * away) - 0.085f) / 0.915f, 0.f);
            };
            u8* p = pixels + native::texelIndex(x, y, kLampSide) * 2;
            p[0] = u8(along(x) * along(y) * 255 + 0.5f), p[1] = 255;
        }
    pixels += kLampBytes;
    image(images[1], 8, 3);
    std::memset(pixels, 255, kWhite);
    pixels += kWhite;
    auto* quads = reinterpret_cast<u16*>(pixels);
    for (unsigned q = 0; q < kQuads; ++q) {
        static constexpr u8 corner[6]{0, 1, 2, 0, 2, 3};
        for (unsigned i = 0; i < 6; ++i) quads[6 * q + i] = u16(4 * q + corner[i]);
    }
    auto* quad = reinterpret_cast<Vertex*>(pixels + kIndices);
    for (unsigned i = 0; i < 4; ++i) {
        const float u = i == 1 || i == 2 ? 1.f : 0.f, v = i >= 2 ? 1.f : 0.f;
        quad[i] = {2*u-1, 2*v-1, -0.5f, u, v, {255, 255, 255, 255}};
    }
    gFixed.screenQuad = quad;
    device::flush(memory, size);
    gFixed.fogRamp = &images[0], gFixed.slowRamp = &slow, gFixed.lamp = &lamp;
    gFixed.white = &images[1];
    gFixed.quads = quads;

    for (unsigned i = 0; i < device::kCopies; ++i) {
        native::Image& t = images[2 + i];
        const bool half = Copy(i) == Copy::Soft, depth = Copy(i) == Copy::Depth;
        t.format = native::PixelFormat::RGBA8;
        t.widthLog2 = half ? 7 : 8, t.heightLog2 = half ? 8 : 9;
        t.width = u16(1u << t.widthLog2), t.height = u16(1u << t.heightLog2);
        t.minFilter = t.magFilter = !depth;
        t.levels = 1;
        t.data = std::int32_t(static_cast<u8*>(device::copyPlace(i)) - reinterpret_cast<u8*>(&t));
        gFixed.copies[i] = &t;
    }
    native::Image& small = images[2 + device::kCopies];
    small.format = native::PixelFormat::RGBA4;
    small.alpha = 2;
    small.widthLog2 = 8, small.heightLog2 = 9;
    small.width = 256, small.height = 512;
    small.minFilter = small.magFilter = 1;
    small.levels = 1;
    small.data = std::int32_t(static_cast<u8*>(device::silhouettePlace()) - reinterpret_cast<u8*>(&small));
    gFixed.silhouettes = &small;
    gFixed.mist = nullptr;
    if (device::mistPlace()) {
        native::Image& mist = images[3 + device::kCopies];
        mist.format = native::PixelFormat::RGBA8;
        mist.alpha = 2;
        mist.widthLog2 = device::kMistX, mist.heightLog2 = device::kMistY;
        mist.width = device::mist().width, mist.height = device::mist().height;
        mist.minFilter = mist.magFilter = mist.levels = 1;
        mist.data = std::int32_t(static_cast<u8*>(device::mistPlace()) - reinterpret_cast<u8*>(&mist));
        gFixed.mist = &mist;
    }
    for (unsigned i = 0; i < device::kCopies; ++i) {
        native::Image& t = images[4 + device::kCopies + i];
        t.format = native::PixelFormat::RGBA8;
        t.alpha = 2;
        t.widthLog2 = 8, t.heightLog2 = 9;
        t.width = 256, t.height = 512;
        t.minFilter = t.magFilter = Copy(i) == Copy::Soft; // Between four pixels, or in the middle of one
        t.levels = 1;
        t.data = std::int32_t(static_cast<u8*>(device::picturePlace(Copy(i) == Copy::Depth)) - reinterpret_cast<u8*>(&t));
        gFixed.picture[i] = &t;
    }

    // The picture once more, to be read between its pixels for the glow of the HD mode.
    native::Image& wide = images[4 + 2 * device::kCopies];
    wide = images[4 + device::kCopies];
    wide.minFilter = wide.magFilter = 1;
    wide.data = std::int32_t(static_cast<u8*>(device::picturePlace(false)) - reinterpret_cast<u8*>(&wide));
    gFixed.wide = &wide;
    for (unsigned i = 0; i < device::kGlows; ++i) {
        gFixed.glow[i] = nullptr;
        if (!device::glowPlace(i)) continue;
        native::Image& t = images[5 + 2 * device::kCopies + i];
        t.format = native::PixelFormat::RGBA8;
        t.alpha = 2;
        t.widthLog2 = i == 0 || i == 3 ? 7 : 6, t.heightLog2 = u8(t.widthLog2 + 1);
        t.width = u16(1u << t.widthLog2), t.height = u16(1u << t.heightLog2);
        t.minFilter = t.magFilter = t.levels = 1;
        t.data = std::int32_t(static_cast<u8*>(device::glowPlace(i)) - reinterpret_cast<u8*>(&t));
        gFixed.glow[i] = &t;
    }

    gFixed.sun = nullptr;
    if (device::sunPlace()) {
        native::Image& t = images[5 + 2 * device::kCopies + device::kGlows];
        t.format = native::PixelFormat::RGBA8;
        t.widthLog2 = t.heightLog2 = 9;
        t.width = t.height = u16(device::kSunSize);
        t.minFilter = t.magFilter = t.levels = 1;
        t.data = std::int32_t(static_cast<u8*>(device::sunPlace()) - reinterpret_cast<u8*>(&t));
        gFixed.sun = &t;
    }

    // The words of the first program load the code of both.
    constexpr unsigned kRoom = 2048;
    std::vector<u32> spare(kRoom);
    gFixed.program.resize(kRoom);
    const unsigned words = wwProgramWords(wwVertexPrograms, wwVertexPrograms_size, 0, gFixed.program.data(), kRoom, &gFixed.entry[0]);
    gFixed.program.resize(words);
    return words && wwProgramWords(wwVertexPrograms, wwVertexPrograms_size, 1, spare.data(), kRoom, &gFixed.entry[1]);
}

void (*gCostLine)(const char*);
volatile unsigned gCostPictures;
const Entry** gNotes;

// The name of the material that a shape of a model has.
const char* materialOf(const native::Model& m, unsigned shape) {
    const auto* base = reinterpret_cast<const u8*>(&m);
    const auto swapped = [&](std::size_t i) { const u16 v = reinterpret_cast<const u16*>(base + m.hierarchy)[i]; return u16(v << 8 | v >> 8); };
    unsigned material = 0;
    for (std::size_t i = 0;; i += 2) {
        const u16 type = swapped(i), value = swapped(i + 1);
        if (type == 0) return "?";
        if (type == 0x11) material = value;
        if (type == 0x12 && value == shape) break;
    }
    const u8* names = base + m.materialNames; // The game's table: big-endian pairs of a key and a place
    const u8* pair = names + 4 + 4 * material;
    return material < m.materialCount ? reinterpret_cast<const char*>(names + (pair[2] << 8 | pair[3])) : "?";
}

void drawSlowly(unsigned picture) {
    auto* cost = static_cast<float*>(std::calloc(Painter::kNotes, sizeof(float)));
    char line[160];
    if (!cost || !gNotes || !device::submitSlowly(picture, gVideo->loads(), gVideo->loadCount(), gCount.part, gCount.parts, cost, Painter::kNotes)) gCostLine("costs: not enough memory\n");
    float all = 0;
    const unsigned draws = std::min(gCount.draws, Painter::kNotes);
    for (unsigned d = 0; cost && gNotes && d < draws; ++d) {
        const Entry* e = gNotes[d];
        all += cost[d];
        if (!e) continue;
        if (e->kind == Kind::Mesh || e->kind == Kind::Copies) {
            const auto& m = *static_cast<const MeshEntry*>(e);
            std::snprintf(line, sizeof line, "cost %u %u %.1f mesh %s %p %u\n", picture, d, cost[d], materialOf(*m.model, m.shape), static_cast<const void*>(m.model), m.shape);
        } else if (e->kind == Kind::Batch || e->kind == Kind::Mist) {
            const auto& b = *static_cast<const BatchEntry*>(e);
            std::snprintf(line, sizeof line, "cost %u %u %.1f batch %p %p %lu\n", picture, d, cost[d], static_cast<const void*>(b.surface->look), static_cast<const void*>(b.surface->image[0]), b.count);
        } else std::snprintf(line, sizeof line, "cost %u %u %.1f kind %u\n", picture, d, cost[d], unsigned(e->kind));
        gCostLine(line);
    }
    std::snprintf(line, sizeof line, "costs of picture %u: %u drawings, %.2f ms\n", picture, draws, all / 1000);
    gCostLine(line);
    std::free(cost);
}

void audit(Count& count) {
    u32* const memory = gAuditMemory.load();
    if (!memory) return;
    for (unsigned i = 0; i < count.parts; ++i) {
        auto& p = count.part[i];
        u32* copy = memory + (p.words - gListMemory);
        std::memcpy(copy, p.words, p.count * 4);
        p.audit = copy;
    }
}

#ifdef WW_CHECK_PAIRS
// Every 16th step: both lists once more and each on its own, with nothing left out, must ask for the same. And what a list
// on its own shows must be in those that went to the GPU.
void checkPairs(Painter& painter, const Record& r, const Words (&given)[2]) {
    static u32* spare = static_cast<u32*>(device::linear(3 * kListWords * 4, 128));
    static unsigned steps, lines;
    if (!spare || steps++ % 16 || lines >= 400) return;
    Words w[3];
    const auto clean = [&](unsigned i) { w[i] = Words(spare + i * kListWords, spare + (i + 1) * kListWords); };
    char where[2][160]{}, line[512];
    unsigned missing[2];
    for (unsigned k = 0; k < 2; ++k) {
        clean(2);
        painter.check = Painter::Check::Again;
        painter.paint(r, !k, !k, w[2]);
        missing[k] = missingDrawings(w[2].data(), w[2].size(), given[k].data(), given[k].size());
    }
    Count counts[2];
    clean(0), clean(1);
    painter.check = Painter::Check::Everything;
    painter.paintBoth(r, w[0], w[1], counts);
    ListsDiffer d[2];
    for (unsigned k = 0; k < 2; ++k) {
        clean(2);
        painter.paint(r, !k, !k, w[2]);
        d[k] = compareLists(w[k].data(), w[k].size(), w[2].data(), w[2].size(), where[k], sizeof where[k]);
    }
    painter.check = Painter::Check::None;
    std::snprintf(line, sizeof line, "pair of picture %u: %u and %u drawings, %u and %u differences, %u and %u missing, %u and %u stretched %s | %s\n", r.firstPicture,
                  d[0].drawings, d[1].drawings, d[0].different, d[1].different, missing[0], missing[1], d[0].stretched, d[1].stretched, where[0], where[1]);
    std::fputs(line, stdout);
    ++lines;
}
#else
void checkPairs(Painter&, const Record&, const Words (&)[2]) {}
#endif

// The two pictures of a step from one walk over what it drew.
void buildBoth(Painter& painter, const Record& r) {
    if (r.firstPicture + 1 >= kLists) device::waitList(r.firstPicture + 1 - kLists, device::Waiter::Builder);
    if (device::stalled()) return;
    gBuilding.store(true, std::memory_order_relaxed);
    Words words[2];
    for (unsigned part = 0; part < 2; ++part) {
        u32* const memory = gListMemory + (r.firstPicture + part) % kLists * kListWords;
        words[part] = Words(memory, memory + kListWords);
    }
    const u64 start = svcGetSystemTick();
    static Count counts[2];
    const bool stereo = r.stereo > 0.f;
    if (stereo) {
        for (unsigned part = 0; part < 2; ++part) {
            counts[part] = painter.paint(r, false, !part, words[part], part ? r.stereo : -r.stereo);
            audit(counts[part]);
            device::flush(words[part].data(), words[part].size() * 4);
            const float buildMs = part ? float(double(svcGetSystemTick() - start) / kTicksPerMs) : 0.f;
            const device::EyeTransfer eye = part ? device::EyeTransfer::Right : device::EyeTransfer::Left;
            device::submit(r.firstPicture + part, gVideo->loads(), gVideo->loadCount(), counts[part].part, counts[part].parts, r.firstQuestion, part ? r.questions : 0, buildMs, eye);
        }
        gBuilding.store(false, std::memory_order_relaxed);
        if (counts[0].overflow || counts[1].overflow) ++gLost;
        gCount = counts[1];
        return;
    }
    painter.paintBoth(r, words[0], words[1], counts);
    const float buildMs = float(double(svcGetSystemTick() - start) / kTicksPerMs) / 2; // Of each
    gBuilding.store(false, std::memory_order_relaxed);
    if (counts[0].overflow || counts[1].overflow) ++gLost;
    gCount = counts[1];
    // What is brought into the GPU's own memory comes before the first of the two.
    for (unsigned part = 0; part < 2; ++part) {
        audit(counts[part]);
        device::flush(words[part].data(), words[part].size() * 4);
        device::submit(r.firstPicture + part, gVideo->loads(), part ? 0 : gVideo->loadCount(), counts[part].part, counts[part].parts, r.firstQuestion, part ? r.questions : 0, buildMs);
    }
    checkPairs(painter, r, words);
}

void work(void*) {
    Painter painter(gFixed);
    gVideo = &painter.video();
    gVideo->start();
    for (unsigned n = 0;; ++n) {
        LightSemaphore_Acquire(&gHanded, 1);
        if (gStop) {
            gVideo->stop();
            return;
        }
        const Record& r = gRecords[n % kSteps];
        device::flush(r.vertexStart(), r.vertexSize());
        const bool both = r.pictures == 2 && !gCostPictures;
        if (both) buildBoth(painter, r);
        for (unsigned part = both ? 2 : 0; part < r.pictures; ++part) {
            const unsigned picture = r.firstPicture + part;
            if (picture >= kLists) device::waitList(picture - kLists, device::Waiter::Builder); // Its command memory is free again
            // A timeout releases the waiter, never the GPU's slot. Acknowledge
            // the step below so finish() can still join the builder.
            if (device::stalled()) break;
            gBuilding.store(true,std::memory_order_relaxed);
            u32* memory = gListMemory + picture % kLists * kListWords;
            Words words(memory, memory + kListWords);
            const u64 start = svcGetSystemTick();
            const bool slowly = gCostPictures;
            if (slowly) painter.notes = gNotes = static_cast<const Entry**>(std::calloc(Painter::kNotes, sizeof(Entry*)));
            gCount = painter.paint(r, part + 1 < r.pictures, !part, words);
            audit(gCount);
            device::flush(words.data(), words.size() * 4);
            const float buildMs = float(double(svcGetSystemTick() - start) / kTicksPerMs);
            gBuilding.store(false,std::memory_order_relaxed);
            if (gCount.overflow) ++gLost;
            const bool last = part + 1 == r.pictures;
            if (slowly) {
                drawSlowly(picture);
                painter.notes = nullptr;
                std::free(gNotes);
                --gCostPictures;
            } else device::submit(picture, gVideo->loads(), gVideo->loadCount(), gCount.part, gCount.parts, r.firstQuestion, last ? r.questions : 0, buildMs);
        }
        gBuilt = n + 1;
        LightEvent_Signal(&gBuiltEvent);
    }
}

void waitBuilt(unsigned steps) {
    while (int(gBuilt - steps) < 0) LightEvent_Wait(&gBuiltEvent);
}

// The camera jumped: nothing lies between its two places.
bool jumped(const Last& last, const Matrix& view, const float* eye) {
    float turn = 0, way = 0;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) turn += last.view.m[r][c] * view.m[r][c];
        const float d = eye[r] - last.place[r];
        way += d * d;
    }
    return (turn - 1) / 2 < 0.82f || way > 800.f * 800.f; // 35 degrees
}

} // namespace

bool buildingCommands() { return gBuilding.load(std::memory_order_relaxed); }
void costs(void (*line)(const char*), unsigned pictures) { gCostLine = line, gCostPictures = pictures; }
void keepLists(void (*sink)(unsigned, unsigned, const std::uint32_t*, std::size_t), unsigned pictures) { device::keepLists(sink, pictures); }

bool start(void (*report)(const char*)) {
    if (!device::start(report)) return false;
    gStepMemory = device::linear(kSteps * kStepBytes, 128);
    gListMemory = static_cast<u32*>(device::linear(kLists * kListWords * 4, 128));
    if (!gStepMemory || !gListMemory || !makeFixed()) return false;
    for (unsigned i = 0; i < kSteps; ++i) gRecords[i].place(static_cast<u8*>(gStepMemory) + i * kStepBytes, kStepBytes);
    for (Last& l : gLast) l = {};
    gStep = gPictures = 0;
    gWorld = &gUnitWorld;
    gBuilt = 0;
    gStop = false;
    gInStep = false;
    LightSemaphore_Init(&gHanded, 0, kSteps + 1);
    LightEvent_Init(&gBuiltEvent, RESET_ONESHOT);
    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    gThread = threadCreate(work, nullptr, 32 * 1024, 0x19, isNew ? 2 : 1, false);
    if (!gThread) report("Renderer: dedicated worker unavailable, sharing the game core");
    if (!gThread) gThread = threadCreate(work, nullptr, 32 * 1024, 0x19, -2, false);
    return gThread != nullptr;
}

bool auditLists() {
    if (!gAuditMemory.load()) gAuditMemory = static_cast<u32*>(device::linear(kLists * kListWords * 4, 128));
    return gAuditMemory.load() != nullptr;
}

void stop() {
    if (!gThread) return;
    finish();
    gStop = true;
    LightSemaphore_Release(&gHanded, 1);
    threadJoin(gThread, U64_MAX);
    threadFree(gThread);
    gThread = nullptr;
    device::stop();
    device::releaseLinear(gFixedMemory);
    device::releaseLinear(gListMemory);
    if (u32* audit = gAuditMemory.exchange(nullptr)) device::releaseLinear(audit);
    device::releaseLinear(gStepMemory);
}

void beginStep(unsigned pictures) {
    Record& r = record();
    if (gStep >= 2) waitBuilt(gStep - 1);                       // The step before last has read its predecessor
    if (gStep >= kSteps) device::waitList(r.firstPicture + r.pictures - 1, device::Waiter::Game); // The GPU has read this memory's vertices
    if (device::stalled()) return;
    r.empty();
    const float slider = device::stereoAvailable() ? osGet3DSliderState() : 0.f;
    const float stereo = slider > 0.01f ? std::min(slider, 1.f) : 0.f;
    const unsigned count = stereo > 0.f ? 2u : pictures;
    r.stereo = stereo;
    r.firstPicture = gPictures;
    r.pictures = count;
    gPictures += count;
    gKept = nullptr;
    gQuads = nullptr;
    gQuadsLeft = 0;
    gQuadEntry = nullptr;
    gShared = nullptr;
    gSharedLeft = 0;
    gEye = gSightEye = nullptr;
    gOrigin[0] = gOrigin[1] = gOrigin[2] = 0;
    gWorld = &gUnitWorld;
    gCopies = 0;
    gInStep = true;
}

void endStep() {
    gInStep = false;
    gLost += record().lost;
    ++gStep;
    LightSemaphore_Release(&gHanded, 1);
}

void finish() {
    waitBuilt(gStep);
    const unsigned pictures = gInStep ? record().firstPicture : gPictures; // Those of an unfinished step do not come yet
    if (pictures) device::waitList(pictures - 1, device::Waiter::Game);
}

unsigned refreshes() { return device::refreshes(); }
void waitRefresh(unsigned count) { device::waitRefresh(count); }

void* keepBytes(std::size_t size) { return record().bytes(size); }
void* vertexBytes(std::size_t size) { return record().vertexBytes(size); }
native::Image* keepImage(native::PixelFormat format, unsigned widthLog2, unsigned heightLog2) {
    const std::size_t size = (std::size_t(native::bitsPerPixel(format)) << (widthLog2 + heightLog2)) / 8;
    auto* image = keep<native::Image>();
    auto* room = static_cast<std::uint8_t*>(vertexBytes(size + native::kGpuAlign - 32));
    if (!image || !room) return nullptr;
    room += -reinterpret_cast<std::uintptr_t>(room) & (native::kGpuAlign - 1);
    *image = {};
    image->format = format;
    image->alpha = 2;
    image->width = std::uint16_t(1u << widthLog2), image->height = std::uint16_t(1u << heightLog2);
    image->widthLog2 = std::uint8_t(widthLog2), image->heightLog2 = std::uint8_t(heightLog2);
    image->dataSize = std::uint32_t(size);
    image->minFilter = image->magFilter = 1;
    image->levels = 1;
    image->data = std::int32_t(room - reinterpret_cast<std::uint8_t*>(image));
    return image;
}

void camera(Slot slot, const Matrix& view, const float projection[4][4]) {
    gEye = nullptr;
    auto* e = record().add<CameraEntry>(Kind::Camera);
    if (!e) return;
    Last& last = gLast[unsigned(slot)];
    if (last.eye && last.step == gStep && !std::memcmp(&last.view, &view, sizeof view) && !std::memcmp(last.projection, projection, sizeof last.projection)) {
        e->eye = last.eye;           // The same again after something else, a drawing on the screen for example
        std::copy(last.origin, last.origin + 3, gOrigin);
        std::copy(last.place, last.place + 3, gEyePlace);
        gWorld = last.world;
        gEye = e->eye;
        return;
    }
    auto* eye = keep<Eye>();
    if (!eye) {
        e->eye = &kLostEye;
        return;
    }
    Matrix back = kUnit;
    const bool turned = inverse(view, back);
    const float place[3]{back.m[0][3], back.m[1][3], back.m[2][3]};
    eye->view = view;
    std::memcpy(eye->projection, projection, sizeof eye->projection);
    eye->moves = turned && last.there && last.step + 1 == gStep && !jumped(last, view, place);
    eye->before = last.view;
    std::memcpy(eye->projectionBefore, last.projection, sizeof last.projection);
    eye->flat = false;
    e->eye = last.eye = eye;
    last.view = view;
    std::copy(place, place + 3, last.place);
    std::copy(place, place + 3, gEyePlace);
    std::memcpy(last.projection, projection, sizeof last.projection);
    last.step = gStep;
    last.there = turned;

    // The origin moves in long steps: a multiple of 64 has no digits that a sum would lose.
    struct World { Pose pose; Matrix matrix; };
    auto* world = turned ? keep<World>() : nullptr;
    for (int i = 0; i < 3; ++i) gOrigin[i] = world ? std::nearbyint(place[i] / 64) * 64 : 0;
    gWorld = &gUnitWorld;
    if (world) {
        world->matrix = kUnit;
        for (int i = 0; i < 3; ++i) world->matrix.m[i][3] = gOrigin[i];
        world->pose = {&world->matrix, nullptr, nullptr, 1, false, false, 0, 0};
        gWorld = &world->pose;
    }
    std::copy(gOrigin, gOrigin + 3, last.origin);
    gEye = eye;
    last.world = gWorld;
}

void flat(const float projection[4][4]) {
    gEye = nullptr;
    auto* e = record().add<CameraEntry>(Kind::Camera);
    if (!e) return;
    auto* eye = keep<Eye>();
    if (!eye) {
        e->eye = &kLostEye;
        return;
    }
    *eye = {};
    eye->view = eye->before = kUnit;
    std::memcpy(eye->projection, projection, sizeof eye->projection);
    eye->flat = true;
    e->eye = gEye = eye;
    gOrigin[0] = gOrigin[1] = gOrigin[2] = 0;
    gWorld = &gUnitWorld;
}

void viewport(float x, float y, float width, float height) {
    if (auto* e = record().add<ViewportEntry>(Kind::Viewport)) e->x = x, e->y = y, e->width = width, e->height = height;
}

void scissor(int x, int y, int width, int height) {
    auto* e = record().add<ScissorEntry>(Kind::Scissor);
    if (!e) return;
    if (width <= 0 || height <= 0) {
        e->x = e->y = e->width = e->height = 0;
        return;
    }
    const int x0 = std::clamp(x, 0, int(device::kScreenWidth) - 1), y0 = std::clamp(y, 0, int(device::kScreenHeight) - 1);
    const int x1 = std::clamp(x + width, x0 + 1, int(device::kScreenWidth)), y1 = std::clamp(y + height, y0 + 1, int(device::kScreenHeight));
    e->x = std::int16_t(x0), e->y = std::int16_t(y0), e->width = std::int16_t(x1 - x0), e->height = std::int16_t(y1 - y0);
}

static bool gActors;
void actors(bool on) { gActors = on; }

void mesh(const Surface* surface, const Pose* pose, const native::Model& model, unsigned shape) {
    if (!surface || !pose || !surface->look || !pose->now || shape >= model.shapeCount) return;
    auto* e = record().add<MeshEntry>(Kind::Mesh);
    if (!e) return;
    e->surface = surface;
    e->pose = pose;
    e->model = &model;
    e->shape = std::uint16_t(shape);
    e->actor = gActors;
}

void copies(const Surface* surface, const Pose* pose, const native::Model& model) {
    if (!surface || !pose || !surface->look || !pose->now || !pose->count || !model.shapeCount) return;
    auto* e = record().add<MeshEntry>(Kind::Copies);
    if (!e) return;
    e->surface = surface;
    e->pose = pose;
    e->model = &model;
    e->shape = 0;
    e->actor = false;
}

const Pose* eye() {
    static Pose kept{&kUnit, nullptr, nullptr, 1, true, false, 0, 0};
    return &kept;
}

static BatchEntry* addBatch(const Surface* surface, const Pose* pose, Primitive primitive, std::uint16_t flags, unsigned stride, const void* vertices, unsigned count) {
    if (!surface || !pose || !surface->look || !pose->now || !vertices || !count) return nullptr;
    auto* e = record().add<BatchEntry>(Kind::Batch);
    if (!e) return nullptr;
    e->surface = surface;
    e->pose = pose;
    e->vertices = vertices;
    e->indices = nullptr;
    e->count = count;
    e->flags = flags;
    e->stride = std::uint8_t(stride);
    e->primitive = primitive;
    e->hardwareClip = false;
    return e;
}
void batch(const Surface* surface, const Pose* pose, Primitive primitive, std::uint16_t flags, unsigned stride, const void* vertices, unsigned count) {
    addBatch(surface, pose, primitive, flags, stride, vertices, count);
}
void batch(const Surface* surface, const Pose* pose, std::uint16_t flags, unsigned stride, const void* vertices, const std::uint16_t* indices, unsigned count, bool hardwareClip) {
    if (!indices) return;
    if (auto* e = addBatch(surface, pose, Primitive::Triangles, flags, stride, vertices, count)) {
        e->indices = indices;
        e->hardwareClip = hardwareClip;
    }
}

const Surface* keepSurface(const Surface& surface) {
    if (gKept && !std::memcmp(gKept, &surface, sizeof surface)) return gKept;
    auto* s = keep<Surface>();
    if (!s) return nullptr;
    *s = surface;
    return gKept = s;
}

void* quads(const Surface* surface, const Pose* pose, std::uint16_t flags, unsigned stride, unsigned count) {
    const std::size_t size = 4 * count * stride;
    if (!surface || !surface->look || !pose || size > kQuadRoom) return gNowhere;
    if (size > gQuadsLeft) {
        gQuads = static_cast<std::uint8_t*>(vertexBytes(kQuadRoom));
        gQuadsLeft = gQuads ? kQuadRoom : 0;
        gQuadEntry = nullptr;
        if (!gQuads) return gNowhere;
    }
    std::uint8_t* v = gQuads;
    BatchEntry* const e = gQuadEntry;
    if (e && record().isLast(e) && !e->indices && e->surface == surface && e->pose == pose && e->flags == flags) e->count += 4 * count;
    else {
        gQuadEntry = addBatch(surface, pose, Primitive::Quads, flags, stride, v, 4 * count);
        if (!gQuadEntry) return gNowhere;
    }
    gQuads += size;
    gQuadsLeft -= size;
    return v;
}

void* shared(const Surface* surface, const Pose* pose, std::uint16_t flags, unsigned stride, unsigned count, const std::uint16_t* pattern, unsigned indices) {
    const std::size_t size = count * stride;
    if (!surface || !surface->look || !pose || count > kMostShared || indices > kMostPattern) return gNowhere;
    if (size > gQuadsLeft) {
        gQuads = static_cast<std::uint8_t*>(vertexBytes(kQuadRoom));
        gQuadsLeft = gQuads ? kQuadRoom : 0;
        gQuadEntry = nullptr;
        if (!gQuads) return gNowhere;
    }
    if (indices > gSharedLeft) {
        gShared = static_cast<std::uint16_t*>(vertexBytes(kSharedRoom * sizeof(std::uint16_t)));
        gSharedLeft = gShared ? kSharedRoom : 0;
        gQuadEntry = nullptr;
        if (!gShared) return gNowhere;
    }
    std::uint8_t* const v = gQuads;
    BatchEntry* e = gQuadEntry;
    if (e && record().isLast(e) && e->indices && e->surface == surface && e->pose == pose && e->flags == flags) e->count += indices;
    else {
        gQuadEntry = e = addBatch(surface, pose, Primitive::Triangles, flags, stride, v, indices);
        if (!e) return gNowhere;
        e->indices = gShared;
        gSharedFirst = 0;
    }
    // Two numbers at a time. A draw never leaves the room of 20 KB it began in, so its numbers stay far below 65536.
    const std::uint32_t first = gSharedFirst * 0x10001;
    gSharedFirst += count;
    using Pair [[gnu::may_alias]] = std::uint32_t;
    auto* to = reinterpret_cast<Pair*>(gShared);
    const auto* from = reinterpret_cast<const Pair*>(pattern);
    for (unsigned i = indices / 2; i; --i) *to++ = *from++ + first;
    gShared += indices;
    gSharedLeft -= indices;
    gQuads += size;
    gQuadsLeft -= size;
    return v;
}

bool unseen(const float (&place)[3], const float (&way)[3], float radius, bool mayStay) {
    if (!gEye) return false;
    if (gSightEye != gEye) gSight.set(*gEye, gOrigin), gSightEye = gEye;
    return gSight.misses(place, way, radius, mayStay);
}

void directMist(bool direct) { gDirectMist = direct; }

MovingVertex* mistQuads(const Surface* surface, unsigned count) {
    // Group the overlay separately so it never inherits other batched quads.
    if (gDirectMist || !gFixed.mist || count < 48)
        return quads<MovingVertex>(surface, world(), count);
    auto* v = static_cast<MovingVertex*>(vertexBytes(4 * count * sizeof(MovingVertex)));
    auto* e = addBatch(surface, world(), Primitive::Quads, MovingVertex::kFlags, sizeof(MovingVertex), v, 4 * count);
    if (!e) return reinterpret_cast<MovingVertex*>(gNowhere);
    e->kind = Kind::Mist;
    return v;
}

void copyPicture(Copy copy, float x, float y, float width, float height, bool keep) {
    if (gCopies == kMostCopies) return;
    auto* e = record().add<CopyEntry>(Kind::Copy);
    if (!e) return;
    ++gCopies;
    e->copy = copy;
    e->keep = keep;
    e->looked = e->shown = false;
    e->x = x, e->y = y, e->width = width, e->height = height;
}

constexpr float kUpright[4][4]{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
static void silhouetteEntry(unsigned number) {
    if (auto* e = record().add<SilhouetteEntry>(Kind::Silhouette)) e->number = std::uint8_t(number);
}
void silhouette(unsigned number) {
    static constexpr native::Look look = hand::look({{hand::keep(hand::Fixed), hand::keep(hand::Fixed), hand::Nothing}});
    static constexpr Surface empty = hand::surface(look, hand::pixels(hand::Opaque, hand::NoDepth));
    silhouetteEntry(number);
    flat(kUpright);
    auto* v = quads<PlainVertex>(&empty, eye());
    for (unsigned i = 0; i < 4; ++i) v[i] = {i == 1 || i == 2 ? 1.f : -1.f, i < 2 ? 1.f : -1.f, -0.5f, {0, 0, 0, 0}};
}
void picture() { silhouetteEntry(kSilhouettes); }
const native::Image* silhouettes() { return gFixed.silhouettes; }

const char* hdMaterial(const native::Model& m, unsigned shape) { return materialOf(m, shape); }
bool hdReady() { return gFixed.glow[device::kGlows - 1]; }
void hd(const Hd& mode) { if (hdReady()) record().hd = mode; }
void brighten(bool glow) {
    if (record().hd.gain <= 0 && record().hd.glow <= 0 && record().hd.corners <= 0) return;
    if (auto* e = record().add<BrightenEntry>(Kind::Brighten)) e->glow = glow;
}

unsigned askDepth(float x, float y) {
    Record& r = record();
    if (r.questions == kMostDepths) return ~0u;
    const unsigned column = unsigned(std::clamp(x, 0.f, float(device::kScreenWidth - 1))), row = unsigned(std::clamp(y, 0.f, float(device::kScreenHeight - 1)));
    const unsigned question = device::ask(column, row);
    if (!r.questions++) r.firstQuestion = question;
    return question;
}
bool depthAnswer(unsigned question, std::uint32_t& depth) { return question != ~0u && device::answer(question, depth); }

void readPicture(std::uint16_t* pixels) {
    if (auto* e = record().add<ReadEntry>(Kind::Read)) e->to = pixels, e->first = e->columns = 0;
}
void readMarks(std::uint32_t* pixels, unsigned firstColumn, unsigned columns) {
    if (auto* e = record().add<ReadEntry>(Kind::Read)) e->to = pixels, e->first = std::uint16_t(firstColumn), e->columns = std::uint16_t(columns);
}
std::uint8_t markAt(const std::uint32_t* pixels, unsigned column, unsigned y) { return std::uint8_t(pixels[device::depthWord(column, y)] >> 24); }
bool drawn(unsigned step) {
    if (int(gBuilt - step) <= 0) return false;
    const unsigned back = gStep - step;
    if (back > kSteps || (back == kSteps && gInStep)) return true; // Its memory is in use again
    const Record& r = gRecords[step % kSteps];
    return int(device::listsDone() - (r.firstPicture + r.pictures)) >= 0;
}

unsigned lastUse() { return gInStep ? gStep : gStep - 1; }
bool waitDrawn(unsigned step) {
    if (int(gStep - step) <= 0) return drawn(step);
    while (!drawn(step)) {
        if (device::stalled()) return false;
        svcSleepThread(300'000);
    }
    return true;
}

bool stopped() { return device::stalled(); }

void clearColor(std::uint32_t rgba) { record().clear = rgba; }

bool capture(std::uint8_t* pixels) { return device::capture(pixels); }
bool captureNumbered(std::uint8_t* pixels, unsigned& shown) { return device::capture(pixels, &shown); }

Numbers numbers(bool startInterval) {
    const device::Times t = device::times(startInterval);
    const Record& r = gRecords[(gStep + kSteps - 1) % kSteps];
    Numbers n{};
    n.timedPictures = t.timed;
    n.peakBuildMs = t.peakBuild, n.peakGpuMs = t.peakGpu;
    n.peakClearMs = t.slowest.clear;
    n.peakListMs = t.slowest.list;
    n.peakCopyMs = t.slowest.copies;
    n.peakTransferMs = t.slowest.transfer;
    n.buildMs = t.displayed.build;
    n.gpuMs = t.displayed.gpu();
    n.clearMs = t.displayed.clear, n.transferMs = t.displayed.transfer;
    n.draws = gCount.draws, n.triangles = gCount.triangles, n.culledTriangles = gCount.culled, n.words = gCount.words;
    n.recordBytes = unsigned(r.recordSize()), n.vertexBytes = unsigned(r.vertexSize());
    n.pictures = t.shown, n.late = t.late;
    n.refreshTick = t.refreshTick;
    n.lost = gLost, n.crooked = crookedImages();
    std::copy(t.interrupts, t.interrupts + 6, n.interrupts);
    if (gVideo) {
        const VideoMemory::Numbers v = gVideo->numbers();
        n.images = v.images, n.meshes = v.meshes, n.imageBytes = v.imageBytes, n.meshBytes = v.meshBytes, n.freeBytes = v.freeBytes;
    }
    return n;
}

} // namespace render
