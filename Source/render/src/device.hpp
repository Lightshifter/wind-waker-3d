// The GPU as a machine: memory it can read, jobs for it, and the pictures' way to the upper screen.
#ifndef WW_RENDER_DEVICE_HPP
#define WW_RENDER_DEVICE_HPP

#include "words.hpp"

namespace render::device {

// A pair of buffers to draw into, in the GPU's own memory. The rows of the colour buffer are 256 pixels wide so
// that the texture units can read it too.
struct Target {
    u32 color{}, depth{};            // Physical addresses
    u16 width{}, height{};           // In memory
    u32 format{2};                   // Of the colours, as the GPU's register has it: 2 is RGBA8
};
constexpr unsigned kScreenWidth = 400, kScreenHeight = 240;

bool start(void (*report)(const char* line));
void stop();
bool stereoAvailable();

// Where a pixel of the screen lies in the depth buffer, or in the same columns read from it. The screen lies on its
// side: its columns are the buffer's rows, which hold tiles of 8 x 8 pixels.
constexpr unsigned depthWord(unsigned x, unsigned y) {
    const unsigned column = kScreenHeight - 1 - y;
    unsigned inTile = 0;
    for (unsigned b = 0; b < 3; ++b) inTile |= (column >> b & 1) << 2 * b | (x >> b & 1) << (2 * b + 1);
    return (x / 8 * 32 + column / 8) * 64 + inTile;
}

const Target& screen();
const Target& silhouettes();         // The small images for shadows, RGBA4; there is no depth
void* silhouettePlace();
// The upper screen lies on its side in memory. The mist uses a whole
// power-of-two texture so bilinear sampling clamps at all four edges.
constexpr unsigned kMistX = 6, kMistY = 7;
const Target& mist();
// For what shines in the HD mode: the picture at half its size, and two images half as wide and high again. Each shows
// the whole picture in a whole texture. Only a New 3DS has them.
constexpr unsigned kGlows = 4;
const Target& glow(unsigned n);
void* glowPlace(unsigned n);
// How far the sun reaches, 24 bits of depth and 8 of light for each pixel. Only a New 3DS has it.
constexpr unsigned kSunSize = 512;
const Target& sun();
void* sunPlace();
const Target& copyTarget(unsigned copy); // To draw a copy of the picture into; its height is that of the texture
void* picturePlace(bool depth);      // The screen's own buffers, as textures: 256 x 512 of which 400 rows are there
void* mistPlace();
u32 physical(const void* p);         // Of linear memory or the GPU's own
void* linear(std::size_t size, std::size_t align);
void releaseLinear(void* p);
void flush(const void* p, std::size_t size); // What the CPU wrote, for the GPU

// Where the copies of the picture lie, in the GPU's own memory: 128 x 256 pixels of three bytes (half the size),
// 256 x 512 of three, 256 x 512 of the depth buffer's four.
void* copyPlace(unsigned copy);
constexpr unsigned kDepthCopy = 2, kCopies = 3, kRead = 3, kReadDepth = 4, kNoCopy = 5;

// Runs a picture's lists, which empty the screen's buffers first, and shows the result. After a list the picture so far may be
// copied. Pictures appear in the order of their numbers, one screen refresh each.
struct Part {
    const u32* words;
    std::size_t count;
    unsigned copy;                   // Taken after it; kNoCopy: none
    void* to;                        // For kRead and kReadDepth
    u16 first, columns;              // For kReadDepth: the columns of the screen, both in steps of eight
    const u32* audit{};              // Untouched CPU copy for a diagnostic run
    unsigned second{kNoCopy};        // Adjacent colour and depth snapshots of the same pixels
    bool pairWith(unsigned next) {
        if (second != kNoCopy || copy >= kCopies || next >= kCopies ||
            (copy == kDepthCopy) == (next == kDepthCopy)) return false;
        second = next;
        return true;
    }
};
constexpr unsigned kMostParts = 6;
struct Load { const void* from; u32 to, bytes; }; // To a physical address in the GPU's own memory, before the first list
constexpr unsigned kMostLoads = 12;
enum class EyeTransfer : u8 { Single = 0, Left = 1, Right = 2 };
void submit(unsigned picture, const Load* loads, unsigned loadCount, const Part* parts, unsigned count, unsigned firstQuestion = 0, unsigned questions = 0, float buildMs = 0, EyeTransfer eye = EyeTransfer::Single);

// The same, with every drawing of the lists as a list of its own, one after the other. Returns when the picture is on its
// way; writes how many microseconds each drawing took, what an empty list takes left out. For render::costs().
bool submitSlowly(unsigned picture, const Load* loads, unsigned loadCount, const Part* parts, unsigned count, float* microseconds, unsigned most);

// Pixels of the depth buffer that are read when the picture of a submit() is finished. Only the last 256 are known.
unsigned ask(unsigned x, unsigned y); // Of the screen
bool answer(unsigned question, u32& depth);
unsigned listsDone();                // Pictures whose list the GPU has finished
enum class Waiter : u8 { Game, Builder, Count }; // Each thread that waits has an event of its own
void waitList(unsigned picture, Waiter who); // Until listsDone() > picture. Reports it and returns if the GPU stops
bool stalled();
// The next `pictures` pictures give their lists away, for Tools/checks/read_list.py. When the GPU stops, the lists of its
// picture up to the one it stopped in are given away as well.
using ListSink = void (*)(unsigned picture, unsigned part, const u32* words, std::size_t count);
void keepLists(ListSink sink, unsigned pictures);

struct PictureTime {
    float build{}, clear{}, list{}, copies{}, transfer{};
    float gpu() const { return clear + list + copies + transfer; }
};
struct Times {
    PictureTime displayed{};
    PictureTime slowest{};
    unsigned shown{}, late{}, interrupts[6]{};
    std::uint64_t refreshTick{};
    unsigned timed{};
    float peakBuild{}, peakGpu{};
};
// Snapshot and optional peak counter reset share the same LCD refresh boundary.
Times times(bool startInterval = false);

unsigned refreshes();                // Of the upper screen since the start
void waitRefresh(unsigned count);    // For one thread, the game's

// The picture on the screen, as 400 x 240 rows of blue, green, red from the lowest row up (a BMP's body).
bool capture(std::uint8_t* rows, unsigned* shown = nullptr);

} // namespace render::device

#endif // WW_RENDER_DEVICE_HPP
