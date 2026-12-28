// The GameCube's sound hardware: the chip that mixes the instruments (JAudio's "DSP" side) and the audio interface that
// plays what was mixed, block after block.
//
// The conversation is the original one. The game asks for a frame of sound in so many parts (DsyncFrame2). For each part
// it writes the values of the 64 channels and lets them go in four groups of sixteen (DSPReleaseHalt2); the chip mixes
// them and says so with a mail, upon which the game writes the values of the next part.
//
// The mixing is done by the 3DS's own sound chip (Source/dsp, port/mixer.hpp). When that does not answer, the processor
// does it as before.
#include "port/host.hpp"
#include "port/log.hpp"
#include "port/chip_queue.hpp"
#include "port/mixer.hpp"
#include "port/settings.hpp"
#include "render/audit.hpp"

#include <dolphin/ai.h>
#include <dolphin/os.h>

#include "JSystem/JAudio/dspproc.h"

extern "C" {
#include <3ds/types.h>
#include <3ds/svc.h>
#include <3ds/synchronization.h>
#include <3ds/thread.h>
#include <3ds/allocator/linear.h>
#include <3ds/services/dsp.h>
#include <3ds/services/apt.h>
#include <3ds/synchronization.h>
#include <3ds/os.h>
#include <3ds/ndsp/ndsp.h>
#include <3ds/ndsp/channel.h>
extern const unsigned char ww_chip[], ww_chip_end[]; // Source/dsp, built by Tools/dsp/build.sh
}
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace os { bool silentTest(); }

namespace mixer {
namespace {
std::atomic<unsigned> workUs{},mixUs{},groups{},parallelGroups{};
std::atomic<bool> timing{};
std::atomic<unsigned> lateBlocks{};
OldSchedule schedule = OldSchedule::Local;
unsigned micros(unsigned start) {
    // A single message lasts far less than the 16-second tick wrap.
    return unsigned((unsigned(svcGetSystemTick())-start)*(1000000.0/268111856.0)+0.5);
}
}
void setOldSchedule(OldSchedule mode) { schedule = mode; }
OldSchedule oldSchedule() { return schedule; }
void missedBlock() { lateBlocks.fetch_add(1,std::memory_order_relaxed); }
unsigned missedBlocks() { return lateBlocks.load(std::memory_order_relaxed); }
void beginTiming() {
    workUs=0;
    mixUs=0;
    groups=0;
    parallelGroups=0;
    timing.store(os::old3ds());
}
WorkerTime endTiming() {
    timing.store(false);
    return {workUs.load(),mixUs.load(),groups.load(),parallelGroups.load()};
}
unsigned startWork() {
    return timing.load(std::memory_order_relaxed) ? unsigned(svcGetSystemTick()) : 0;
}
void finishWork(unsigned start) {
    if (start) workUs.fetch_add(micros(start),std::memory_order_relaxed);
}
static void finishGroup(unsigned start, bool parallel) {
    if (!start) return;
    mixUs.fetch_add(micros(start),std::memory_order_relaxed);
    groups.fetch_add(1,std::memory_order_relaxed);
    if (parallel) parallelGroups.fetch_add(1,std::memory_order_relaxed);
}
} // namespace mixer

