// The port's renderer: what the game's drawing code calls.
//
// The game runs 30 steps a second. While it draws a step, every call here notes one thing in the step's record;
// nothing goes to the GPU yet. When the step is handed over, a second CPU core turns the record into PICA commands
// for two pictures: the moment halfway between this step and the one before, and this step itself. The screen shows
// 60 different pictures a second while the game's own rules keep their speed.
//
// Space: a pose brings vertices to the world, now and one step ago; the renderer brings the world in front of the eye
// ("in front of the eye" is the game's view space: x right, y up, looking along -z).
//
// Memory: whatever a call gets a pointer to must stay as it is until the step has been drawn. keep() gives memory
// that does; the game's files do too.
#ifndef WW_RENDER_RENDER_HPP
#define WW_RENDER_RENDER_HPP

#include "render/native_format.h"
#include "render/parameters.hpp"

#include <cstddef>
#include <cstdint>

namespace render {

struct Matrix { float m[3][4]; };    // Rows, the fourth column is the place: the same memory as the game's Mtx

struct Light {
    float place[3];                  // In the world
    float color[4];                  // 1 is full; alpha counts only for a lit alpha
};

// Beside its depth every pixel of the picture has eight marks (the GPU's stencil), all clear when a picture starts.
// They tell what lies inside a volume of light or shadow: its far side marks the places it passes behind, its near
// side is drawn where they are marked. Whoever sets marks clears them again.
enum class Marks : std::uint8_t {
    None,                            // Neither looked at nor changed
    Count,                           // One more where the shape passes its depth test: the eight marks are a number
    Uncount,                         // Drawn only where that number is not 0; one less there, hidden or not
    Set,                             // Sets the mark Surface::mark where the shape passes its depth test
    Unset,                           // Clears the mark where the shape passes its depth test
    Clear,                           // Drawn only where that mark is set; clears it there, hidden or not
    Where,                           // Drawn only where any mark is set; they stay
    Number,                          // The eight marks become the number Surface::mark where the shape passes its depth
};                                   // test (readMarks)

// What a surface looks like: a look from a file with the colours, images and matrices of the moment.
struct Surface {
    const native::Look* look;
    const native::Image* image[3];   // Of the look's three units; ignored where the unit is the fog ramp or empty
    const Matrix* texture[3];        // Of the look's three coordinates; null: as they are
    const Light* light[2];           // Null: not there
    native::Registers colors;
    native::PixelState pixel;
    float fogStart, fogEnd;          // Distance from the eye; equal: no fog
    std::uint16_t channel[2];        // native::ChannelBit of the colour and of the alpha
    std::uint8_t worldTextures;      // Bit n: a coordinate n made from places or normals starts from the world, not
                                     // from in front of the eye
    bool fogRound;                   // The distance grows towards the sides of the picture, as the game has it
    Marks marks;
    std::uint8_t mark;               // 0 to 7
    bool overMask;                   // The picture's alpha holds a mask that is still needed: the HD mode does not note
                                     // the light there
    bool sunlit;                     // Of a look with unit 0 alone: where the sun's image has a shadow the alpha is 0
};
static_assert(sizeof(Matrix) == 48);

// Where vertices are: one matrix for each number a mesh uses.
struct Pose {
    const Matrix* now;
    const Matrix* before;            // One step ago; null: it was not there, or it jumped
    const std::uint8_t* even;        // For each: 1 where it only turns, moves and sizes evenly, so that it serves
                                     // for normals too. Null: all do
    std::uint16_t count;             // Matrices
    bool eye;                        // The matrices lead in front of the eye of this step, not to the world
    bool bent;                       // Coordinates made from places and normals follow each vertex's own matrix, not
                                     // the one of the material's joint: models the original bent on its CPU

