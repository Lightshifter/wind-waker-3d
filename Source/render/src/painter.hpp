// Turns what the game drew in a step into the PICA's commands for one picture.
#ifndef WW_RENDER_PAINTER_HPP
#define WW_RENDER_PAINTER_HPP

#include "device.hpp"
#include "frustum.hpp"
#include "record.hpp"
#include "video.hpp"

#include <vector>

namespace render {

// What every picture needs and no step brings.
struct Fixed {
    std::vector<u32> program;        // Words that load the vertex programs
    u32 entry[2]{};                  // Where each starts: scene.v.pica, hand.v.pica
    const native::Image* copies[device::kCopies]{}; // Of the picture itself (render::Copy)
    const native::Image* silhouettes{};
    const native::Image* mist{};
    const native::Image* picture[device::kCopies]{}; // The buffers drawn into, each as the copy of that kind reads it
    const native::Image *wide{}, *glow[device::kGlows]{}; // For the HD mode; null on an Old 3DS
    const native::Image* sun{};      // Null: no shadows of the sun
    const Vertex* screenQuad{};
    const native::Image* fogRamp{};  // Alpha rises evenly from 0 to 1 along s
    const native::Image* slowRamp{}; // to the power of 1.5
    const native::Image* lamp{};     // Alpha falls from the middle to all sides
    const native::Image* white{};
    const u16* quads{};              // Corners 0 1 2 0 2 3, 4 5 6 4 6 7, ... for kQuads quads
};
constexpr unsigned kQuads = 4096;

unsigned crookedImages();            // How often an image was left out because of its address

struct Count {
    unsigned draws{}, triangles{}, culled{}, words{};
    bool overflow{};
    unsigned parts{};                // The picture's lists
    device::Part part[device::kMostParts]{};
};

class Painter {
public:
    explicit Painter(const Fixed& fixed) : fixed_(fixed), made_(kMade), state_(kMade) {}
    // `halfway`: the moment between the last step and this one, instead of this one. `first`: the step's first picture.
    Count paint(const Record& record, bool halfway, bool first, Words& out);
    // Both pictures of a step from one walk over its entries: the lists differ in little more than matrices. A mesh is in
    // both if either picture shows it.
    void paintBoth(const Record& record, Words& halfway, Words& now, Count (&counts)[2]);
    // Left and right eye pictures of a stereoscopic 3D frame from one walk over the step's entries.
    void paintStereo(const Record& record, float stereo, Words& left, Words& right, Count (&counts)[2]);
    static constexpr unsigned kNotes = 2048;
    VideoMemory& video() { return video_; }
#ifdef WW_CHECK_PAIRS
    // Again: the images and meshes stay where they are. Everything: nothing is left out for being outside, either.
    enum class Check : u8 { None, Again, Everything } check{};
#endif
    const Entry** notes{};           // For render::costs(): the entry that each drawing comes from

private:
    static constexpr unsigned kMade = 2048; // Matrices kept in front of an eye; more are made again for each use
    struct Scenery;
    struct Front { Matrix m[2]; };   // In each of the two moments; if they are the same, only the first is there
    enum State : u8 { Made = 1, Odd = 2, Differs = 4 }; // Odd: no good for normals