namespace {

// ---- The audio interface ----

AIDCallback gDone;                       // A block has begun; the next one is wanted
const s16* volatile gBlock;              // The one that comes next: pairs of a right and a left sample
u32 gBlockBytes, gRate = AI_SAMPLERATE_32KHZ;
bool gRunning;
Thread gPlayer;

// The 3DS's own sound chip plays a queue of blocks. Three wait in it: 50 ms, in which the game may be late.
constexpr unsigned kQueue = 6, kMostSamples = 1024;
ndspWaveBuf gQueue[kQueue];
s16* gRoom;
LightEvent gPlayed;

void nextBlock() {
    const BOOL on = OSDisableInterrupts();
    if (gRunning && gDone) gDone();
    OSRestoreInterrupts(on);
}

// A recording for the tests.
s16* gTape;
volatile u32 gTapeSize, gTaped;          // In pairs of samples
void tape(const s16* from, u32 samples) {
    const u32 n = std::min(samples, gTapeSize - gTaped);
    std::memcpy(gTape + gTaped * 2, from, n * 4);
    gTaped = gTaped + n;
}

float rate() { return gRate == AI_SAMPLERATE_32KHZ ? 32028.5f : 48042.7f; }

// Keep the CPU mixer until the isolated chip test and the in-game run both pass.
constexpr bool kChipMixes = false;
void startChip();
dspHookCookie gBeforeSleep, gAfterWake;
void afterWake(DSP_HookType);
bool startOutput() {
    if (kChipMixes) {
        // Hooks run newest first. Restore after ndsp has reloaded the program.
        dspHook(&gAfterWake, afterWake);
        ndspUseComponent(ww_chip, u32(ww_chip_end - ww_chip), 0xFF, 0xFF);
    }
    const Result r = ndspInit();
    port::log("sound: chip started, result %08lx\n", (unsigned long)r);
    if (R_FAILED(r)) {
        if (kChipMixes) dspUnhook(&gAfterWake);
        return false;
    }
    gRoom = static_cast<s16*>(linearMemAlign(kQueue * kMostSamples * 4, 0x80));
    if (!gRoom) return false;
    std::memset(gRoom, 0, kQueue * kMostSamples * 4);
    LightEvent_Init(&gPlayed, RESET_ONESHOT);
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    ndspChnSetInterp(0, NDSP_INTERP_POLYPHASE);
    ndspChnSetRate(0, rate());
    if (os::silentTest()) port::log("silent test\n");
    ndspSetCallback([](void*) { LightEvent_Signal(&gPlayed); }, nullptr);
    if (kChipMixes) startChip();
    return true;
}

void setVolume(int level) {
    float volume[12]{};
    if (!os::silentTest()) volume[0] = volume[1] = settings::loudness(level);
    ndspChnSetMix(0, volume);
}

void play(void*) {
    if (startOutput()) {
        for (unsigned n = 0;; n = (n + 1) % kQueue) {
            static int heard = -1;
            if (const int level = settings::now.volume; level != heard) setVolume(heard = level);
            ndspWaveBuf& b = gQueue[n];
            while (b.status == NDSP_WBUF_QUEUED || b.status == NDSP_WBUF_PLAYING) LightEvent_Wait(&gPlayed);
            const s16* from = gBlock;
            const u32 samples = gBlockBytes ? std::min<u32>(gBlockBytes / 4, kMostSamples) : 560;
            s16* to = gRoom + n * kMostSamples * 2;
            if (gRunning && from) for (u32 i = 0; i < samples; ++i) to[i * 2] = from[i * 2 + 1], to[i * 2 + 1] = from[i * 2];
            else std::memset(to, 0, samples * 4);
            if (gTaped < gTapeSize) tape(to, samples);
            DSP_FlushDataCache(to, samples * 4);
            b = {};
            b.data_vaddr = to;
            b.nsamples = samples;
            ndspChnWaveBufAdd(0, &b);
            nextBlock();
        }
    }
    // Without a way out the blocks still pass at the right pace, so that whoever waits for one gets it.
    for (s64 next = s64(svcGetSystemTick());;) {
        next += s64(float(gBlockBytes ? gBlockBytes / 4 : 560) * 268111856.f / rate());
        const s64 left = next - s64(svcGetSystemTick());
        if (left > 0) svcSleepThread(left * 1000 / 268);
        else if (left < -26811185) next = s64(svcGetSystemTick()); // It stood still: a stop of the program
        nextBlock();
    }
}

// ---- The chip ----

struct Frame { u32 parts; s16 *left, *right; };
Frame gFrame;
LightSemaphore gAsked, gGroups;
DSPCallback gOnMail;
volatile u32 gMail;
Thread gChip;

unsigned nextPart;
// The audio producer alone selects and reads this. It never changes the
// destination of an in-flight frame, even if the builder wakes up.
bool parallelFrame;
void completePart() {
    const BOOL on = OSDisableInterrupts();
    gMail = 0xF355FF00;
    if (gOnMail) gOnMail(nullptr);  // Queues an audio message, never recurses.
    OSRestoreInterrupts(on);
}

// ---- The mixing on the 3DS's sound chip ----
//
// A list for each part goes into the chip's memory as soon as the game has written the channels; the game may go on
// with the next part at once. The chip says when a part is ready, a thread fetches it and the last one ends the frame.

mixer::ChipQueue gQueueToChip;
bool chipFrame;                                  // This frame is its work; by the audio thread, as parallelFrame
Handle gAnswer;
LightLock gChipLock;
bool gSleeping, gCheckpoint;
mixer::ChipQueue::History gHistory;

// The chip's program has just started, at the beginning or after the HOME Menu.
bool setUpChip() {
    u32 at = 0;
    if (R_FAILED(DSP_ConvertProcessAddressFromDspDram(GAME_BOX, &at)) || !at) return false;
    if (!gQueueToChip.setUp(reinterpret_cast<vu16*>(at))) return false;
    const Result r = DSP_RegisterInterruptEvents(gAnswer, DSP_INTERRUPT_PIPE, 4);
    if (R_FAILED(r)) port::log("sound: no event from the chip, %08lx\n", (unsigned long)r);
    return R_SUCCEEDED(r);
}

void beforeSleep(DSP_HookType type) {
    if (type != DSPHOOK_ONSLEEP || !gQueueToChip.on) return;
    LightLock_Lock(&gChipLock);
    gSleeping = true;
    gCheckpoint = gQueueToChip.saveHistory(gHistory);
    DSP_RegisterInterruptEvents(0, DSP_INTERRUPT_PIPE, 4);
    LightLock_Unlock(&gChipLock);
}

void afterWake(DSP_HookType type) {
    if (type != DSPHOOK_ONWAKEUP || !gQueueToChip.on) return;
    LightLock_Lock(&gChipLock);
    if (gSleeping) {
        // The ordinary reset path in fetch handles a part that was in flight.
        if (gCheckpoint) {
            const bool restored = setUpChip() && gQueueToChip.restoreHistory(gHistory);
            if (!restored) gQueueToChip.on = false;
            port::log("sound: restored channel and echo state %d\n", int(restored));
        }
        gSleeping = false;
        svcSignalEvent(gAnswer);
    }
    LightLock_Unlock(&gChipLock);
}

void fetch(void*) {
    while (true) {
        const Result result = svcWaitSynchronization(gAnswer, 100000000);
        if (result < 0) svcSleepThread(5000000); // Never a loop without a pause at this priority
        LightLock_Lock(&gChipLock);
        if (gSleeping) {
            LightLock_Unlock(&gChipLock);
            continue;
        }
        const bool was = gQueueToChip.on;
        unsigned messages = gQueueToChip.fetch(result != 0 && aptIsActive(), [] {
            port::log("sound: the chip began anew\n");
            return setUpChip();
        });
        if (was && !gQueueToChip.on)
            port::log("sound: no answer from the chip, magic %04x, asked %u, done %u\n", gQueueToChip.magic(), gQueueToChip.asked(), gQueueToChip.done());
        LightLock_Unlock(&gChipLock);
        while (messages--) completePart();
    }
}

void startChip() {
    LightLock_Init(&gChipLock);
    if (R_FAILED(svcCreateEvent(&gAnswer, RESET_ONESHOT))) return;
    if (!setUpChip()) return port::log("sound: the processor mixes\n");
    if (!threadCreate(fetch, nullptr, 8 * 1024, 0x18, 0, true)) return;
    dspHook(&gBeforeSleep, beforeSleep);
    gQueueToChip.on = true;
    port::log("sound: the sound chip mixes\n");
}

// The channels of a group are written. False: the processor has to do this part.
bool chipGroup(u32 group) {
    if (!group && !mixer::beginList(gQueueToChip.list, gQueueToChip.kRoom, true)) return false;
    mixer::describe(group * 16, 16, osConvertVirtToPhys(os::aram(0)));
    if (group < 3) return true;
    const unsigned offset = nextPart++ * mixer::kPart;
    LightLock_Lock(&gChipLock);
    const bool due = gQueueToChip.post(mixer::endList(), gFrame.left + offset, gFrame.right + offset, nextPart >= gFrame.parts, gSleeping);
    LightLock_Unlock(&gChipLock);
    if (due) completePart();
    else svcSignalEvent(gAnswer);                // It may have to be sent again
    return true;
}

// For a part in a form it does not know: all that is on its way first.
void leaveChip() {
    port::log("sound: something the chip has not learned, the processor mixes\n");
    for (unsigned i = 0; i < 100; ++i) {
        LightLock_Lock(&gChipLock);
        const bool idle = gQueueToChip.idle();
        LightLock_Unlock(&gChipLock);
        if (idle) break;
        svcSleepThread(1000000);
    }
    LightLock_Lock(&gChipLock);
    gQueueToChip.on = false, chipFrame = false;
    LightLock_Unlock(&gChipLock);
}

void chip(void*) {
    const bool shared = mixer::oldSchedule() != mixer::OldSchedule::Local;
    while (true) {
        LightSemaphore_Acquire(&gAsked, 1);
        const Frame frame = gFrame;
        for (u32 part = 0; part < frame.parts; ++part) {
            if (!shared) mixer::beginPart();
            for (unsigned first = 0; first < 64; first += 16) {
                LightSemaphore_Acquire(&gGroups, 1);
                const unsigned start = shared ? mixer::startWork() : 0;
                if (!first && shared) mixer::beginPart();
                mixer::mix(first, 16);
                if (first==48) mixer::endPart(frame.left + part * mixer::kPart, frame.right + part * mixer::kPart);
                mixer::finishGroup(start,true);
            }
            completePart();
        }
    }
}

} // namespace