    mutable std::uint32_t stamp;     // The renderer's own; 0 at the start
    mutable std::uint32_t made;
    bool still = false;              // Scenery that never moves: the sun's picture keeps it
    const void* const* shadowNormals = nullptr; // Static room meshes without authored normals
};

// A vertex for shapes made by hand. The flags are native::ShapeFlag's, the order of the parts is the format's.
struct Vertex {
    static constexpr std::uint16_t kFlags = native::ShapeTexture0 | native::ShapeTexture0Float | native::ShapeColor;
    float x, y, z;
    float s, t;
    std::uint8_t color[4];
};
struct PlainVertex {
    static constexpr std::uint16_t kFlags = native::ShapeColor;
    float x, y, z;
    std::uint8_t color[4];
};

// The same for things whose every vertex goes its own way, like particles and rain: the picture between two steps
// shows them in the middle of it.
struct Movement { std::int16_t x, y, z, zero; };
constexpr float kMostMovement = 1000; // Units in a step; what goes further just is where it is
inline Movement movement(float x, float y, float z) {
    // The limits are looked at as whole numbers: comparing six floats takes the ARM11 longer than everything else here.
    // What is too big for an int32 becomes the largest one.
    constexpr float one = float(native::kMovementOne);
    constexpr unsigned most = unsigned(kMostMovement) * native::kMovementOne - 1;
#if defined(__arm__)
    const auto whole = [](float value) { int result; __asm__("vcvt.s32.f32 %1, %1\n\tvmov %0, %1" : "=r"(result), "+t"(value)); return result; };
#else
    const auto whole = [](float value) { return value < 1e6f && value > -1e6f ? int(value) : 1000000; };
#endif
    const int a = whole(x * one), b = whole(y * one), c = whole(z * one);
    if (unsigned(a) + most > 2 * most || unsigned(b) + most > 2 * most || unsigned(c) + most > 2 * most) return {0, 0, 0, 0};
    return {std::int16_t(a), std::int16_t(b), std::int16_t(c), 0};
}
struct MovingVertex {
    static constexpr std::uint16_t kFlags = native::ShapeMovement | native::ShapeTexture0 | native::ShapeTexture0Float | native::ShapeColor;
    float x, y, z;
    Movement way;                    // From where it was a step ago to here
    float s, t;
    std::uint8_t color[4];
};
struct MovingVertex2 {
    static constexpr std::uint16_t kFlags = MovingVertex::kFlags | native::ShapeTexture1 | native::ShapeTexture1Float;
    float x, y, z;
    Movement way;
    float s, t;
    float s1, t1;                    // native::Generator::Texture1
    std::uint8_t color[4];
};
static_assert(sizeof(Vertex) == 24 && sizeof(PlainVertex) == 16 && sizeof(MovingVertex) == 32 && sizeof(MovingVertex2) == 40);

enum class Primitive : std::uint8_t { Triangles, Strip, Fan, Quads };

// ---- Life ----

// GPU memory, vertex program, second core. The GSP service must be open. `report` gets a line when something is wrong.
bool start(void (*report)(const char* line) = nullptr);
// The GPU's lists of the next pictures, and those of a picture the GPU stops in, for Tools/checks/read_list.py.
void keepLists(void (*sink)(unsigned picture, unsigned part, const std::uint32_t* words, std::size_t count), unsigned pictures);
// What each drawing of the next pictures costs the GPU: every one runs alone, as a list of its own, and gets a line. For
// tests: such a picture takes a few hundred milliseconds.
void costs(void (*line)(const char* line), unsigned pictures);
void stop();
bool stopped();                      // The GPU does not answer any more
// The game starts to draw a step, which stays on the screen for one picture or two; the first of two is the moment
// halfway to it. Waits while the GPU still needs the step's memory.
void beginStep(unsigned pictures = 2);
void endStep();                      // Hands the step over
void finish();                       // Returns when everything handed over is on its way to the screen and the GPU
                                     // reads no memory of the game any more

// Files of the game lie in its memory unchanged. The renderer keeps copies of their images and meshes in the GPU's own
// memory, so it has to know where a file was read to, and which memory goes to somebody else.
void fileLoaded(const void* at, std::size_t size);  // Read completely, and written back from the CPU's cache
void fileChanged(const void* at, std::size_t size); // Written to where it lies: a copy of it has to be made again
void memoryTaken(const void* at, std::size_t size); // Whatever file lay there is gone
void useVideoMemory(bool images, bool meshes); // Test each independently
void blendLevels(bool on);           // For comparisons: mixes two levels of every image that has some; off from the start

unsigned refreshes();                // Of the upper screen since the start, 59.83 a second
void waitRefresh(unsigned count);    // Returns when refreshes() has reached it

// ---- The step's own memory: valid until the step has been drawn ----

struct Pose;
struct Current { unsigned step; float origin[3], eyePlace[3]; const Pose* world; }; // Asked for thousands of times a step
extern Current current;
inline unsigned step() { return current.step; } // The number of the step being drawn
void* keepBytes(std::size_t size);   // Null when the step is full (counted, shown on the lower screen)
template <class T> T* keep(std::size_t count = 1) { return static_cast<T*>(keepBytes(count * sizeof(T))); }
void* vertexBytes(std::size_t size); // Read by the GPU
template <class T> T* vertices(std::size_t count) { return static_cast<T*>(vertexBytes(count * sizeof(T))); }
// An image that the CPU makes in this step: its record, and room for the pixels of one level behind pixelsOf(). They
// lie in the order of native::texelIndex(). Null when the step is full.
native::Image* keepImage(native::PixelFormat format, unsigned widthLog2, unsigned heightLog2);
inline void* pixelsOf(native::Image* image) { return reinterpret_cast<std::uint8_t*>(image) + image->data; }

// ---- What is drawn, in this order ----

// The eye. Each use of a camera in a step has a slot of its own: the renderer keeps what it was a step ago.
enum class Slot : std::uint8_t {
    Scene,
    Wind,                            // The lines of the wind: their view does not follow the camera's shaking
    Shadows,                         // The outlines, seen from the light
    Fade,                            // The still picture that turns away
    Particles,                       // In front of the menus
    Preview,                         // Things shown in menus
    Extra,
    Count
};
void camera(Slot slot, const Matrix& view, const float projection[4][4]);
void flat(const float projection[4][4]); // For drawings on the screen's plane: no eye, no movement in between

// Part of the screen in its own pixels, 400 x 240 from the upper left corner. An empty scissor lets nothing through.
void viewport(float x, float y, float width, float height);
void scissor(int x, int y, int width, int height);

void mesh(const Surface* surface, const Pose* pose, const native::Model& model, unsigned shape);

// Shapes made by hand: vertices in the world, in front of the eye, or anywhere with a pose of their own.
// Far out at sea a place in the world has more digits than the GPU's numbers (16 bits; at 100,000 units they move in
// steps of 1). So the vertices of world() count from origin(), a point near the eye that camera() chooses; after flat()
// it is 0. A pose from world() goes with the camera it was asked for.
inline const Pose* world() { return current.world; }
inline const float (&origin())[3] { return current.origin; }
inline const float (&eyePlace())[3] { return current.eyePlace; } // Of the last camera(), in the world
const Pose* eye();
void batch(const Surface* surface, const Pose* pose, Primitive primitive, std::uint16_t flags, unsigned stride, const void* vertices, unsigned count);
template <class V> void batch(const Surface* surface, const Pose* pose, Primitive primitive, const V* vertices, unsigned count) {
    batch(surface, pose, primitive, V::kFlags, sizeof(V), vertices, count);
}
// Triangles that share their vertices, `count` indices: for cloth, whose points the game moves.
void batch(const Surface* surface, const Pose* pose, std::uint16_t flags, unsigned stride, const void* vertices, const std::uint16_t* indices, unsigned count, bool hardwareClip = false);
template <class V> void batch(const Surface* surface, const Pose* pose, const V* vertices, const std::uint16_t* indices, unsigned count, bool hardwareClip = false) {
    batch(surface, pose, V::kFlags, sizeof(V), vertices, indices, count, hardwareClip);
}

// A small shape once for each matrix of the pose, up to twenty in one draw: grass, flowers, trees. The model's one shape
// holds that many copies one after the other, each with a matrix of its own (made by the converter).
void copies(const Surface* surface, const Pose* pose, const native::Model& model);

// Keeps a surface made by hand until the step has been drawn. It is the last one again when nothing differs, so that
// what looks alike goes out together.
const Surface* keepSurface(const Surface& surface);
// Room for quads that are drawn next, four vertices each, corner after corner around them. Quads of one surface, pose
// and kind of vertex that follow each other go out as one draw. Never null: what has no room is written where nothing
// reads it.
constexpr unsigned kMostQuads = 128, kMostStride = 40;
void* quads(const Surface* surface, const Pose* pose, std::uint16_t flags, unsigned stride, unsigned count);
template <class V = Vertex> V* quads(const Surface* surface, const Pose* pose, unsigned count = 1) {
    static_assert(sizeof(V) <= kMostStride);
    return static_cast<V*>(quads(surface, pose, V::kFlags, sizeof(V), count));
}

// Room for `count` vertices that are joined by the triangles of `pattern`, whose numbers start from 0. Shapes of one
// surface, pose and kind of vertex that follow each other go out as one draw. `indices` is even.
constexpr unsigned kMostShared = 81, kMostPattern = 6 * 64;
void* shared(const Surface* surface, const Pose* pose, std::uint16_t flags, unsigned stride, unsigned count, const std::uint16_t* pattern, unsigned indices);
template <class V> V* shared(const Surface* surface, const Pose* pose, unsigned count, const std::uint16_t* pattern, unsigned indices) {
    static_assert(sizeof(V) <= kMostStride);
    return static_cast<V*>(shared(surface, pose, V::kFlags, sizeof(V), count, pattern, indices));
}

// Whether a ball of vertices of world() lies outside both pictures of this step under the last camera() or flat():
// beyond one side of the picture now, and beyond one side of the halfway picture where it was half of `way` ago. With
// `mayStay` some of its vertices may have no movement (see kMostMovement). What it is true for need not be drawn.
bool unseen(const float (&place)[3], const float (&way)[3], float radius, bool mayStay);

// What has been drawn so far, as an image: hot air, the blur of far things, the still picture behind a menu. Images
// with native::ImageFrame show it. A copy stays until the next one of its kind, through the steps that follow too.
// Its coordinates 0 to 1 cover the given part of the screen. It is only made when something drawn after it in the same
// step shows it, or when `keep` says that a later step will.
enum class Copy : std::uint8_t {
    Soft,                            // Half as wide and high, each pixel the mean of four
    Sharp,
    Depth,                           // Red to alpha: the stencil, then depth from its highest byte to its lowest
    Count
};
void copyPicture(Copy copy, float x, float y, float width, float height, bool keep = false);
constexpr unsigned kMostCopies = 4;  // In a step

// The outlines of things that cast a shadow: eight small images for a step. What is drawn after silhouette(n) goes into
// the n-th, which starts empty, with a camera of its own; viewport and scissor count from the image's corner. There is
// no depth: what is drawn has to be of one colour. picture() leads back to the picture, whose viewport and scissor are
// as they were; the camera has to be given again. Both pictures of a step show the outlines of the step itself.
constexpr unsigned kSilhouettes = 8, kSilhouetteSize = 128;
void silhouette(unsigned number);
void picture();
// All of them in one image, and where one of them lies in it: s and t from 0 to 1 from its upper left corner.
const native::Image* silhouettes();
struct Place { float s, t; };
constexpr Place inSilhouette(unsigned number, float s, float t) {
    constexpr float size = float(kSilhouetteSize);
    return {(float(number & 1) + s) * size / 256, (float(number >> 1) + 1 - t) * size / 512};
}

// How far away the picture is at a place of the screen once the step has been drawn: 0 at the eye, 0xFFFFFF far away.
// The answer takes two or three steps. At most kMostDepths questions a step; an old number has no answer any more.
constexpr unsigned kMostDepths = 64;
unsigned askDepth(float x, float y);
bool depthAnswer(unsigned question, std::uint32_t& depth);

// Writes the picture so far of the step itself to `pixels`: 400 columns from the left, in each 240 pixels RGB565 from the
// lowest up. In linear memory; it is there when drawn(step()) of this step has become true.
void readPicture(std::uint16_t* pixels);
// The same for the marks of some columns; both numbers in steps of eight.
constexpr unsigned kMarksColumn = 256; // Words
void readMarks(std::uint32_t* pixels, unsigned firstColumn, unsigned columns);
std::uint8_t markAt(const std::uint32_t* pixels, unsigned column, unsigned y); // Counted from the first column
bool drawn(unsigned step);
// For whoever gives memory back that pictures may show: the last step that can know of something given back now, and
// a wait until a step has been drawn, on any thread. False: that step has not been handed over yet.
unsigned lastUse();
bool waitDrawn(unsigned step);

void clearColor(std::uint32_t rgba); // Of the pictures of this step

// ---- The HD mode: light beyond white, and what shines spreads (New 3DS) ----

// The sun of the Wii U version is up to three times as strong as a colour can say. What a material takes from its light
// colour K0 instead of its shadow colour C0 is therefore noted in the picture's alpha, and brighten() multiplies the
// picture by 1 + alpha. Asked for per step, any time before endStep().
struct Hd {
    float gain;                      // How much brighter than its colour the full light is: 0 to 1
    float threshold, glow;           // What is brighter than this spreads, and how strongly
    float tint[3];                   // The spread light's colour, 0 to 1
    float edge;                      // Light that persons and things catch along their edges, on top of their image
    float round[3];                  // Their shadow colour is that of an upright surface. Up it goes to 1 + this of it
                                     // and down to 1 - this, as amounts of light
    // The sun's shadows: everything solid as the sun sees it, `reach` to each side of `center`, and what of that
    // hides the sun from a pixel leaves it the shadow colour. `way`: where the light goes, of length 1. Reach 0: none.
    float way[3], center[3], reach;
    float shade[3];                  // The light that is left there, 0 to 1
    unsigned scenery;                // Another number: what never moves is not the same any more
    float corners;                   // Ambient occlusion: how dark a corner can get, 0 to 1
    bool slowFog;                    // Fog grows slowly at first: what was a share f is f to the power of 1.5
    // Lamps and fires light what stands around them, the less the further away; `reach`: nothing is left there.
    struct Lamp { float place[3], reach; unsigned char light[4]; };
    static constexpr unsigned kLamps = 6;
    Lamp lamp[kLamps];
    unsigned lamps;
    // Around this place persons and things get a finer image of the sun of their own, with themselves in it: a head
    // darkens its shoulders. It lies where the last two silhouettes would. `close`: to each side; 0: none.
    float person[3], close;
};
constexpr unsigned kSunnySilhouettes = kSilhouettes - 2; // So many are free while the HD mode shows the sun's shadows
extern Surface gHdLooks[32];
extern native::Look gHdLook[32];
extern unsigned gHdKind[32], gHdCount;
extern float gHdGain;
struct HdMesh { const native::Model* model; unsigned shape, blend, alpha, flags, depth, noted, triangles; bool actor, still; unsigned unit; };
extern HdMesh gHdMesh[256];
extern unsigned gHdMeshes, gHdEdge[8], gHdSun[8];
const char* hdMaterial(const native::Model& m, unsigned shape);
extern unsigned gHdTry;              // TEMPORARY, for measuring
bool hdReady();                      // The GPU's memory for it is there
void hd(const Hd& mode);
void actors(bool on);                // What follows is no scenery
void brighten(bool glow);            // The picture so far; the alpha is 0 after it

// The picture on the upper screen: 400 x 240 pixels of blue, green, red, the lowest row first (the body of a BMP file).
constexpr std::size_t kCaptureBytes = 400 * 240 * 3;
bool capture(std::uint8_t* pixels);

// ---- Numbers for the lower screen ----

struct Numbers {
    unsigned timedPictures;          // Completed work paired with an actual refresh since numbers(true)
    float peakBuildMs, peakGpuMs;    // Across those pictures, including interpolated ones
    float peakClearMs, peakListMs, peakCopyMs, peakTransferMs; // Together, the single slowest picture
    float buildMs, gpuMs;            // For one picture: second core, GPU
    float transferMs, clearMs;       // Parts of gpuMs
    unsigned draws, triangles, culledTriangles, words, recordBytes, vertexBytes;
    unsigned pictures, late;         // Pictures shown; screen refreshes that had to repeat one
    std::uint64_t refreshTick;        // System tick of the same refresh as the counters
    unsigned lost;                   // Things not drawn because a step's memory was full
    unsigned crooked;                // Images left out because the GPU cannot read them where they lie
    unsigned interrupts[6];          // Of the GPU since the start: two fills, two screens, copy, list
    unsigned images, meshes, imageBytes, meshBytes, freeBytes; // Copies in the GPU's own memory, and what is left of it
};
Numbers numbers(bool startInterval = false);

} // namespace render

#endif // WW_RENDER_RENDER_HPP