    void walk(const Record& record);
    void start();
    void forget();
    // The second list gets what was written to the first since the last time. Before and after words of its own.
    void sync() {
        if (!other_) return;
        other_->copy(w_->data() + synced_, w_->size() - synced_);
        synced_ = w_->size();
    }
    void synced() { synced_ = w_->size(); }
    void target(const device::Target& t);
    void eye(const Eye& e);
    void window(float x, float y, float width, float height);
    void clip(const ScissorEntry& e);
    const Entry* silhouette(const SilhouetteEntry& e);
    const Entry* copy(const CopyEntry& e, bool consecutive);
    void empty(u32 rgba);
    bool drawCopy(unsigned copy);
    void surface(const Surface& s, const float* step, bool byHand); // step: of coordinates 0 and 1
    void coordinatesByHand(const Surface& s, const float* step);
    void fog(const Surface& s, float* row, unsigned moment) const;
    const native::Image& imageOf(const Surface& s, unsigned unit, bool ramp) const;
    void endList(unsigned copy);
    void endOne(unsigned which, unsigned copy, const ReadEntry* read = nullptr);
    void measured(const Surface& s, const Pose& pose, unsigned joint, const float* origin);
    void switches(bool uneven);
    void motion(bool own);           // Whether the vertices have movements of their own
    void image(unsigned unit, const native::Image& image, unsigned kind); // 0 flat, 2 shadows, 3 divided
    void vertices(u32 at, u32 flags, unsigned stride, const void* normals = nullptr);
    struct MeshPlace { u32 vertices, indices; };
    MeshPlace placeOf(const native::Shape& s, const u8* base);
    void constants(u32 slots);
    void pixels(const Surface& s);
    Matrix inWorld(const Pose& pose, unsigned number, unsigned moment) const;
    const Front* inFront(const Pose& pose, unsigned number, Front& spare, u8& state); // Adds to the state
    void palette(const Front* const* m, unsigned count, bool differs);
    void indexed(u32 at, u32 count, bool strip);
    void arrays(unsigned primitive, u32 count);
    void mesh(const MeshEntry& e);
    void copies(const MeshEntry& e);
    void batch(const BatchEntry& e);
    void mist(const BatchEntry& e);
    void mistQuad(const Surface& s);
    void into(const device::Target& t, const Surface& s); // The whole of it, with its own small coordinates
    void brighten(const BrightenEntry& e);
    // A look as the HD mode draws it, and which image and matrix of the surface each unit takes.
    struct Noted {
        native::Look look;
        u8 from[3], at, dim;
        u8 dark, mix;                // The first of the three values that are its shadow colour; the stage that mixes it in
        bool inVertex, sun, holes, share;
    };
    bool noteLight(const Surface& s, Noted& n) const;
    static bool lightInside(Noted& n, unsigned at, int first);
    bool roundLight(Noted& n) const;
    bool edgeLight(Noted& n) const;
    void sunlight(const Record& record);
    void cast(const Record& record, Scenery* still); // Into this image what never moves; null: what does
    static bool settle(Scenery& kept, const Hd& hd, float reach, float size, float turned);
    void closeSun(const Record& record);
    bool isClose(const MeshEntry& e) const; // Wholly in that image
    void sunFrom(bool afar);         // Which image of the sun the mesh reads from now on
    bool isAfar(const Matrix& m, const float* center, const float* extent) const;
    void sunWindow(const device::Target& t, const u32 (&from)[2], const u32 (&to)[2]);
    void caster(const Surface& s, const float* step);
    void lamps(const MeshEntry& e);
    void lampLight(const Surface& s, const float* step);
    bool dark(const Matrix& m, const float* center, const float* extent) const;
    void sendProjection();
    void uniforms(unsigned first, unsigned count, const float (*values)[4], const float (*others)[4] = nullptr);
    bool outside(const float (&planes)[6][4], const float* center, const float* extent) const;
    void set(unsigned r, u32 value, u32& kept, unsigned mask = 15) {
        if (kept == value) return;
        kept = value;
        w_->one(r, value, mask);
    }

    const Fixed& fixed_;
    VideoMemory video_;
    Words *w_{}, *other_{};          // The other list: of the step itself, while w_ is of the moment before it
    std::size_t synced_{};
    Count count_{}, otherCount_{};
    bool halfway_{}, first_{};
    float stereo_{};

    // The eye of the entries that follow, in each list's moment.
    struct Moment {
        float projection[4][4]{};    // Upright, for the test of what is outside
        Frustum frustum;
        Matrix view{};               // From the world to in front of the eye, in this picture
        Matrix back{};               // The other way
        Matrix half{};               // From in front of the eye at the step to in front of it in this picture
        bool moving{};               // This picture lies between two steps
        float vertexPart{};          // Of the movement of vertices that have their own
    } moment_[2];
    void moment(Moment& m, const Eye& e, bool halfway);
    unsigned moments_{1};            // 2: what the eye shows differs between the lists
    float window_[4]{};              // Left, top, width, height
    // Where the small image being drawn into starts, from the lowest row of its target; below 0: the picture itself.
    int cellX_{-1}, cellY_{};
    float pictureWindow_[4]{};       // The picture's window and scissor, for when it goes on
    ScissorEntry scissor_{}, pictureScissor_{};
    // What part of the screen the coordinates 0 to 1 of a copy of the picture cover: u = u0 + u1 t, v = v0 + v1 s (the
    // copy lies on its side); and the last places in it that hold a picture. Copies outlive the picture they show.
    struct Cover { float u0, u1, v0, v1, uEnd, vEnd, width, height; };
    Cover covers_[device::kCopies]{};
    u32 *listStart_{}, *otherStart_{};