namespace os {
void recordSound(unsigned seconds) {
    if (gTape) return;
    const u32 size = seconds * 32029;
    gTape = static_cast<s16*>(std::malloc(size * 4));
    gTaped = 0;
    if (gTape) gTapeSize = size;
    else port::log("no memory for a recording of %u seconds\n", seconds);
}
void reportSound(const char* name) {
    if (!gQueueToChip.on) return;
    LightLock_Lock(&gChipLock);
    const unsigned most = gSleeping ? 0 : gQueueToChip.takeMost();
    const unsigned lost = gQueueToChip.lost, errors = gQueueToChip.errors;
    LightLock_Unlock(&gChipLock);
    // Its timer counts 134 million a second; a part lasts 2.44 ms.
    port::log("chip %s: longest part %.1f %% of its time, %u lost, %u errors\n", name, most * 64 / 327680.0 * 100, lost, errors);
}
bool soundRecorded() { return gTaped >= gTapeSize; }
bool saveSound(const char* name) {
    if (!gTape) return false;
    struct { char riff[4]; u32 size; char wave[8]; u32 formatSize; u16 kind, channels; u32 rate, bytes; u16 frame, bits; char data[4]; u32 dataSize; }
        head{{'R', 'I', 'F', 'F'}, 36 + gTaped * 4, {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '}, 16, 1, 2, 32029, 32029 * 4, 4, 16, {'d', 'a', 't', 'a'}, gTaped * 4};
    static_assert(sizeof head == 44);
    char file[64];
    std::snprintf(file, sizeof file, "%s.wav", name);
    const bool good = saveFile(file, &head, sizeof head, gTape, gTaped * 4);
    gTapeSize = 0;
    std::free(gTape);
    gTape = nullptr;
    return good;
}
} // namespace os

extern "C" {

void AIInit(u8*) {}
AIDCallback AIRegisterDMACallback(AIDCallback callback) {
    const BOOL on = OSDisableInterrupts();
    const AIDCallback before = gDone;
    gDone = callback;
    OSRestoreInterrupts(on);
    return before;
}
void AIInitDMA(uintptr_t from, u32 length) { gBlock = reinterpret_cast<const s16*>(from), gBlockBytes = length; }
void AIStartDMA(void) {
    gRunning = true;
    if (!gPlayer) {
        if (!os::old3ds()) gPlayer = threadCreate(play, nullptr, 16 * 1024, 0x18, 3, true);
        if (!gPlayer) gPlayer = threadCreate(play, nullptr, 16 * 1024, 0x1A, 0, true);
    }
}
void AIStopDMA(void) { gRunning = false; }
void AISetDSPSampleRate(u32 r) { gRate = r; }
u32 AIGetDSPSampleRate(void) { return gRate; }

// Music straight from the disc: the game has none.
void AIResetStreamSampleCount(void) {}
void AISetStreamPlayState(u32) {}
void AISetStreamSampleRate(u32) {}
void AISetStreamVolLeft(u8) {}
void AISetStreamVolRight(u8) {}

u32 DSPCheckMailFromDSP(void) { return gMail != 0; }
u32 DSPReadMailFromDSP(void) {
    const u32 mail = gMail;
    gMail = 0;
    return mail;
}

} // extern "C"

void DspBoot(DSPCallback onMail) {
    gOnMail = onMail;
    if (gChip || (os::old3ds() && mixer::oldSchedule() == mixer::OldSchedule::Local)) return;
    LightSemaphore_Init(&gAsked, 0, 4);
    LightSemaphore_Init(&gGroups, 0, 16);
    if (!os::old3ds()) gChip = threadCreate(chip, nullptr, 16 * 1024, 0x18, 3, true);
    if (!gChip) gChip = threadCreate(chip, nullptr, 16 * 1024, 0x18, os::old3ds() ? 1 : 2, true);
    if (!gChip) {
        mixer::setOldSchedule(mixer::OldSchedule::Local);
        port::log("sound: using synchronous mixing\n");
    } else if (mixer::oldSchedule() == mixer::OldSchedule::Adaptive) port::log("sound: mixer between command lists\n");
    else if (os::old3ds()) port::log("sound: mixer on core 1\n");
}
void DspFinishWork(u16) {}
void DSPReleaseHalt2(u32 group) {
    if (parallelFrame) {
        LightSemaphore_Release(&gGroups, 1);
        return;
    }
    // Local frame. Keep callback order and 80-sample boundaries.
    if (nextPart >= gFrame.parts || group >= 4) return;
    if (chipFrame) {
        const unsigned started = mixer::startWork();
        const bool good = chipGroup(group);
        mixer::finishGroup(started, false);
        if (good) return;
        leaveChip();
    }
    const unsigned started=mixer::startWork();
    if (!group) mixer::beginPart();
    mixer::mix(group * 16, 16);
    if (group == 3) {
        const unsigned offset = nextPart++ * mixer::kPart;
        mixer::endPart(gFrame.left + offset, gFrame.right + offset);
    }
    mixer::finishGroup(started,false);
    if (group == 3) {
        completePart();
    }
}
void DSPReleaseHalt() {}
void DsetupTable(u32 channelCount, u32 channels, u32 resampler, u32 adpcm, u32 effects) {
    mixer::tables(channelCount, reinterpret_cast<void*>(channels), reinterpret_cast<const s16*>(resampler), reinterpret_cast<const s16*>(adpcm), reinterpret_cast<void*>(effects));
}
void DsetDolbyDelay(u32, u16) {}
void DsetMixerLevel(f32 level) { mixer::level(level); }
void DsyncFrame2(u32 parts, u32 left, u32 right) {
    gFrame = {parts, reinterpret_cast<s16*>(left), reinterpret_cast<s16*>(right)};
    // JAS submits a new frame only after the preceding final mail. The
    // rendering hint can affect scheduling, never ownership of a buffer.
    chipFrame = gQueueToChip.on;
    parallelFrame = !chipFrame && gChip && !(mixer::oldSchedule() == mixer::OldSchedule::Adaptive && render::buildingCommands());
    if (!parallelFrame) nextPart = 0;
    else LightSemaphore_Release(&gAsked, 1);
}