    // Matrices of poses in front of this eye, made when they are first used.
    std::vector<Front> made_;
    std::vector<u8> state_;          // Of each; 0: not made
    u32 stamp_{};                    // Counts eyes; a pose that has it has its place in made_
    u32 used_{};

    // The surface that the registers hold, and what is left to do for each mesh with it.
    Hd hd_{};
    const Surface* last_{};
    float lastStep_[2]{};
    bool plain_{};                   // hand.v.pica draws it
    bool picked_{};                  // The vertex colour's alpha notes the light (HD mode)
    u32 switches_{};                 // Of the vertex program
    bool actor_{};                   // No scenery: only that throws shadows on it
    float near_[2][2]{};             // The part of the sun's image, -1 to 1, where the shadows of plants are looked for
    bool casting_{};                 // The sun's picture is being drawn
    bool bothSides_{};               // of a room: from behind, too
    const Hd::Lamp* lamp_{};         // Its light is laid over a mesh that was just drawn
    bool lampUnits_{};
    float lampPlace_[2][3]{};        // In front of the eye, in each moment
    Matrix sunPlace_{};              // From the world to its image, 0 to 1 in all three
    Matrix sunFront_[2]{};           // From in front of the eye
    // The scenery that never moves, as the sun sees it. It is drawn once and stays until the sun or the eye has gone
    // some way; every step begins with it and adds what moves.
    struct Scenery {
        u32 at;                      // In the GPU's memory; 0: none
        unsigned idle;               // Pictures without it
        bool known;                  // The values below are those of the image
        unsigned number;             // Hd::scenery
        float right[3], up[3], way[3], x, y, z;
        float held[3];               // A place that keeps its pixel when the sun moves on
        native::Image image, shade;  // As colours, and as a shadow
        unsigned count;
        u32 drawn[512];              // The shapes in it, by a number made of model and shape; 0: free
    } scenery_{};
    // The same once more, coarser and wide: for what lies further away than the first one reaches.
    Scenery far_{};
    Matrix farPlace_{}, farFront_[2]{};
    bool sunny_{}, sunAfar_{};       // The surface that the registers hold reads an image of the sun; the wide one
    // And the finest, around a person (Hd::person). Everything is in it, and every picture draws its own: the person of
    // the moment between two steps would stand beside the shadows of the step.
    Scenery close_{};
    Matrix closePlace_{}, closeFront_[2]{};
    bool closing_{}, isClose_{};     // It is being drawn; what comes now reads it
    struct Unit { u8 rows; bool normal; float size[3]; u8 from; };
    Unit measured_[3]{};             // Units whose coordinates start from places or normals; rows 0: does not
    bool measures_{};

    // Registers as they were last written; a value no register takes stands for "unknown".
    static constexpr u32 kUnknown = 0xDEADBEEF;
    u32 uniformMask_{};
    float uniforms_[32][4]{};        // Projection to around, after the joint palette
    u32 otherMask_{};                // Rows that the other list holds with values of its own
    float otherUniforms_[32][4]{};
    u32 stage_[6][5]{};
    u32 unit_[3][6]{};
    bool newImage_{};                // A unit got another one
    u32 units_{}, bools_{}, buffer_{}, bufferColor_{}, format_{}, entry_{};
    u32 alphaTest_{}, operation_{}, blend_{}, logic_{}, depth_{}, cull_{}, marks_{}, markOperation_{};
    u32 access_{}, early_{};
    int motion_{};
};

} // namespace render

#endif // WW_RENDER_PAINTER_HPP
