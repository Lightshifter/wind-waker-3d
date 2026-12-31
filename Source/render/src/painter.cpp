#include "painter.hpp"
#include "matrix.hpp"
#include "render/hand.hpp"
#include "render/alpha_mask.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace render {
extern unsigned gHdTry, gHdMeshes, gHdEdge[8], gHdSun[8];
extern Surface gHdLooks[32];
extern native::Look gHdLook[32];
extern unsigned gHdKind[32], gHdCount;
extern float gHdGain;
namespace {
#include "scene_paths.inc"

using namespace native;

// Constants of the vertex program (scene.v.pica).
enum Row : unsigned {
    R_Palette = 0, R_Projection = 60, R_Texture = 64, R_Fog = 73, R_Low, R_Slope, R_MaterialFixed, R_MaterialVertex, R_Ambient,
    R_LightPlace0, R_LightColor0, R_LightPlace1, R_LightColor1, R_Pick, R_Movement = R_Pick + 4, R_Around
};
enum Switch : u32 { S_Lit = 1, S_SecondLight = 2, S_Picks = 4, S_FogInAlpha = 8, S_Normals = 16, S_Stretched = 32, S_Unit0 = 64 };
enum HandSwitch : u32 { H_Behind = 1, H_More = 2 }; // Of hand.v.pica

unsigned gCrooked;                   // Images left out
volatile bool gBlendLevels;          // For comparisons
constexpr u32 kVideoMemory = 0x18000000; // Vertex and index places count from here
constexpr unsigned kFarSize = 256;     // Of the wide image of the sun
constexpr float kFarReach = 4000;
constexpr std::size_t kSurfaceRoom = 352, kGroupRoom = 4 * 3 * kGroupMatrices + 64; // Words, more than any needs

constexpr auto kShare = [] {         // n / 255
    std::array<float, 256> t{};
    for (unsigned i = 0; i < 256; ++i) t[i] = float(i) / 255.f;
    return t;
}();
constexpr u32 word(const std::uint8_t* c) { return u32(c[0]) | u32(c[1]) << 8 | u32(c[2]) << 16 | u32(c[3]) << 24; }

// A stage that hands on what the stage before it made.
constexpr u32 kIdle[5]{0x000F000F, 0, 0, 0xFFFFFFFF, 0};

// Lets a stage read the red of a grey image where the look asks for the image's alpha: a grey image has no alpha of
// its own here, on the disc the two are the same.
u32 greyOperand(u32 source, u32 operand, unsigned greyUnits) {
    for (unsigned k = 0; k < 3; ++k) {
        const u32 color = source >> 4 * k & 15, alpha = source >> (16 + 4 * k) & 15;
        if (color >= 3 && color <= 5 && greyUnits >> (color - 3) & 1) {
            const u32 o = operand >> 4 * k & 15;
            if (o == 2 || o == 3) operand += 2u << 4 * k;                  // Alpha to red
        }
        if (alpha >= 3 && alpha <= 5 && greyUnits >> (alpha - 3) & 1) {
            const u32 o = operand >> (12 + 4 * k) & 15;
            if (o < 2) operand += 2u << (12 + 4 * k);
        }
    }
    return operand;
}

// Whether a matrix changes the angles between directions, so that normals need the matrix of its cofactors. Within
// half a degree the two agree.
bool uneven(const Matrix& a) {
    const auto& m = a.m;
    const auto dot = [&](int i, int j) { return m[0][i] * m[0][j] + m[1][i] * m[1][j] + m[2][i] * m[2][j]; };
    const float x = dot(0, 0), y = dot(1, 1), z = dot(2, 2);
    const float most = std::max(x, std::max(y, z)), least = std::min(x, std::min(y, z));
    const float slack = 0.01f * most;
    return most > 1.02f * least || std::fabs(dot(0, 1)) > slack || std::fabs(dot(1, 2)) > slack || std::fabs(dot(0, 2)) > slack;
}

// Turns a matrix in front of the eye so that its shape faces the eye (kind 1) or turns about its own y axis to it (2).
void faceEye(unsigned kind, Matrix& a) {
    auto& m = a.m;
    float size[3];
    for (int c = 0; c < 3; ++c) size[c] = std::sqrt(m[0][c] * m[0][c] + m[1][c] * m[1][c] + m[2][c] * m[2][c]);
    float y[3]{0, 1, 0}, z[3]{0, 0, 1};
    if (kind == 2 && size[1] > 0) {
        for (int r = 0; r < 3; ++r) y[r] = m[r][1] / size[1];
        const float l = std::sqrt(y[1] * y[1] + y[2] * y[2]); // z is x cross y
        z[0] = 0, z[1] = l > 0 ? -y[2] / l : 0, z[2] = l > 0 ? y[1] / l : 1;
    }
    for (int r = 0; r < 3; ++r) m[r][0] = r ? 0 : size[0], m[r][1] = y[r] * size[1], m[r][2] = z[r] * size[2];
}

// Whether hand.v.pica can draw it.
bool plain(const Surface& s) {
    const Look& look = *s.look;
    if ((s.channel[0] | s.channel[1]) & ChannelLit || look.flags & LookFogInPrimary) return false;
    for (unsigned u = 0; u < 3; ++u) {
        if (look.unit[u] == U_None || look.unit[u] == U_FogRamp) continue;
        const Generator g = look.coordinate[u].generator;
        if (g == Generator::Position || g == Generator::Normal || g == Generator::Light) return false;
    }
    for (unsigned c = 0; c < 4; ++c)
        if (look.select[c] != c && look.select[c] != 4 && look.low[c] != look.high[c]) return false;
    return true;
}

// The least the GPU has to read and write of the picture for a surface, as four bytes: read colour, write colour,
// read depth, write depth. On the console this saved up to 0.8 ms a picture.
u32 accessOf(const Surface& s) {
    const PixelState& p = s.pixel;
    const u32 color = p.depth >> 8 & 15;
    const bool changes = s.marks != Marks::None && s.marks != Marks::Where;
    const bool writes = p.depth & kWriteDepth || changes;
    const bool tests = ((p.depth & 1) && (p.depth >> 4 & 7) != u32(Compare::Always)) || s.marks != Marks::None;
    const auto reads = [](u32 equation, u32 source, u32 destination) {
        return equation >= 3 || destination || source == 4 || source == 5 || source == 8 || source == 9 || source == 14;
    };
    const u32 b = p.blend;
    const bool needs = color != 15 || !(p.operation & 0x100) || reads(b & 7, b >> 16 & 15, b >> 20 & 15) || reads(b >> 8 & 7, b >> 24 & 15, b >> 28);
    return (color ? (needs ? 15u : 0u) | 15u << 8 : 0u) | (writes || tests ? 3u << 16 : 0u) | (writes ? 3u << 24 : 0u);
}

// The marks as the PICA's stencil test: which places the shape is drawn at, and what becomes of the marks there where the
// depth test hides it and where it does not.
struct MarkWords { u32 test, operation; };
MarkWords marksOf(const Surface& s) {
    enum : u32 { Stay = 0, Zero = 1, Replace = 2, More = 3, Less = 4 };
    const auto words = [](Compare at, u32 bits, u32 value, u32 hidden, u32 seen) {
        return MarkWords{1u | u32(at) << 4 | bits << 8 | value << 16 | bits << 24, hidden << 4 | seen << 8};
    };
    const u32 bit = 1u << (s.mark & 7);
    switch (s.marks) {
    case Marks::Count: return words(Compare::Always, 255, 0, Stay, More);
    case Marks::Uncount: return words(Compare::NotEqual, 255, 0, Less, Less);
    case Marks::Set: return words(Compare::Always, bit, bit, Stay, Replace);
    case Marks::Unset: return words(Compare::Always, bit, 0, Stay, Zero);
    case Marks::Clear: return words(Compare::NotEqual, bit, 0, Zero, Zero);
    case Marks::Where: return words(Compare::NotEqual, 255, 0, Stay, Stay);
    case Marks::Number: return words(Compare::Always, 255, s.mark, Stay, Replace);
    default: return {0, 0};
    }
}

} // namespace

unsigned crookedImages() { return gCrooked; }
unsigned gHdTry, gHdMeshes, gHdEdge[8], gHdSun[8];
HdMesh gHdMesh[256];
Surface gHdLooks[32];
native::Look gHdLook[32];
unsigned gHdKind[32], gHdCount;
float gHdGain;
void blendLevels(bool on) { gBlendLevels = on; }

// Everything the PICA remembers is written at the start of every picture, so that nothing depends on the picture
// before it or on another program (the HOME menu, an applet) that had the GPU in between.
void Painter::start() {
    Words& w = *w_;
    cellX_ = -1;
    uniformMask_ = otherMask_ = 0;
    target(device::screen());
    w.one(reg::DepthFormat, 3);      // 24 bits, and 8 of stencil
    w.one(reg::PictureBlock32, 0);
    const u32 access[4]{15, 15, 3, 3};
    w.run(reg::ColorRead, access, 4);
    access_ = 0x03030F0F;

    // Depth: 1 at the near plane, 0 at the far one.
    const u32 depthMap[2]{float24(-1), 0};
    w.one(reg::DepthMapEnable, 1);
    w.run(reg::DepthMapScale, depthMap, 2);
    const u32 tests[4]{alphaTest_ = 0x10, marks_ = 0, markOperation_ = 0, depth_ = kWriteColor | kWriteAlpha};
    w.run(reg::AlphaTest, tests, 4);
    w.one(reg::FaceCulling, cull_ = 0);
    w.one(reg::GasDepthFunction, 0, 8);
    w.one(reg::BlendColor, 0);
    w.one(reg::BlendFunction, blend_ = kNoBlend);
    w.one(reg::LogicOperation, logic_ = 0);
    w.one(reg::ColorOperation, operation_ = kBlending, 7);
    w.one(reg::FragmentShadow, 0x3C00);
    w.one(reg::EarlyDepthTest1, 0, 1);
    w.one(reg::EarlyDepthTest2, early_ = 0);
    w.one(reg::EarlyDepthFunction, 0, 1);
    w.one(reg::EarlyDepthData, 0, 7);
    w.one(reg::ClipPlane, 0);
    w.one(reg::ScissorMode, 0);
    w.one(reg::LightingEnable0, 0);
    w.one(reg::LightingEnable1, 1);
    w.one(reg::FogColor, 0);
    w.one(reg::Unit0Shadow, 1);

    w.copy(fixed_.program.data(), fixed_.program.size());

    // Vertices: always the same five attributes. What a mesh does not have comes from these fixed values.
    static constexpr u32 none[36]{};
    w.one(reg::VertexBase, kVideoMemory >> 3);
    w.run(reg::VertexBuffer0, none, 36);
    w.one(reg::VertexInput, 0xA0000000 | 4, 0xB);
    w.one(reg::AttributeCount, 4);
    const u32 order[2]{0x43210, 0};
    w.run(reg::VertexPermutation, order, 2);
    constants(0x1E);

    for (auto& s : stage_) std::fill(std::begin(s), std::end(s), kUnknown);
    for (auto& u : unit_) std::fill(std::begin(u), std::end(u), kUnknown);
    units_ = bools_ = buffer_ = bufferColor_ = format_ = entry_ = kUnknown;
    last_ = nullptr;
    motion_ = -1;
    motion(false);
    w.one(reg::UnitConfig, 1u << 16, 4); // Empties the texture cache: an address can hold another image than last time
}

// The lists do not hold the same any more: whatever comes next is written again.
void Painter::forget() {
    uniformMask_ = otherMask_ = 0;
    for (auto& s : stage_) std::fill(std::begin(s), std::end(s), kUnknown);
    for (auto& u : unit_) std::fill(std::begin(u), std::end(u), kUnknown);
    units_ = bools_ = buffer_ = bufferColor_ = format_ = entry_ = kUnknown;
    alphaTest_ = operation_ = blend_ = logic_ = depth_ = cull_ = marks_ = markOperation_ = access_ = early_ = kUnknown;
    last_ = nullptr;
    motion_ = -1;
}

// What a mesh does not have: no normal and the first matrix, no coordinates, white. A bit for each slot.
void Painter::constants(u32 slots) {
    static constexpr float value[5][2]{{0, 1}, {0, 0}, {0, 1}, {0, 1}, {255, 255}}; // The first three numbers, the last
    for (unsigned n = 1; n < 5; ++n) {
        if (!(slots >> n & 1)) continue;
        const u32 x = float24(value[n][0]), a = float24(value[n][1]);
        const u32 v[3]{a << 8 | x >> 16, x << 16 | x >> 8, x << 24 | x};
        w_->one(reg::FixedIndex, n);
        w_->run(reg::FixedData, v, 3);
    }
}

void Painter::target(const device::Target& t) {
    Words& w = *w_;
    w.one(reg::PictureInvalidate, 1);
    const u32 size = 0x01000000 | u32(t.height - 1) << 12 | t.width;
    const u32 place[3]{t.depth >> 3, t.color >> 3, size};
    w.run(reg::DepthPlace, place, 3);
    w.one(reg::RenderSize, size);
    w.one(reg::ColorFormat, t.format);
}

void Painter::moment(Moment& m, const Eye& e, bool halfway) {
    const auto (*p)[4] = e.projection;
    float between[4][4];
    m.view = e.view;
    m.half = kUnit;
    m.moving = halfway && e.moves && !e.flat;
    m.vertexPart = m.moving || (halfway && e.flat) ? -0.5f / kMovementOne : 0.f;
    if (!inverse(e.view, m.back)) m.back = kUnit;
    if (m.moving) {
        m.view = halfwayView(e.before, e.view);
        m.half = product(m.view, m.back);
        if (!inverse(m.view, m.back)) m.back = kUnit;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) between[r][c] = (e.projection[r][c] + e.projectionBefore[r][c]) * 0.5f;
        p = between;
    }
    std::memcpy(m.projection, p, sizeof m.projection);
    m.frustum.set(m.projection);
}

static bool isPerspective(const float (&p)[4][4]) {
    return std::isfinite(p[0][0]) && std::isfinite(p[0][2]) && std::isfinite(p[0][3]) &&
           std::isfinite(p[2][2]) && std::isfinite(p[2][3]) &&
           p[3][2] < -0.5f && std::fabs(p[3][3]) < 1e-4f && std::fabs(p[0][0]) > 1e-4f;
}

static void applyStereo(float (&p)[4][4], float stereoEye) {
    // Off-axis stereoscopic frustum shift in view space (x right, y up, looking along -z).
    // stereoEye = -slider for left eye, +slider for right eye.
    // FOV-normalized max parallax at infinity: 0.0375 NDC = 15 px total L-R disparity on 400 px screen at slider=1.0.
    // Convergence plane at ~360 world units (~3.6 m, slightly in front of Link at typical ~500-unit follow camera),
    // clamped safely between 2*near and 0.5*far for any special cameras.
    constexpr float kMaxParallaxNdc = 0.0375f;
    constexpr float kDefaultConvergence = 360.f;
    float conv = kDefaultConvergence;
    if (p[2][2] < 0.f && p[2][3] < 0.f) {
        const float nearZ = p[2][3] / (p[2][2] - 1.f);
        const float farZ = p[2][3] / p[2][2];
        if (std::isfinite(nearZ) && std::isfinite(farZ) && nearZ > 0.f && farZ > nearZ * 4.f)
            conv = std::clamp(conv, nearZ * 2.f, farZ * 0.5f);
    }
    const float shift = kMaxParallaxNdc * stereoEye;
    p[0][2] -= shift;
    p[0][3] -= shift * conv;
}

void Painter::eye(const Eye& e) {
    moment(moment_[0], e, halfway_ && (cellX_ < 0 || closing_));
    if (stereo_ != 0.f && !e.flat && cellX_ < 0 && !closing_ && isPerspective(moment_[0].projection)) {
        applyStereo(moment_[0].projection, stereo_);
        moment_[0].frustum.set(moment_[0].projection);
    }
    moments_ = other_ && moment_[0].moving ? 2 : 1;
    if (moments_ == 2) moment(moment_[1], e, false);
    motion_ = -1;                    // The vertices' part may be another
    sendProjection();
    ++stamp_;                        // What was made in front of the eye before is worth nothing now
    used_ = 0;
    last_ = nullptr;                 // Lights are measured in front of the eye
    if (hd_.reach > 0)
        for (unsigned n = 0; n < moments_; ++n) {
            sunFront_[n] = product(sunPlace_, moment_[n].back);
            if (far_.known) farFront_[n] = product(farPlace_, moment_[n].back);
            if (close_.known) closeFront_[n] = product(closePlace_, moment_[n].back);
        }
}

// Adjacent materials frequently share the projection, fog and texture transforms.
// Send one contiguous span covering the changed rows, comparing the exact bits
// we send to the GPU. The journal is reset on every picture, including after HOME.
// `others`: the values for the other list, where they are not the same.
void Painter::uniforms(unsigned first, unsigned count, const float (*values)[4], const float (*others)[4]) {
    static_assert(R_Around + 3 - R_Projection <= sizeof(uniforms_) / sizeof(uniforms_[0]));
    constexpr std::size_t kRow = sizeof uniforms_[0];
    const unsigned offset = first - R_Projection;
    unsigned start = count, end = 0;
    u32 apart = 0;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned index = offset + i;
        const u32 bit = 1u << index;
        const bool two = others && std::memcmp(values[i], others[i], kRow);
        if (two) apart |= 1u << i;
        if ((uniformMask_ & bit) && two == bool(otherMask_ & bit) && !std::memcmp(uniforms_[index], values[i], kRow) &&
            (!two || !std::memcmp(otherUniforms_[index], others[i], kRow))) continue;
        uniformMask_ |= bit;
        std::memcpy(uniforms_[index], values[i], kRow);
        if (two) otherMask_ |= bit, std::memcpy(otherUniforms_[index], others[i], kRow);
        else otherMask_ &= ~bit;
        start = std::min(start, i);
        end = i + 1;
    }
    if (start >= end) return;
    const bool own = apart & ((1u << end) - (1u << start));
    if (own) sync(), other_->rows(first + start, end - start, others + start);
    w_->rows(first + start, end - start, values + start);
    if (own) synced();
}

void Painter::sendProjection() {
    // The LCD stands on its side: its rows run up the picture, its columns from left to right.
    float turned[2][4][4];
    for (unsigned n = 0; n < moments_; ++n) {
        const auto& p = moment_[n].projection;
        std::memcpy(turned[n], p, sizeof p);
        if (cellX_ < 0)
            for (int c = 0; c < 4; ++c) turned[n][0][c] = p[1][c], turned[n][1][c] = -p[0][c];
    }
    uniforms(R_Projection, 4, turned[0], moments_ == 2 ? turned[1] : nullptr);
}

void Painter::motion(bool own) {
    // The same row also selects the fog curve. Shadow maps and the LCD
    // have different curves even when neither has moving vertices.
    const bool slow = hd_.slowFog && cellX_ < 0;
    const int key = int(own) | (int(slow) << 1);
    if (key == motion_) return;
    motion_ = key;
    // Of a flat eye only this differs: its other list is at the step.
    const float bent = slow ? 0.65f : 0.f; // The slow ramp's curve, nearly
    const float row[1][4]{{own ? moment_[0].vertexPart : 0.f, 1 - bent, bent, 0}}, still[1][4]{{0, 1 - bent, bent, 0}};
    uniforms(R_Movement, 1, row, other_ && row[0][0] != 0 ? still : nullptr);
}

// Where a pose's matrix lies in a picture.
Matrix Painter::inWorld(const Pose& p, unsigned n, unsigned moment) const {
    return moment_[moment].moving && p.before ? middle(p.now[n], p.before[n]) : p.now[n];
}
const Painter::Front* Painter::inFront(const Pose& p, unsigned n, Front& spare, u8& all) {
    if (p.stamp != stamp_) {
        p.stamp = stamp_;
        p.made = used_ + p.count <= kMade ? used_ : ~0u;
        if (p.made != ~0u) {
            std::memset(state_.data() + used_, 0, p.count);
            used_ += p.count;
        }
    }
    u8 none = 0;
    const bool kept = p.made != ~0u;
    Front& f = kept ? made_[p.made + n] : spare;
    u8& state = kept ? state_[p.made + n] : none;
    if (!state) {
        const bool stretched = p.even && !p.even[n];
        state = Made;
        for (unsigned k = 0; k < moments_; ++k) {
            const Moment& at = moment_[k];
            Matrix& m = f.m[k];
            const bool between = at.moving && p.before;
            if (p.eye) m = between ? middle(p.now[n], p.before[n]) : at.moving ? product(at.half, p.now[n]) : p.now[n];
            else m = between ? product(at.view, middle(p.now[n], p.before[n])) : product(at.view, p.now[n]);
            if (stretched && (p.bent || uneven(m))) state |= Odd;
        }
        if (moments_ == 2 && std::memcmp(&f.m[0], &f.m[1], sizeof(Matrix))) state |= Differs;
    }
    all |= state;
    return &f;
}

void Painter::window(float x, float y, float width, float height) {
    window_[0] = x, window_[1] = y, window_[2] = width, window_[3] = height;
    if (last_ && plain_) last_ = nullptr; // Its rows may hold the window
    const bool small = cellX_ >= 0;
    const float w = small ? width : height, h = small ? height : width;
    const u32 v[4]{float24(w / 2), float31(2 / w) << 1, float24(h / 2), float31(2 / h) << 1};
    w_->run(reg::ViewportWidth, v, 4);
    int left = int(device::kScreenHeight) - int(y + height), low = int(device::kScreenWidth) - int(x + width);
    if (small) left = cellX_ + int(x), low = cellY_ + int(kSilhouetteSize) - int(y + height);
    w_->one(reg::ViewportPlace, u32(low & 0x3FF) << 16 | u32(left & 0x3FF));
}

void Painter::clip(const ScissorEntry& e) {
    scissor_ = e;
    if (!e.width) {                  // Only what lies outside the whole target
        const device::Target& t = cellX_ < 0 ? device::screen() : device::silhouettes();
        const u32 none[3]{1, 0, u32(t.height - 1) << 16 | (t.width - 1u)};
        w_->run(reg::ScissorMode, none, 3);
        return;
    }
    unsigned left = device::kScreenHeight - unsigned(e.y + e.height), low = device::kScreenWidth - unsigned(e.x + e.width);
    unsigned across = unsigned(e.height), up = unsigned(e.width);
    if (cellX_ >= 0) {
        left = unsigned(cellX_ + e.x), low = unsigned(cellY_ + int(kSilhouetteSize) - e.y - e.height);
        across = unsigned(e.width), up = unsigned(e.height);
    }
    const u32 words[3]{3, low << 16 | left, (low + up - 1) << 16 | (left + across - 1)};
    w_->run(reg::ScissorMode, words, 3);
}

// Goes over to one of the small images, or back to the picture. Returns the entry to go on after.
const Entry* Painter::silhouette(const SilhouetteEntry& e) {
    Words& w = *w_;
    const bool small = e.number < kSilhouettes;
    if (small && !first_) {          // They are there already
        const Entry* last = &e;
        while (last->next && !(last->kind == Kind::Silhouette && static_cast<const SilhouetteEntry*>(last)->number == kSilhouettes)) last = last->next;
        return last;
    }
    if (small && cellX_ < 0) {
        std::copy(window_, window_ + 4, pictureWindow_), pictureScissor_ = scissor_;
        sync();                      // The other list has none of what follows
    }
    if (small != (cellX_ >= 0)) {
        w.one(reg::PictureFlush, 1);
        target(small ? device::silhouettes() : device::screen());
        if (!small) w.one(reg::UnitConfig, 1u << 16, 4); // The images changed under their address
        last_ = nullptr;
    }
    if (small) {
        cellX_ = int(e.number & 1) * int(kSilhouetteSize), cellY_ = int(e.number >> 1) * int(kSilhouetteSize);
        window(0, 0, float(kSilhouetteSize), float(kSilhouetteSize));
        ScissorEntry whole{};
        whole.width = whole.height = kSilhouetteSize;
        clip(whole);
    } else if (cellX_ >= 0) {
        cellX_ = -1;
        window(pictureWindow_[0], pictureWindow_[1], pictureWindow_[2], pictureWindow_[3]);
        clip(pictureScissor_);
        if (other_) synced(), forget();
    }
    return &e;
}

void Painter::pixels(const Surface& s) {
    const PixelState& p = s.pixel;
    const u32 access = cellX_ < 0 ? accessOf(s) : 0x00000F0F; // There is no depth behind the small images
    if (access != access_) {
        access_ = access;
        const u32 v[4]{access & 255, access >> 8 & 255, access >> 16 & 255, access >> 24};
        w_->one(reg::PictureFlush, 1);
        w_->one(reg::PictureInvalidate, 1);
        w_->run(reg::ColorRead, v, 4);
    }
    const MarkWords marks = marksOf(s);
    set(reg::StencilTest, marks.test, marks_);
    set(reg::StencilOperation, marks.operation, markOperation_);
    set(reg::FaceCulling, p.cull, cull_);
    set(reg::AlphaTest, p.alphaTest, alphaTest_);
    set(reg::DepthColorMask, p.depth, depth_);
    set(reg::BlendFunction, p.blend, blend_);
    set(reg::LogicOperation, p.logic, logic_);
    set(reg::ColorOperation, p.operation, operation_, 7);
    // What lies behind something is thrown away before its images are read, eight by eight pixels at a time.
    const bool tested = p.alphaTest & 1 && p.alphaTest != native::alphaWord(Compare::Always, 0);
    const u32 compare = p.depth >> 4 & 7;
    const u32 early = (gHdTry == 40 || gHdTry == 41 || gHdTry == 42) && cellX_ < 0 && p.depth & 1 && compare >= u32(Compare::Greater) && !(marks.test & 1) && !(tested && gHdTry == 41);
    if (early != early_) {
        early_ = early;
        w_->one(reg::EarlyDepthTest1, early, 1);
        w_->one(reg::EarlyDepthTest2, early);
    }
}

void Painter::image(unsigned unit, const Image& t, unsigned kind) {
    static constexpr u32 wrap[4]{0, 2, 3, 0}; // Edge, repeat, mirror
    const unsigned levels = t.levels > 1 ? std::min<unsigned>(t.levels - 1u, (t.maxLevel + 7u) / 8) : 0;
    const u32 v[6]{
        0,
        1u << (16 + t.widthLog2) | 1u << t.heightLog2,
        u32(t.magFilter & 1) << 1 | u32(t.minFilter & 1) << 2 | (t.format == PixelFormat::ETC1 ? 1u << 5 : 0u) | wrap[t.wrapT & 3] << 8 | wrap[t.wrapS & 3] << 12 |
            (levels && t.minFilter >= 4 && (t.flags & ImageBlended || gBlendLevels) ? 1u << 24 : 0u) | kind << 28 | (kind == 2 ? 1u << 20 : 0u),
        (u32(int(t.levelBias) * 256 / 100) & 0x1FFF) | levels << 16 | (levels ? u32(t.minLevel / 8) << 24 : 0u),
        video_.image(reinterpret_cast<const u8*>(&t) + t.data, t.dataSize, native::bitsPerPixel(t.format) == 4) >> 3,
        u32(t.format),
    };
    u32* kept = unit_[unit];
    unsigned first = 5, last = 0;
    for (unsigned i = 0; i < 5; ++i)
        if (v[i] != kept[i]) first = std::min(first, i), last = i;
    if (first <= last) w_->run(reg::kUnitBorder[unit] + first, v + first, last - first + 1);
    newImage_ |= v[4] != kept[4] || v[5] != kept[5];
    if (v[5] != kept[5]) w_->one(reg::kUnitType[unit], v[5]);
    std::copy(v, v + 6, kept);
}

const Image& Painter::imageOf(const Surface& s, unsigned u, bool ramp) const {
    const Image* t = ramp ? (hd_.slowFog && cellX_ < 0 ? fixed_.slowRamp : fixed_.fogRamp) : s.image[u];
    if (t && t->flags & ImageFrame) return *fixed_.copies[t->picture];
    if (!t || !t->data) return *fixed_.white;
    // An address that is not a multiple of 128 stops the GPU for good, until the console is started again.
    if ((reinterpret_cast<std::uintptr_t>(t) + t->data) % native::kGpuAlign) {
        // Preserve the guard. Limit diagnostics to the first few distinct headers.
        static const Image* first[12]{};
        if (gCrooked < 5000 && std::find(std::begin(first), std::end(first), t) == std::end(first)) {
            auto* slot = std::find(std::begin(first), std::end(first), nullptr);
            if (slot != std::end(first)) {
                *slot = t;
                std::printf("unaligned image %p offset %ld: %ux%u format %u flags %u bytes %lu unit %u\n",
                            static_cast<const void*>(t), long(t->data), t->width, t->height,
                            unsigned(t->format), t->flags, (unsigned long)t->dataSize, u);
            }
        }
        ++gCrooked;
        return *fixed_.white;
    }
    return *t;
}

// How far away something is for the fog. Towards the sides of the picture the GameCube stretched the distance by a
// table of factors, one for every 32 of its pixels from the middle. The game's table is two straight lines: 260 / 256,
// and from the second place on 240 / 256 and 10 / 256 more at each. By angles instead of pixels it holds for any
// shape of the picture: the tenth place was the edge of the 4:3 one.
void Painter::fog(const Surface& s, float* row, unsigned moment) const {
    if (gHdTry == 12) { row[0] = row[1] = row[2] = row[3] = 0; return; }
    const float by = 1 / (s.fogEnd - s.fogStart);
    row[0] = row[3] = -by;
    row[1] = -s.fogStart * by;
    if (!s.fogRound) return;
    row[0] *= 260.f / 256;
    row[2] = by * (100.f / 256) * (3.f / 4) * moment_[moment].projection[1][1];
    row[3] *= 240.f / 256;
}

// The rows of hand.v.pica for the three units.
void Painter::coordinatesByHand(const Surface& s, const float* step) {
    const Look& look = *s.look;
    float rows[9][4]{};
    unsigned count = 0;
    switches_ = 0;
    for (unsigned u = 0; u < 3; ++u) {
        if (look.unit[u] == U_None) continue;
        const LookCoordinate& c = look.coordinate[u];
        const bool ramp = look.unit[u] == U_FogRamp;
        float(*row)[4] = rows + 3 * u;
        count = 3 * u + 3;
        if (u || ramp) switches_ |= H_More;
        if (ramp) {                  // From the middle of the first texel to the middle of the last one
            row[2][0] = 0.5f / 256, row[2][1] = 0.5f, row[2][2] = 255.f / 256;
            continue;
        }
        const Image* own = s.image[u];
        const Cover* cover = own && own->flags & ImageFrame ? &covers_[own->picture] : nullptr;
        if (c.generator == Generator::Screen && cover && !u) {
            const float halfWidth = window_[2] / 2, halfHeight = window_[3] / 2;
            row[0][0] = halfHeight / 256, row[0][1] = halfWidth / 512;
            row[0][2] = (float(device::kScreenHeight) - window_[1] - halfHeight) / 256, row[0][3] = 1 - (window_[0] + halfWidth) / 512;
            row[1][0] = -cover->height / 256, row[1][1] = -cover->width / 512;
            row[1][2] = cover->uEnd, row[1][3] = cover->vEnd;
            switches_ |= H_Behind;
            continue;
        }
        if (c.generator != Generator::Texture0 && c.generator != Generator::Texture1) continue;
        const Image& t = imageOf(s, u, false);
        const auto (*m)[4] = s.texture[u] ? s.texture[u]->m : kUnit.m;
        const unsigned n = c.generator == Generator::Texture1;
        const float size[2]{t.flags & ImageWholeS ? 1.f : float(t.width) / float(1u << (t.widthLog2 + t.halved)), t.flags & ImageWholeT ? 1.f : float(t.height) / float(1u << (t.heightLog2 + t.halved))};
        for (unsigned r = 0; r < 2; ++r) {
            // Of a copy of the picture u runs up and v to the left.
            const unsigned from = cover ? 1 - r : r;
            const float by = cover ? (r ? cover->v1 : cover->u1) : size[r];
            row[r][2 * n] = m[from][0] * step[n] * by, row[r][2 * n + 1] = m[from][1] * step[n] * by;
            row[2][r] = (m[from][2] + m[from][3]) * by + (cover ? (r ? cover->v0 : cover->u0) : 0.f);
        }
    }
    if (count) uniforms(R_Texture, count, rows);
}

static constexpr native::PixelState kAsItIs{native::alphaWord(Compare::Always, 0), kBlending, kNoBlend, 0, kWriteColor | kWriteAlpha, 0};
constexpr u32 kConstantAlpha = 12;   // GPU_CONSTANT_ALPHA as a factor
constexpr u32 kMixed = native::blendWord(Factor::SourceAlpha, Factor::OneMinusSourceAlpha);

// The HD mode keeps in the picture's alpha how much of the light colour K0 a pixel shows instead of the shadow colour C0,
// times the light's gain: what brighten() adds. An opaque look has no other use for its alpha, so it costs nothing. Where
// a unit and a stage are free, that share is first taken times the sun's image, so a shadow shows C0. False: this look
// does not mix the two, or its alpha is needed.
// Its alpha test lets every pixel through: no image of it has holes, and no other part lies below the limit.
static bool whole(const Surface& s) {
    const Look& look = *s.look;
    const u32 test = s.pixel.alphaTest, least = test >> 8 & 255;
    if (!(test & 1) || (test >> 4 & 7) != u32(Compare::GreaterEqual)) return false;
    for (unsigned u = 0; u < 3; ++u)
        if (look.unit[u] < U_FogRamp && (!s.image[u] || s.image[u]->alpha || s.image[u]->flags & ImageFrame)) return false;
    std::uint8_t v[P_Count];
    parametersOf(look, s.colors, v);
    const auto enough = [&](u32 n) { return v[n] >= least; };
    if (look.low[3] == look.high[3] ? !enough(look.low[3]) : !enough(look.high[3]) || s.channel[1] & (ChannelVertexMaterial | ChannelLit) || s.colors.material[3] < 255) return false;
    for (unsigned i = 0; i < look.stageCount; ++i) {
        const LookStage& t = look.stage[i];
        const u32 how = t.combiner >> 16 & 15;
        if (how > 1 || t.operand >> 12 & 0xFFF) return false; // Kept, or one times the other
        for (unsigned k = 0; k <= how; ++k) if ((t.source >> (16 + 4 * k) & 15) == 14 && !enough(t.constant[3])) return false;
    }
    return true;
}

// How many colours and alphas a stage takes.
static unsigned taken(u32 how) { return !how ? 1 : how == 4 || how > 7 ? 3 : 2; }
static unsigned coloursOf(const LookStage& t) { return taken(t.combiner & 15); }
static unsigned alphasOf(const LookStage& t) { return taken(t.combiner >> 16 & 15); }

// An alpha of this stage that reads the vertex colour's: the same for all vertices, and the stage's constant is free for it.
static bool constantAlpha(const Surface& s, const LookStage& t) {
    if (s.channel[1] & (ChannelVertexMaterial | ChannelLit) || s.colors.material[3] < 255) return false;
    for (unsigned k = 0; k < 3; ++k) {
        const u32 operand = t.operand >> 4 * k & 15;
        if ((t.source >> 4 * k & 15) == 14 && (operand == 2 || operand == 3)) return false;
        if ((t.source >> (16 + 4 * k) & 15) == 14 && k < alphasOf(t)) return false;
    }
    return true;
}

// Leaves, nets and planks need their alpha for the test. Their light gets its gain before the image comes in: the two
// colours are halved, and the stage that multiplies with the image doubles.
bool Painter::lightInside(Noted& n, unsigned at, int first) {
    Look& look = n.look;
    const unsigned times = n.inVertex ? 0 : at + 1;
    if (times >= look.stageCount) return false;
    LookStage& t = look.stage[times];
    const u32 before = times ? 15 : 0, a = t.source & 15, b = t.source >> 4 & 15;
    if ((t.combiner & 15) != 1 || t.operand & 0xFF || (t.scale & 3) > 1 || (a == before) == (b == before)) return false;
    const auto other = [&](u32 source) {     // Does another stage show it?
        for (unsigned i = 0; i < look.stageCount; ++i)
            for (unsigned k = 0; k < coloursOf(look.stage[i]); ++k)
                if (i != (n.inVertex ? times : at) && (look.stage[i].source >> 4 * k & 15) == source) return true;
        return false;
    };
    const auto put = [](u8* to, unsigned from) { for (unsigned c = 0; c < 3; ++c) to[c] = u8(from + c); };
    if (n.inVertex) {
        if (other(0)) return false;
        n.dim = look.low[0];
        put(look.low, P_Dim), put(look.high, P_Bright);
    } else {
        LookStage& mix = look.stage[at];
        for (unsigned k = 0; k < 2; ++k) {
            const u32 source = mix.source >> 4 * k & 15;
            const bool light = (first == 1) == !k;
            if ((source == 0 || source == 13) && other(source)) return false;
            u8* const from = source == 15 ? look.stage[at - 1].constant : source == 14 ? mix.constant : source == 13 ? look.bufferColor : look.low;
            if (!light) n.dim = from[0];
            put(from, light ? P_Bright : P_Dim);
            if (!source) put(look.high, light ? P_Bright : P_Dim);
        }
    }
    ++t.scale;
    return true;
}

// For a look with three images whose alpha changes from vertex to vertex: the vertex colour's constant colour goes to a
// stage of its own, and its red carries the alpha. That leaves the alpha to the fog.
static bool alphaInRed(Look& look) {
    if (look.stageCount > 4 || look.bufferUpdate & 0x88 || !std::equal(look.low, look.low + 3, look.high) || look.unit[2] == U_None) return false;
    LookStage& mix = look.stage[0];
    unsigned uses = 0;
    for (unsigned i = 0; i < look.stageCount; ++i) {
        const LookStage& t = look.stage[i];
        for (unsigned k = 0; k < coloursOf(t); ++k) {
            if (t.source >> 4 * k & 15) continue;
            if (i || t.operand >> 4 * k & 15) return false;
            ++uses;
        }
        for (unsigned k = 0; k < alphasOf(t); ++k)
            if (!(t.source >> (16 + 4 * k) & 15) && (t.operand >> (12 + 4 * k) & 15) > 1) return false;
    }
    if (uses != 1) return false;
    for (unsigned k = 0; k < coloursOf(mix); ++k) if (!(mix.source >> 4 * k & 15)) mix.source |= 15u << 4 * k;
    for (unsigned i = 0; i < look.stageCount; ++i)
        for (unsigned k = 0; k < alphasOf(look.stage[i]); ++k)
            if (!(look.stage[i].source >> (16 + 4 * k) & 15)) look.stage[i].operand += 2u << (12 + 4 * k);
    std::copy_backward(look.stage, look.stage + look.stageCount, look.stage + look.stageCount + 1);
    ++look.stageCount;
    look.bufferUpdate = u8(look.bufferUpdate << 1);
    LookStage& colour = look.stage[0];
    colour = {};
    colour.source = 14 | 14u << 16;
    for (unsigned c = 0; c < 3; ++c) colour.constant[c] = look.low[c];
    colour.constant[3] = P_Zero;
    look.low[0] = look.low[3], look.high[0] = look.high[3], look.select[0] = look.select[3];
    return true;
}

bool Painter::noteLight(const Surface& s, Noted& n) const {
    if ((hd_.gain <= 0 && hd_.reach <= 0) || cellX_ >= 0 || s.pixel.blend != kCover || s.look->flags & LookFogInPrimary || !s.look->stageCount) return false;
    Look spare;
    bool red = false;
    if (s.pixel.alphaTest != native::alphaWord(Compare::Always, 0) && s.channel[1] & (ChannelVertexMaterial | ChannelLit) && hd_.reach > 0 && fixed_.sun && !whole(s)) {
        spare = *s.look;
        red = alphaInRed(spare);
    }
    const Look& look = red ? spare : *s.look;
    n.holes = s.pixel.alphaTest != native::alphaWord(Compare::Always, 0) && !whole(s);
    // Which of the two a value is: 1 the light, 2 the shadow, 0 neither.
    const auto kind = [](const std::uint8_t* p) {
        const auto is = [&](unsigned from) { return p[0] == from && p[1] == from + 1 && p[2] == from + 2; };
        return is(P_Konst) ? 1 : is(P_Color) || is(P_Sum) ? 2 : 0;
    };
    // Colours that read an alpha need the one that the look makes.
    for (unsigned i = 0; i < look.stageCount; ++i)
        for (unsigned k = 0; k < 3; ++k) {
            const u32 source = look.stage[i].source >> 4 * k & 15, operand = look.stage[i].operand >> 4 * k & 15;
            if ((operand == 2 || operand == 3) && (source == 0 || source >= 13)) return false;
        }
    int at = -1, first = 0;
    n.inVertex = kind(look.low) == 2 && kind(look.high) == 1 && look.select[1] < 4;
    if (n.inVertex) at = 0;
    else for (unsigned i = 0; i < look.stageCount && at < 0; ++i) {
        const LookStage& t = look.stage[i];
        if ((t.combiner & 15) != 4) continue;
        const auto of = [&](unsigned k) {
            const u32 source = t.source >> 4 * k & 15, operand = t.operand >> 4 * k & 15;
            if (operand) return 0;
            if (source == 14) return kind(t.constant);
            if (source == 13) return kind(look.bufferColor);
            if (source == 15 && red && i == 1) return kind(look.stage[0].constant);
            return source == 0 && std::equal(look.low, look.low + 3, look.high) ? kind(look.low) : 0;
        };
        const u32 by = t.source >> 8 & 15;
        first = of(0);
        if (first + of(1) != 3 || by < 3 || by > 5) continue;
        at = int(i);
    }
    if (at < 0) return false;
    n.dark = look.low[0];
    if (!n.inVertex) {
        const LookStage& t = look.stage[at];
        const u32 source = t.source >> (first == 2 ? 0 : 4) & 15;
        n.dark = source == 14 ? t.constant[0] : source == 13 ? look.bufferColor[0] : source == 15 ? look.stage[0].constant[0] : look.low[0];
    }

    n.look = look;
    LookStage* const stage = n.look.stage;
    for (u8 u = 0; u < 3; ++u) n.from[u] = u;
    if (n.holes && !lightInside(n, unsigned(at), first)) return false;
    unsigned free = 0;
    while (free < 3 && look.unit[free] != U_None) ++free;
    // All three have an image: the fog leaves its own to the vertex colour's alpha, if nothing else is there.
    if (free == 3 && hd_.reach > 0 && fixed_.sun && !n.inVertex && look.stageCount < 6) {
        unsigned ramp = 0;
        while (ramp < 3 && look.unit[ramp] != U_FogRamp) ++ramp;
        bool can = ramp < 3;
        const u32 from = 3 + ramp;
        for (unsigned i = 0; i < look.stageCount && can; ++i)
            for (unsigned k = 0; k < 6; ++k) {
                const bool colour = k < 3;
                const u32 source = look.stage[i].source >> (colour ? 4 * k : 4 + 4 * k) & 15, operand = look.stage[i].operand >> 4 * k & 15;
                // As a colour only its alpha is asked for; an alpha that reads the vertex colour's wants a constant.
                if (source == from && colour && operand != 2 && operand != 3) can = false;
                if (!source && colour && (operand == 2 || operand == 3)) can = false;
                if (!source && !colour && n.holes && operand < 2 && k - 3 < alphasOf(look.stage[i])) can &= constantAlpha(s, look.stage[i]);
            }
        if (can) {
            for (unsigned i = 0; i < look.stageCount; ++i)
                for (unsigned k = 0; k < 3; ++k)
                    if ((stage[i].source >> 4 * k & 15) == from) stage[i].source &= ~(15u << 4 * k);
            if (n.holes)
                for (unsigned i = 0; i < look.stageCount; ++i)
                    for (unsigned k = 16; k < 28; k += 4)
                        if (!(stage[i].source >> k & 15) && (stage[i].operand >> (k - 4) & 15) < 2) stage[i].source |= 14u << k, stage[i].constant[3] = look.high[3];
            n.look.flags |= LookFogInPrimary;
            n.look.low[3] = P_Zero, n.look.high[3] = P_One, n.look.select[3] = 3;
            n.look.unit[ramp] = U_None;
            free = ramp;
        }
    }
    n.sun = hd_.reach > 0 && fixed_.sun && free < 3 && look.stageCount < 6 && !(look.bufferUpdate & 0x88) &&
            !(free && look.coordinate[0].projective);
    if (n.sun && n.inVertex)
        for (unsigned i = 1; i < look.stageCount; ++i)
            for (unsigned k = 0; k < 3; ++k) n.sun &= (look.stage[i].source >> 4 * k & 15) != 0;
    if (!n.sun && hd_.gain <= 0) return false;
    if (n.sun && free) {             // Only unit 0 compares depths
        std::swap(n.look.unit[0], n.look.unit[free]);
        std::swap(n.look.coordinate[0], n.look.coordinate[free]);
        std::swap(n.from[0], n.from[free]);
        for (unsigned i = 0; i < look.stageCount; ++i)
            for (unsigned shift = 0; shift < 28; shift += shift == 8 ? 8 : 4)
                if ((stage[i].source >> shift & 15) == 3) stage[i].source += free << shift;
    }

    // Colour, alpha, red, green, blue of an image: by what name the alpha half finds its values.
    static constexpr u8 name[16]{2, 3, 0, 1, 2, 3, 0, 0, 4, 5, 0, 0, 6, 7, 0, 0};
    // Where the sun does not reach, the light of the air stands for the sun's before it is mixed with the shadow colour:
    // K0 sun + air (1 - sun), two stages.
    bool before_ = n.sun && !n.inVertex && look.stageCount + (red ? 1u : 2u) <= 6 && !(look.bufferUpdate & 0xCC);
    if (before_ && red) {            // The shadow colour lies in a stage of its own: the buffer takes it
        before_ = !(look.bufferUpdate & 15);
        for (unsigned i = 0; i < look.stageCount && before_; ++i)
            for (unsigned k = 0; k < coloursOf(look.stage[i]); ++k) before_ &= (look.stage[i].source >> 4 * k & 15) != 13;
    }
    if (before_) {
        const unsigned mix = unsigned(at) + (red ? 1 : 2);
        if (red) std::copy(stage[0].constant, stage[0].constant + 3, n.look.bufferColor);
        std::copy_backward(stage + at, stage + look.stageCount, stage + look.stageCount + (red ? 1 : 2));
        n.look.stageCount = u8(look.stageCount + (red ? 1 : 2));
        const unsigned from = red ? 0 : unsigned(at);
        const u32 first_ = 0x11u * ((1u << std::min(from, 4u)) - 1);
        n.look.bufferUpdate = u8((look.bufferUpdate & first_) | (look.bufferUpdate & ~first_ & 0x33) << (red ? 1 : 2));
        // The one that is the light: the first of the mix with 1, else the second.
        const unsigned light = first == 1 ? 0 : 4;
        stage[mix].source = (stage[mix].source & ~(15u << light)) | 15u << light;
        if (red) stage[mix].source = (stage[mix].source & ~(15u << (4 - light))) | 13u << (4 - light);
        LookStage &sun = stage[from], &air = stage[from + 1];
        sun = air = {};
        const u32 kept = from ? 15 : 14;
        sun.source = 14 | 3u << 4 | (n.holes ? kept : 14u | 3u << 4) << 16;
        sun.combiner = 1 | (n.holes ? 0u : 1u << 16);
        air.source = 14 | 3u << 4 | 15u << 8 | 15u << 16;
        air.operand = 1u << 4;
        air.combiner = 8;
        for (unsigned c = 0; c < 3; ++c) sun.constant[c] = u8((n.holes ? P_Bright : P_Konst) + c), air.constant[c] = u8(P_Shade + c);
        n.at = u8(from);
        if (n.holes) return true;
    }
    // The vertex colour is the finished mix. Its alpha gets the light's share r, and K0 - air is taken off again:
    // colour - r (1 - sun) (K0 - air), three stages.
    n.share = n.sun && n.inVertex && !n.holes && look.stageCount <= 3 && !look.bufferUpdate;
    if (n.share) {
        std::copy_backward(stage, stage + look.stageCount, stage + look.stageCount + 3);
        n.look.stageCount = u8(look.stageCount + 3);
        stage[0] = {14 | 3u << 4 | (0u | 3u << 4) << 16, 1u << 4, 1 | 1u << 16, 0, {P_Dim, P_Dim + 1, P_Dim + 2, P_Zero}};
        stage[1] = {15 | 0u << 4 | (15u | 14u << 4) << 16, 2u << 4, 1 | 1u << 16, 0, {}};
        stage[2] = {0 | 15u << 4 | 15u << 16, 0, 5, 0, {}};
        for (unsigned k = 0; k < 12; k += 4)
            if (!(stage[3].source >> k & 15)) stage[3].source |= 15u << k;
        n.at = 1;
    }
    const unsigned shaded = n.inVertex ? 0 : unsigned(at) + 1;
    if (n.sun && !before_ && !n.share) {
        std::copy_backward(stage + shaded, stage + look.stageCount, stage + look.stageCount + 1);
        ++n.look.stageCount;
        const u32 first_ = 0x11u * ((1u << std::min(shaded, 4u)) - 1); // Of the stages before it, colours and alphas
        n.look.bufferUpdate = u8((look.bufferUpdate & first_) | (look.bufferUpdate & ~first_ & 0x77) << 1);
        LookStage& shade = stage[shaded];
        const u32 lit = n.inVertex ? 0 : 15;
        shade = {};
        shade.source = lit | 14u << 4 | 3u << 8 | (lit | 3u << 4) << 16;
        shade.combiner = 4 | (n.holes ? 0u : 1u << 16);
        for (unsigned c = 0; c < 3; ++c) shade.constant[c] = u8(P_Shade + c);
        if (n.inVertex)
            for (unsigned k = 0; k < 12; k += 4)
                if (!(stage[1].source >> k & 15)) stage[1].source |= 15u << k;
    }
    const unsigned mixed = before_ ? unsigned(at) + (red ? 1 : 2) : unsigned(at) + (n.sun && n.inVertex ? 1 : 0);
    if (!before_ && !n.share) n.at = u8(mixed);
    n.mix = u8(mixed);
    if (n.holes) return true;
    const bool vertexFog = n.look.flags & LookFogInPrimary;
    unsigned ramp = vertexFog ? 0 : 16;
    for (unsigned u = 0; u < 3; ++u) if (n.look.unit[u] == U_FogRamp) ramp = 3 + u;
    for (unsigned i = 0; i < n.look.stageCount; ++i) {
        if (n.share && i < 3) continue;
        if (!n.share && (before_ ? i + 2 == mixed || i + 1 == mixed : n.sun && i == shaded)) continue;
        LookStage& t = stage[i];
        if (i == mixed && !n.inVertex) { // The share times the gain, or times what the sun leaves of it
            const u32 by = t.source >> 8 & 15, operand = t.operand >> 8 & 15;
            const u32 value = name[operand] ^ (first == 1 ? 0u : 1u);
            t.source = (t.source & 0xFFFF) | (by | (before_ ? 15u : 14u) << 4 | 14u << 8) << 16;
            t.operand = (t.operand & 0xFFF) | value << 12;
            t.combiner = (t.combiner & 0xFFFF) | 1u << 16;
            t.scale &= 0xFFFF;
            continue;
        }
        const u32 before = i ? 15 : 0;
        bool fog = false;
        for (unsigned k = 0; k < 3; ++k) fog |= (t.source >> 4 * k & 15) == ramp && (!vertexFog || (t.operand >> 4 * k & 14) == 2);
        // Fog takes its share of the light, too.
        t.source = (t.source & 0xFFFF) | (before | (fog ? ramp : before) << 4 | before << 8) << 16;
        t.operand = (t.operand & 0xFFF) | (fog ? 1u << 16 : 0u);
        t.combiner = (t.combiner & 0xFFFF) | (fog ? 1u << 16 : 0u);
        t.scale &= 0xFFFF;
    }
    return true;
}

// Persons and things of the Wii U version have no shadow colour of their own: from the one below to the one above it
// follows the way the surface looks. The vertex colour takes it, where the look has that colour as a constant or at
// every vertex the same, and what the sun does not reach takes it from there, too.
bool Painter::roundLight(Noted& n) const {
    Look& look = n.look;
    ++gHdEdge[2];
    if (n.inVertex || n.holes || n.share || gHdTry == 44) return false;
    bool shades = false;
    for (unsigned u = 0; u < 3; ++u) shades |= look.unit[u] != U_None && look.coordinate[u].generator == Generator::Light;
    if (!shades) return ++gHdEdge[3], false;
    unsigned uses = 0;
    for (unsigned i = 0; i < look.stageCount; ++i)
        for (unsigned k = 0; k < coloursOf(look.stage[i]); ++k) uses += !(look.stage[i].source >> 4 * k & 15) && (look.stage[i].operand >> 4 * k & 15) < 2;
    LookStage& mix = look.stage[n.mix];
    if (uses) {
        bool there = false;
        for (unsigned k = 0; k < 2; ++k) there |= !(mix.source >> 4 * k & 15) && !(mix.operand >> 4 * k & 15);
        if (uses > 1 || !there || look.low[0] != n.dark || !std::equal(look.low, look.low + 3, look.high)) return ++gHdEdge[4], false;
    } else {
        for (unsigned k = 0; k < 2 && !uses; ++k) {
            const u32 source = mix.source >> 4 * k & 15;
            if (mix.operand >> 4 * k & 15 || !((source == 14 && mix.constant[0] == n.dark) || (source == 13 && look.bufferColor[0] == n.dark))) continue;
            mix.source &= ~(15u << 4 * k);
            ++uses;
        }
        if (!uses) return ++gHdEdge[5], false;
    }
    for (unsigned i = 0; i < look.stageCount; ++i) {
        LookStage& t = look.stage[i];
        if (t.constant[0] != P_Shade || t.constant[1] != P_Shade + 1) continue;
        for (unsigned k = 0; k < coloursOf(t); ++k) if ((t.source >> 4 * k & 15) == 14) t.source &= ~(15u << 4 * k);
    }
    return true;
}

// The Wii U version adds light to the image of persons and things where they turn away from the eye, before the scene's
// light comes in: light (image + edge). The stage that multiplies the two adds the vertex colour's alpha first. False:
// the look needs that alpha itself, or has no such stage.
bool Painter::edgeLight(Noted& n) const {
    Look& look = n.look;
    if (hd_.edge <= 0 || look.flags & LookFogInPrimary) return false;
    LookStage* times = nullptr;
    for (unsigned i = 0; i < look.stageCount; ++i) {
        LookStage& t = look.stage[i];
        for (unsigned k = 0; k < coloursOf(t); ++k) if (!(t.source >> 4 * k & 15) && (t.operand >> 4 * k & 15) > 1) return ++gHdEdge[6], false;
        for (unsigned k = 0; k < alphasOf(t); ++k) if (!(t.source >> (16 + 4 * k) & 15)) return ++gHdEdge[6], false;
        if (times || !i || (t.combiner & 15) != 1 || t.operand & 0xFF) continue;
        const u32 a = t.source & 15, b = t.source >> 4 & 15, image = a == 15 ? b : a;
        if ((a == 15) == (b == 15) || image < 3 || image > 5 || look.unit[image - 3] >= U_FogRamp) continue;
        times = &t;
    }
    if (!times) return ++gHdEdge[6], false;
    const u32 a = times->source & 15, b = times->source >> 4 & 15;
    times->source = (times->source & ~0xFFFu) | (a == 15 ? b : a) | 15u << 8;
    times->operand = (times->operand & ~0xFFFu) | 2u << 4;
    times->combiner = (times->combiner & ~15u) | 9;     // (A + B) C
    ++gHdEdge[7];
    return true;
}

// What stands in the sun's light: how near it is, and for images with holes how much light goes through.
void Painter::caster(const Surface& s, const float* step) {
    using namespace hand;
    static constexpr auto solid = look({{keep(hand::Fixed), keep(hand::Fixed), Nothing}});
    static constexpr auto holes = look({{fourfold(keep(inverse(alphaOf(Image0)))), keep(hand::Fixed), Nothing}});
    static constexpr native::PixelState nearest{native::alphaWord(Compare::Always, 0), kBlending | 3, kNoBlend, 0, kWriteColor | kWriteAlpha, 0};
    const bool some = s.pixel.alphaTest & 1 && s.pixel.alphaTest != native::alphaWord(Compare::Always, 0);
    unsigned from = 0;               // The unit of the image with the holes
    const auto holed = [&](unsigned u) {
        const Generator g = s.look->coordinate[u].generator;
        return s.look->unit[u] < U_FogRamp && (g == Generator::Texture0 || g == Generator::Texture1) && s.image[u] && s.image[u]->alpha;
    };
    while (some && from < 3 && !holed(from)) ++from;
    const bool tested = some && from < 3;
    Look own = tested ? holes : solid;
    own.coordinate[0].generator = tested ? s.look->coordinate[from].generator : Generator::Texture0;
    Surface plain_ = hand::surface(own, nearest);
    // A room is seen from its inside: its walls stop the light that comes from behind them, too.
    plain_.pixel.cull = bothSides_ ? 0 : s.pixel.cull;
    plain_.look = &own;
    if (tested) plain_.image[0] = s.image[from], plain_.texture[0] = s.texture[from];
    casting_ = false;
    last_ = nullptr;
    surface(plain_, step, false);
    casting_ = true;
    last_ = nullptr;
}

// What stands between the sun and the scene, without what never moves or only that.
void Painter::cast(const Record& record, Scenery* still) {
    Words& w = *w_;
    casting_ = true;
    bool small = false;
    // What has an outline of its own (silhouette()) throws that one, which is much finer.
    const Pose* outlined[kSilhouettes * 8];
    unsigned outlines = 0;
    if (!still)
        for (const Entry* e = record.first; e && e->kind != Kind::Brighten; e = e->next) {
            if (e->kind == Kind::Silhouette) small = static_cast<const SilhouetteEntry*>(e)->number < kSilhouettes;
            if (!small || e->kind != Kind::Mesh) continue;
            const Pose* const pose = static_cast<const MeshEntry*>(e)->pose;
            if (std::find(outlined, outlined + outlines, pose) == outlined + outlines && outlines < std::size(outlined)) outlined[outlines++] = pose;
        }
    small = false;
    for (const Entry* e = record.first; e && e->kind != Kind::Brighten; e = e->next) {
        if (e->kind == Kind::Silhouette) small = static_cast<const SilhouetteEntry*>(e)->number < kSilhouettes;
        if (small || (e->kind != Kind::Mesh && e->kind != Kind::Copies)) continue;
        const auto& m = *static_cast<const MeshEntry*>(e);
        const PixelState& p = m.surface->pixel;
        if (m.pose->eye || p.blend != kCover || !(p.depth & kWriteDepth) || !(p.depth & kWriteColor)) continue;
        if (outlines && std::find(outlined, outlined + outlines, m.pose) != outlined + outlines) continue;
        if ((scenery_.at && m.pose->still && e->kind == Kind::Mesh) != bool(still)) continue;
        u32* place = nullptr;
        if (still) {
            constexpr unsigned kPlaces = std::size(Scenery{}.drawn);
            const u32 key = (u32(reinterpret_cast<std::uintptr_t>(m.model)) + m.shape * 0x01000193u) | 1;
            unsigned n = key * 2654435761u >> 23;
            while (still->drawn[n] && still->drawn[n] != key) n = (n + 1) % kPlaces;
            if (still->drawn[n]) continue;
            // Without a place it is drawn again in the next step, which changes nothing.
            if (still->count < kPlaces * 3 / 4) place = &still->drawn[n], *place = key, ++still->count;
        }
        if (!w.room(4 * (kSurfaceRoom + kGroupRoom))) {
            if (place) *place = 0, --still->count;
            count_.overflow = true;
            break;
        }
        bothSides_ = m.pose->still;
        if (e->kind == Kind::Mesh) mesh(m);
        else copies(m);
    }
    casting_ = false;
}

// Draws into a sun's image from now on, between these pixels.
void Painter::sunWindow(const device::Target& t, const u32 (&from)[2], const u32 (&to)[2]) {
    w_->one(reg::PictureFlush, 1);
    target(t);
    w_->one(reg::UnitConfig, 1u << 16, 4);
    cellX_ = 0, cellY_ = int(t.height) - int(kSilhouetteSize);
    window(0, 0, float(t.width), float(t.height));
    const u32 inside[3]{3, from[1] << 16 | from[0], to[1] << 16 | to[0]};
    w_->run(reg::ScissorMode, inside, 3);
    last_ = nullptr;
}

// Where an image of the sun lies. It stays while the sun stands almost still and the eye is near enough. False: it is
// somewhere else now and has to be drawn anew.
bool Painter::settle(Scenery& kept, const Hd& hd, float reach, float size, float turned) {
    const float pixel = 2 * reach / size;
    const auto along = [&](const float* v) { return v[0] * hd.center[0] + v[1] * hd.center[1] + v[2] * hd.center[2]; };
    if (kept.at && kept.known && kept.number == hd.scenery && kept.way[0] * hd.way[0] + kept.way[1] * hd.way[1] + kept.way[2] * hd.way[2] > turned &&
        std::fabs(along(kept.right) - kept.x) < 0.2f * reach && std::fabs(along(kept.up) - kept.y) < 0.2f * reach) return true;
    std::copy(hd.way, hd.way + 3, kept.way);
    const float* way = kept.way;
    float *const right = kept.right, *const up = kept.up;
    right[0] = way[2], right[1] = 0, right[2] = -way[0];
    const float across = std::sqrt(right[0] * right[0] + right[2] * right[2]);
    if (across < 0.01f) right[0] = 1, right[2] = 0;
    else right[0] /= across, right[2] /= across;
    up[0] = right[1] * way[2] - right[2] * way[1], up[1] = right[2] * way[0] - right[0] * way[2], up[2] = right[0] * way[1] - right[1] * way[0];
    // Whole pixels, so that edges do not swim. They are counted from a place nearby: from the middle of the world,
    // 200000 away on the sea, the smallest turn of the sun would shift all of them by some part of a pixel.
    const float* const c = hd.center;
    if (std::fabs(c[0] - kept.held[0]) + std::fabs(c[1] - kept.held[1]) + std::fabs(c[2] - kept.held[2]) > 4 * reach) std::copy(c, c + 3, kept.held);
    const auto whole = [&](const float* v) {
        const float from = v[0] * kept.held[0] + v[1] * kept.held[1] + v[2] * kept.held[2];
        return from + std::floor((v[0] * (c[0] - kept.held[0]) + v[1] * (c[1] - kept.held[1]) + v[2] * (c[2] - kept.held[2])) / pixel) * pixel;
    };
    kept.x = whole(right), kept.y = whole(up), kept.z = along(way);
    kept.number = hd.scenery;
    kept.known = true;
    kept.count = 0;
    std::fill(std::begin(kept.drawn), std::end(kept.drawn), 0u);
    return false;
}

// Everything solid of the scene as the sun sees it. Drawn once for both pictures of a step.
void Painter::sunlight(const Record& record) {
    constexpr u32 kBytes = device::kSunSize * device::kSunSize * 4, kFarBytes = kFarSize * kFarSize * 4;
    constexpr float kDeep = 6000, kSize = float(device::kSunSize);
    sunPlace_ = {};
    sunny_ = sunAfar_ = false;
    Scenery& kept = scenery_;
    if (hd_.reach <= 0 || !fixed_.sun) {
        hd_.reach = 0;
        if (kept.at && ++kept.idle > 120) video_.back(kept.at, kBytes), kept.at = 0;
        if (!kept.at && far_.at) video_.back(far_.at, kFarBytes), far_.at = 0;
        kept.known = far_.known = false;
        return;
    }
    kept.idle = 0;
    const auto reads = [&](Scenery& k, u8 log2) {
        k.known = false;
        k.image = *fixed_.sun;
        k.image.width = k.image.height = std::uint16_t(1u << log2);
        k.image.widthLog2 = k.image.heightLog2 = log2;
        k.image.dataSize = 4u << 2 * log2;
        k.image.minFilter = k.image.magFilter = 0;
        k.shade = k.image;
        k.shade.minFilter = k.shade.magFilter = 1;
        for (native::Image* i : {&k.image, &k.shade}) i->data = std::int32_t(k.at - 0x18000000u + 0x1F000000u - u32(reinterpret_cast<std::uintptr_t>(i)));
    };
    if (!kept.at && (kept.at = video_.aside(kBytes))) reads(kept, 9);
    if (kept.at && !far_.at && (far_.at = video_.aside(kFarBytes))) reads(far_, 8);

    const bool same = settle(kept, hd_, hd_.reach, kSize, 0.999986f); // 0.3 degrees
    // The wide one in another step than the near one: both together would be felt.
    const bool sameFar = !far_.at || gHdTry == 27 || (!same && far_.known) || settle(far_, hd_, kFarReach, kFarSize, 0.99995f);
    const auto place = [](const Scenery& k, float reach) {
        Matrix m{};
        for (unsigned c = 0; c < 3; ++c) {
            m.m[0][c] = k.right[c] / (2 * reach);
            m.m[1][c] = k.up[c] / (2 * reach);
            m.m[2][c] = k.way[c] / (2 * kDeep);
        }
        m.m[0][3] = 0.5f - k.x / (2 * reach), m.m[1][3] = 0.5f - k.y / (2 * reach), m.m[2][3] = 0.5f - k.z / (2 * kDeep);
        return m;
    };
    const Matrix drawn = place(kept, hd_.reach), drawnFar = place(far_, kFarReach);
    // A little nearer to the sun than the surface that was drawn, or it would stand in its own light.
    sunPlace_ = drawn, farPlace_ = drawnFar;
    sunPlace_.m[2][3] -= 2 * (2 * hd_.reach / kSize) / (2 * kDeep);
    farPlace_.m[2][3] -= 2 * (2 * kFarReach / kFarSize) / (2 * kDeep);
    // A whole copy of the first picture takes its place: then the second one draws it again.
    bool again = false;
    for (const Entry* e = record.first; e && !again; e = e->next) {
        const auto copy = e->kind == Kind::Copy ? static_cast<const CopyEntry*>(e)->copy : Copy::Soft;
        again = e->kind == Kind::Copy && (copy == Copy::Sharp || copy == Copy::Depth);
    }
    if (!first_ && !again) return;   // It is there already
    ++gHdSun[0], gHdSun[1] += again, gHdSun[2] += !same, gHdSun[3] += !sameFar;
    if (gHdTry == 30) return;

    Words& w = *w_;
    if (!again) sync();              // The other list has none of what follows
    cellX_ = 0;
    const auto from_ = [](const Matrix& d) {
        Eye e{};
        for (unsigned r = 0; r < 3; ++r)
            for (unsigned c = 0; c < 4; ++c) e.view.m[r][c] = r == 2 ? -d.m[2][c] : 2 * d.m[r][c] - (c == 3 ? 1.f : 0.f);
        for (unsigned n = 0; n < 4; ++n) e.projection[n][n] = 1;
        return e;
    };
    const Eye sun = from_(drawn), sunFar = from_(drawnFar);

    // The rim stays bright: what lies outside of the image is not in a shadow.
    static constexpr auto one = hand::look({{hand::keep(hand::Fixed), hand::keep(hand::Fixed), hand::Full}});
    static constexpr auto bright = hand::surface(one, kAsItIs);
    constexpr u32 kLast = device::kSunSize - 1;
    static constexpr u32 start_[2]{0, 0}, end_[2]{kLast, kLast}, inner[2]{1, 1}, outer[2]{kLast - 1, kLast - 1};
    if (kept.at) {
        const device::Target place{kept.at, device::sun().depth, device::sun().width, device::sun().height};
        if (!same) {
            sunWindow(place, start_, end_);
            mistQuad(bright);
        }
        sunWindow(place, inner, outer);
        eye(sun);
        cast(record, &kept);
    }
    if (far_.at && far_.known) {
        constexpr u32 last_ = kFarSize - 1;
        static constexpr u32 end[2]{last_, last_}, within[2]{last_ - 1, last_ - 1};
        const device::Target place{far_.at, device::sun().depth, u16(kFarSize), u16(kFarSize), device::sun().format};
        if (!sameFar) {
            sunWindow(place, start_, end);
            mistQuad(bright);
        }
        sunWindow(place, inner, within);
        eye(sunFar);
        cast(record, &far_);
    }

    // Of the image that the picture reads only that part matters which it can show: its own shadow in the sun's image.
    float least[2]{-1, -1}, most[2]{1, 1};
    for (auto& n : near_) n[0] = -1, n[1] = 1;
    for (const Entry* e = record.first; e; e = e->next) {
        if (e->kind != Kind::Camera) continue;
        const Eye& seen = *static_cast<const CameraEntry*>(e)->eye;
        if (seen.flat || seen.projection[3][2] > -0.5f) continue;
        if (gHdTry == 13) break;
        // The image serves both pictures of the step, and the first one looks from halfway: from where the eye was one
        // step ago to where it is, everything in between is in it.
        least[0] = least[1] = 1, most[0] = most[1] = -1;
        for (auto& n : near_) n[0] = 1, n[1] = -1;
        for (unsigned k = 0; k < (seen.moves ? 2u : 1u); ++k) {
        const auto (*p_)[4] = k ? seen.projectionBefore : seen.projection;
        Matrix back;
        if (!inverse(k ? seen.before : seen.view, back)) continue;
        const Matrix there = product(sun.view, back);
        const float far = 2.8f * hd_.reach, x = 1.05f * far / p_[0][0], y = 1.05f * far / p_[1][1];
        const float corner[5][3]{{0, 0, 0}, {x, y, -far}, {-x, y, -far}, {x, -y, -far}, {-x, -y, -far}};
        for (const auto& c : corner) {
            float p[3], q[3], less[3]{c[0] * 0.35f, c[1] * 0.35f, c[2] * 0.35f};
            apply(there, c, p), apply(there, less, q);
            for (unsigned n = 0; n < 2; ++n) {
                least[n] = std::min(least[n], p[n]), most[n] = std::max(most[n], p[n]);
                near_[n][0] = std::min(near_[n][0], q[n] - 0.1f), near_[n][1] = std::max(near_[n][1], q[n] + 0.1f);
            }
        }
        }
        break;
    }
    constexpr float kHalf = kSize / 2;
    u32 from[2], to[2], fromInner[2], toInner[2];
    for (unsigned n = 0; n < 2; ++n) {
        from[n] = u32(std::clamp((least[n] + 1) * kHalf - 3, 0.f, float(kLast)));
        to[n] = u32(std::clamp((most[n] + 1) * kHalf + 3, 0.f, float(kLast)));
        fromInner[n] = std::clamp<u32>(from[n], 1, kLast - 1), toInner[n] = std::clamp<u32>(to[n], 1, kLast - 1);
    }
    sunWindow(device::sun(), from, to);
    gHdSun[4] += (to[0] - from[0]) * (to[1] - from[1]) / 1024;
    const unsigned hadTriangles_ = count_.triangles, hadDraws_ = count_.draws;
    if (gHdTry == 29) {} else if (kept.at) {
        static constexpr auto copy = hand::look({{hand::keep(hand::Image0), hand::keep(hand::Image0)}});
        Surface whole = hand::surface(copy, kAsItIs);
        whole.image[0] = &kept.image;
        mistQuad(whole);
    } else mistQuad(bright);
    const u32 inside[3]{3, fromInner[1] << 16 | fromInner[0], toInner[1] << 16 | toInner[0]};
    w.run(reg::ScissorMode, inside, 3);
    eye(sun);
    for (unsigned n = 0; n < 2; ++n) {
        moment_[0].frustum.eye[2 * n][3] = -(float(fromInner[n]) / kHalf - 1);
        moment_[0].frustum.eye[2 * n + 1][3] = float(toInner[n] + 1) / kHalf - 1;
    }
    if (gHdTry != 28) cast(record, nullptr);
    gHdSun[5] += count_.triangles - hadTriangles_, gHdSun[6] += count_.draws - hadDraws_;

    cellX_ = -1;
    w.one(reg::PictureFlush, 1);
    target(device::screen());
    w.one(reg::UnitConfig, 1u << 16, 4);
    if (!again) synced();
    forget();
}

constexpr unsigned kCloseSize = 128;

void Painter::closeSun(const Record& record) {
    constexpr float kDeep = 6000, kSize = float(kCloseSize);
    isClose_ = false;
    close_.known = false;
    if (hd_.reach <= 0 || !fixed_.sun || hd_.close <= 0 || gHdTry == 43) return;
    Scenery& k = close_;
    if (!k.at) {
        k.at = device::silhouettes().color; // The last two begin the image's memory
        k.image = *fixed_.sun;
        k.image.width = k.image.height = kCloseSize;
        k.image.widthLog2 = k.image.heightLog2 = 7;
        k.image.dataSize = 4 * kCloseSize * kCloseSize;
        k.image.data = std::int32_t(static_cast<const u8*>(device::silhouettePlace()) - reinterpret_cast<const u8*>(&k.image));
    }
    Hd at = hd_;
    std::copy(hd_.person, hd_.person + 3, at.center);
    settle(k, at, hd_.close, kSize, 2);  // Always where the person is
    for (unsigned c = 0; c < 3; ++c) {
        closePlace_.m[0][c] = k.right[c] / (2 * hd_.close);
        closePlace_.m[1][c] = k.up[c] / (2 * hd_.close);
        closePlace_.m[2][c] = k.way[c] / (2 * kDeep);
    }
    closePlace_.m[0][3] = 0.5f - k.x / (2 * hd_.close), closePlace_.m[1][3] = 0.5f - k.y / (2 * hd_.close), closePlace_.m[2][3] = 0.5f - k.z / (2 * kDeep);
    Eye sun{};
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 4; ++c) sun.view.m[r][c] = r == 2 ? -closePlace_.m[2][c] : 2 * closePlace_.m[r][c] - (c == 3 ? 1.f : 0.f);
    for (unsigned n = 0; n < 4; ++n) sun.projection[n][n] = 1;
    sun.before = sun.view, sun.moves = true;
    std::memcpy(sun.projectionBefore, sun.projection, sizeof sun.projection);
    closePlace_.m[2][3] -= 2 * (2 * hd_.close / kSize) / (2 * kDeep);

    static constexpr auto one = hand::look({{hand::keep(hand::Fixed), hand::keep(hand::Fixed), hand::Full}});
    static constexpr auto bright = hand::surface(one, kAsItIs);
    constexpr u32 last = kCloseSize - 1;
    static constexpr u32 start_[2]{0, 0}, end_[2]{last, last}, inner[2]{1, 1}, outer[2]{last - 1, last - 1};
    const device::Target place{k.at, device::sun().depth, u16(kCloseSize), u16(kCloseSize), device::sun().format};
    cellX_ = 0;
    sunWindow(place, start_, end_);
    mistQuad(bright);
    sunWindow(place, inner, outer);
    closing_ = true;
    eye(sun);
    casting_ = true;
    for (auto& n : near_) n[0] = -1.1f, n[1] = 1.1f;
    bool small = false;
    for (const Entry* e = record.first; e && e->kind != Kind::Brighten; e = e->next) {
        if (e->kind == Kind::Silhouette) small = static_cast<const SilhouetteEntry*>(e)->number < kSilhouettes;
        if (small || (e->kind != Kind::Mesh && e->kind != Kind::Copies)) continue;
        const auto& m = *static_cast<const MeshEntry*>(e);
        const PixelState& p = m.surface->pixel;
        if (m.pose->eye || p.blend != kCover || !(p.depth & kWriteDepth) || !(p.depth & kWriteColor)) continue;
        if (!w_->room(4 * (kSurfaceRoom + kGroupRoom))) { count_.overflow = true; break; }
        bothSides_ = m.pose->still;
        if (e->kind == Kind::Copies) { copies(m); continue; }
        const auto* base = reinterpret_cast<const u8*>(m.model);
        const Shape& s = reinterpret_cast<const Shape*>(base + m.model->shapes)[m.shape];
        if (s.flags & ShapeSkin) {   // Without a box: a person further away than two of them stand
            const Matrix& joint = m.pose->now[reinterpret_cast<const u16*>(base + m.model->matrixTable)[reinterpret_cast<const Group*>(base + m.model->groups)[s.firstGroup].firstMatrix]];
            const float foot[3]{joint.m[0][3], joint.m[1][3], joint.m[2][3]};
            float there[3];
            apply(sun.view, foot, there);
            if (std::fabs(there[0]) > 2 || std::fabs(there[1]) > 2) continue;
        }
        mesh(m);
    }
    casting_ = closing_ = false;
    cellX_ = -1;
    k.known = true;
    w_->one(reg::PictureFlush, 1);
    target(device::screen());
    w_->one(reg::UnitConfig, 1u << 16, 4);
    last_ = nullptr;
}

bool Painter::isClose(const MeshEntry& e) const {
    if (!close_.known || e.pose->eye) return false;
    const auto* base = reinterpret_cast<const u8*>(e.model);
    const Shape& s = reinterpret_cast<const Shape*>(base + e.model->shapes)[e.shape];
    const Matrix& m = e.pose->now[reinterpret_cast<const u16*>(base + e.model->matrixTable)[reinterpret_cast<const Group*>(base + e.model->groups)[s.firstGroup].firstMatrix]];
    const bool boxed = !(s.flags & ShapeSkin) && s.groupCount == 1 && (s.extent[0] > 0 || s.extent[1] > 0 || s.extent[2] > 0);
    float at[3]{m.m[0][3], m.m[1][3], m.m[2][3]}, wide[3]{}, there[3];
    if (boxed) {
        apply(m, s.origin, at);
        for (unsigned i = 0; i < 3; ++i) wide[i] = std::fabs(m.m[i][0]) * s.extent[0] + std::fabs(m.m[i][1]) * s.extent[1] + std::fabs(m.m[i][2]) * s.extent[2];
    }
    apply(closePlace_, at, there);
    for (unsigned r = 0; r < 2; ++r) {
        const float half = boxed ? std::fabs(closePlace_.m[r][0]) * wide[0] + std::fabs(closePlace_.m[r][1]) * wide[1] + std::fabs(closePlace_.m[r][2]) * wide[2] + 0.02f : 0.25f;
        if (std::fabs(there[r] - 0.5f) + half > 0.5f) return false;
    }
    return true;
}

// Out of the lamp's reach.
bool Painter::dark(const Matrix& m, const float* center, const float* extent) const {
    float at[3], away = 0;
    apply(m, center, at);
    for (unsigned i = 0; i < 3; ++i) {
        const float d = std::fabs(at[i] - lampPlace_[0][i]) - std::fabs(m.m[i][0]) * extent[0] - std::fabs(m.m[i][1]) * extent[1] - std::fabs(m.m[i][2]) * extent[2];
        if (d > 0) away += d * d;
    }
    return away >= lamp_->reach * lamp_->reach;
}

// The light of the lamps near a mesh that was just drawn: its image once more for each, added where it is still seen.
void Painter::lamps(const MeshEntry& e) {
    const Surface& s = *e.surface;
    if (cellX_ >= 0 || e.pose->eye || s.pixel.blend != kCover || !(s.pixel.depth & kWriteDepth) || !(s.pixel.depth & kWriteColor)) return;
    const Look& l = *s.look;
    bool image = false;
    for (unsigned u = 0; u < 3; ++u)
        image |= l.unit[u] < U_FogRamp && (l.coordinate[u].generator == Generator::Texture0 || l.coordinate[u].generator == Generator::Texture1) && s.image[u];
    if (!image) return;
    for (unsigned n = 0; n < hd_.lamps; ++n) {
        lamp_ = &hd_.lamp[n];
        for (unsigned k = 0; k < 2; ++k) apply(moment_[k < moments_ ? k : 0].view, lamp_->place, lampPlace_[k]);
        mesh(e);
    }
    lamp_ = nullptr;
    last_ = nullptr;
}

void Painter::lampLight(const Surface& s, const float* step) {
    using namespace hand;
    static constexpr auto light = [] {
        Look l = raster(look({{times(Image0, hand::Fixed), times(Image1, Image2), K0},
                              {times(Before, alphaOf(Before)), keep(Before)},
                              {times(Before, inverse(alphaOf(Raster))), keep(Before)}}), Nothing, Nothing);
        l.flags |= LookFogInPrimary;
        return l;
    }();
    // Light is added as light, not as colour: what is bright already takes less of it.
    static constexpr native::PixelState over{native::alphaWord(Compare::Always, 0), native::kBlending, native::blendWord(Factor::OneMinusDestination, Factor::One), 0,
                                             native::depthWord(Compare::Equal, kWriteColor), 0};
    unsigned from = 0;
    const auto good = [&](unsigned u) {
        const Generator g = s.look->coordinate[u].generator;
        return s.look->unit[u] < U_FogRamp && (g == Generator::Texture0 || g == Generator::Texture1) && s.image[u];
    };
    while (from < 2 && !good(from)) ++from;
    Look own = light;
    own.coordinate[0].generator = s.look->coordinate[from].generator;
    Surface lit = hand::surface(own, over);
    lit.pixel.cull = s.pixel.cull;
    lit.look = &own;
    lit.image[0] = s.image[from], lit.texture[0] = s.texture[from];
    lit.fogStart = s.fogStart, lit.fogEnd = s.fogEnd, lit.fogRound = s.fogRound;
    for (unsigned i = 0; i < 4; ++i) lit.colors.konst[0][i] = lamp_->light[i];
    const Hd::Lamp* const lamp = lamp_;
    lamp_ = nullptr, lampUnits_ = true, last_ = nullptr;
    surface(lit, step, false);
    const float size = 0.5f / lamp->reach;
    float rows[2][6][4]{};
    for (unsigned k = 0; k < moments_; ++k) {
        for (unsigned i = 0; i < 3; ++i) {
            float* const row = rows[k][i < 2 ? i : 3];
            row[i] = size, row[3] = 0.5f - lampPlace_[k][i] * size;
        }
        rows[k][4][3] = 0.5f;
    }
    uniforms(R_Texture + 3, 5, rows[0], moments_ == 2 ? rows[1] : nullptr);
    lamp_ = lamp, lampUnits_ = false, last_ = nullptr;
}

constexpr float kOutside = 1.6f;      // Pixels of the sun's image

// Further from the eye than the shadows of plants and persons are looked for, and not wholly inside the near image.
bool Painter::isAfar(const Matrix& m, const float* center, const float* extent) const {
    float at[3], there[3];
    apply(m, center, at);
    const float round = std::sqrt(extent[0] * extent[0] + extent[1] * extent[1] + extent[2] * extent[2]);
    if (std::sqrt(at[0] * at[0] + at[1] * at[1] + at[2] * at[2]) - round < 1000) return false;
    apply(sunFront_[0], at, there);
    const float rim = round / (2 * hd_.reach);
    return there[0] < rim || there[0] > 1 - rim || there[1] < rim || there[1] > 1 - rim;
}

void Painter::sunFrom(bool afar) {
    if (afar == sunAfar_) return;
    sunAfar_ = afar;
    image(0, afar ? far_.shade : actor_ && scenery_.at ? scenery_.shade : *fixed_.sun, 2);
    if (newImage_) w_->one(reg::UnitConfig, 1u << 16, 4);
    newImage_ = false;
    const Matrix* const m = afar ? farFront_ : sunFront_;
    uniforms(R_Texture, 3, m[0].m, moments_ == 2 ? m[1].m : nullptr);
}

void Painter::surface(const Surface& s, const float* step, bool byHand) {
    if (casting_) return caster(s, step);
    if (lamp_) return lampLight(s, step);
    const bool shines = hd_.gain > 0 || hd_.reach > 0;
    const bool sunlit = s.sunlit && hd_.reach > 0 && fixed_.sun && cellX_ < 0;
    const bool short_ = byHand && !(shines && s.pixel.blend == kCover) && !sunlit && plain(s);
    if (last_ == &s && plain_ == short_ && lastStep_[0] == step[0] && lastStep_[1] == step[1]) return;
    last_ = &s;
    plain_ = short_;
    lastStep_[0] = step[0], lastStep_[1] = step[1];
    Words& w = *w_;
    Noted hd;
    const bool noted = shines && noteLight(s, hd);
    picked_ = noted && hd.inVertex && !hd.holes;
    if (gHdTry == 9) gHdGain = hd_.gain;
    if (gHdTry == 9 && cellX_ < 0 && s.pixel.blend == kCover && s.pixel.depth & kWriteColor && !(noted && hd.sun) && gHdCount < 32) {
        unsigned i = 0;
        while (i < gHdCount && std::memcmp(&gHdLook[i], s.look, sizeof(Look))) ++i;
        if (i == gHdCount) gHdLook[i] = *s.look, gHdLooks[i] = s, gHdKind[i] = noted, ++gHdCount;
    }
    Look own;
    if (sunlit) {                    // Unit 0 compares depths: its image goes to unit 1. The alpha times the sun's light
        own = *s.look;
        own.unit[1] = own.unit[0], own.coordinate[1] = own.coordinate[0], own.unit[0] = U_None;
        for (unsigned i = 0; i < own.stageCount; ++i)
            for (unsigned shift = 0; shift < 28; shift += shift == 8 ? 8 : 4)
                if ((own.stage[i].source >> shift & 15) == 3) own.stage[i].source += 1u << shift;
        LookStage& sun = own.stage[own.stageCount++];
        sun = {};
        sun.source = 15 | (15u | 3u << 4) << 16;
        sun.combiner = 1u << 16;
    }
    if (actor_ && cellX_ < 0) ++gHdEdge[noted];
    const bool rounded = noted && actor_ && cellX_ < 0 && s.channel[0] & ChannelLit && roundLight(hd), edged = rounded && edgeLight(hd);
    const Look& look = sunlit ? own : noted ? hd.look : *s.look;
    std::uint8_t v[P_Count];
    parametersOf(look, s.colors, v);
    if (noted) {
        const float whole_ = hd.holes ? 127.5f : 255.f;
        for (unsigned c = 0; c < 3; ++c) {
            // What the sun does not reach: a ground has the light of the air there, persons and things their shadow colour.
            v[P_Shade + c] = actor_ ? u8(v[hd.dark + c] * (whole_ / 255)) : u8(hd_.shade[c] * whole_);
            if (hd.share) v[P_Dim + c] = u8(std::max(int(v[P_Konst + c]) - int(v[P_Shade + c]), 0));
            // Without room for the whole sum: what a wall has where half of the light reaches it.
            else if (hd.sun && hd.inVertex) v[P_Shade + c] = u8(0.6f * v[P_Shade + c] + 0.4f * v[(hd.holes ? hd.dim : look.low[0]) + c] * (whole_ / 255));
            if (!hd.holes) continue;
            v[P_Dim + c] = v[hd.dim + c] / 2;
            v[P_Bright + c] = u8(std::min(255.f, float(v[P_Konst + c]) * (1 + hd_.gain) / 2));
        }
        Surface bright = s;
        if (!hd.holes) {
            bright.pixel.blend = native::kNoBlend;
            bright.pixel.alphaTest = native::alphaWord(Compare::Always, 0);
        }
        if (!s.overMask) bright.pixel.depth |= kWriteAlpha;
        pixels(bright);
    } else if (hd_.gain > 0 && cellX_ < 0 && !s.overMask && s.pixel.blend == kCover && s.pixel.depth & kWriteColor) {
        // Opaque without a mix of its own: no light beyond its colour. Leaves and fences need their alpha for the test,
        // so what is left of it takes an even share (the constant of start()).
        Surface plainOne = s;
        const Look& l = look;
        if (s.pixel.alphaTest & 1 && s.pixel.alphaTest != native::alphaWord(Compare::Always, 0) && l.low[1] == P_Color + 1 && l.high[1] == P_Konst + 1)
            plainOne.pixel.blend = 0x00010000u | kConstantAlpha << 24;
        plainOne.pixel.depth |= kWriteAlpha;
        pixels(plainOne);
    } else if (hd_.gain > 0 && cellX_ < 0 && !s.overMask && s.pixel.blend == kMixed && !(s.pixel.depth & kWriteAlpha)) {
        // What lies over a lit thing hides its light, too.
        Surface over = s;
        over.pixel.blend = native::blendWord(Factor::SourceAlpha, Factor::OneMinusSourceAlpha, Factor::Zero, Factor::OneMinusSourceAlpha);
        over.pixel.depth |= kWriteAlpha;
        pixels(over);
    } else pixels(s);
    const u8 gain = u8(hd_.gain * 255);

    // ---- Images and coordinates
    u32 bools = 0, units = 0, grey = 0;
    measures_ = false;
    for (unsigned u = 0; u < 3; ++u) {
        measured_[u].rows = 0;
        if (look.unit[u] == U_None) continue;
        if (lampUnits_ && u) {       // From the place in front of the eye
            image(u, *fixed_.lamp, 0);
            units |= 1u << u;
            bools |= 7 * (S_Unit0 << 3 * u);
            continue;
        }
        const LookCoordinate& c = look.coordinate[u];
        const bool ramp = look.unit[u] == U_FogRamp;
        const unsigned from_ = sunlit ? 0 : noted ? hd.from[u] : u;
        const Image& t = imageOf(s, from_, ramp);
        const bool divided = c.projective && u == 0;
        image(u, t, divided ? 3 : 0);
        units |= 1u << u;
        if (t.format == PixelFormat::L8 || t.format == PixelFormat::L4) grey |= 1u << u;
        if (plain_) continue;

        const float sx = t.flags & ImageWholeS ? 1.f : float(t.width) / float(1u << (t.widthLog2 + t.halved));
        const float sy = t.flags & ImageWholeT ? 1.f : float(t.height) / float(1u << (t.heightLog2 + t.halved));
        float rows[2][4]{};
        const auto (*m)[4] = s.texture[from_] ? s.texture[from_]->m : kUnit.m;
        u32 from = 0;
        switch (ramp ? Generator::Fog : c.generator) {
        case Generator::Texture0:
        case Generator::Texture1: {
            const unsigned n = c.generator == Generator::Texture1;
            const Image* own = s.image[from_];
            const Cover* cover = own && own->flags & ImageFrame ? &covers_[own->picture] : nullptr;
            for (unsigned r = 0; r < 2; ++r) {
                const unsigned q = cover ? 1 - r : r;
                const float size = cover ? (r ? cover->v1 : cover->u1) : r ? sy : sx;
                rows[r][0] = m[q][0] * step[n] * size, rows[r][1] = m[q][1] * step[n] * size;
                rows[r][3] = (m[q][2] + m[q][3]) * size + (cover ? (r ? cover->v0 : cover->u0) : 0.f);
            }
            from = n ? 3 : 1;
            break;
        }
        case Generator::Position:
        case Generator::Normal: // Its rows depend on the mesh's matrices: measured()
            measured_[u] = {u8(divided ? 3 : 2), c.generator == Generator::Normal, {sx, sy, 1}, u8(from_)};
            measures_ = true;
            continue;
        case Generator::Fog: // From the middle of the first texel to the middle of the last one
            rows[0][0] = 255.f / 256, rows[0][3] = 0.5f / 256, rows[1][3] = 0.5f;
            from = 4;
            break;
        case Generator::Light:
            rows[0][0] = sx, rows[1][1] = sy;
            break;
        default: break;
        }
        bools |= from * (S_Unit0 << 3 * u);
        uniforms(R_Texture + 3 * u, 2, rows);
    }
    sunny_ = noted && hd.sun;
    if (noted && hd.sun) {           // Its coordinates start from the place in front of the eye
        image(0, isClose_ ? close_.image : actor_ && scenery_.at ? scenery_.shade : *fixed_.sun, 2);
        units |= 1;
        bools |= 7 * S_Unit0;
        const Matrix* const front = isClose_ ? closeFront_ : sunFront_;
        uniforms(R_Texture, 3, front[0].m, moments_ == 2 ? front[1].m : nullptr);
    } else if (sunlit) {             // The ground that is seen may lie a little lower than the one that is drawn here
        image(0, *fixed_.sun, 2);
        units |= 1;
        bools |= 7 * S_Unit0;
        Matrix nearer[2]{sunFront_[0], sunFront_[1]};
        for (Matrix& m : nearer) m.m[2][3] -= 0.0012f;
        uniforms(R_Texture, 3, nearer[0].m, moments_ == 2 ? nearer[1].m : nullptr);
    }
    // The units go on with what they kept of the image before, now and then: brows turned grey for a picture.
    if (newImage_ && gHdTry != 21) w.one(reg::UnitConfig, 1u << 16, 4);
    newImage_ = false;
    set(reg::UnitConfig, units | 1u << 12, units_, 0xB);

    // ---- Stages
    for (unsigned i = 0; i < 6; ++i) {
        u32 x[5];
        if (i < look.stageCount) {
            const LookStage& t = look.stage[i];
            x[0] = t.source;
            x[1] = grey ? greyOperand(t.source, t.operand, grey) : t.operand;
            x[2] = t.combiner;
            x[3] = u32(v[t.constant[0]]) | u32(v[t.constant[1]]) << 8 | u32(v[t.constant[2]]) << 16 | u32(v[t.constant[3]]) << 24;
            x[4] = t.scale;
            if (noted && (hd.share || !hd.inVertex) && !hd.holes && i == hd.at) x[3] = (x[3] & 0xFFFFFF) | u32(gain) << 24;
        } else std::copy(kIdle, kIdle + 5, x);
        u32* kept = stage_[i];
        unsigned first = 5, last = 0;
        for (unsigned k = 0; k < 5; ++k)
            if (x[k] != kept[k]) first = std::min(first, k), last = k, kept[k] = x[k];
        if (first <= last) w.run(reg::kStage[i] + first, x + first, last - first + 1);
    }
    set(reg::CombinerBuffer, u32(look.bufferUpdate & 15) << 8 | u32(look.bufferUpdate >> 4) << 12, buffer_, 7);
    set(reg::CombinerBufferColor, u32(v[look.bufferColor[0]]) | u32(v[look.bufferColor[1]]) << 8 | u32(v[look.bufferColor[2]]) << 16 | u32(v[look.bufferColor[3]]) << 24, bufferColor_);

    // ---- The colour of the vertices
    float rows[R_Pick - R_Fog][4]{};
    const auto row = [&](unsigned r) -> float* { return rows[r - R_Fog]; };
    if (s.fogEnd > s.fogStart) fog(s, row(R_Fog), 0);
    if (look.flags & LookFogInPrimary) bools |= S_FogInAlpha;
    float pick[4][4]{};
    bool raster = false, mixed = false;
    for (unsigned c = 0; c < 4; ++c) {
        const float low = kShare[v[look.low[c]]], high = kShare[v[look.high[c]]];
        const unsigned from = look.select[c];
        if (from == 4) { row(R_Low)[c] = high; continue; }
        row(R_Low)[c] = low;
        row(R_Slope)[c] = pick[c][from & 3] = high - low;
        if (high != low) raster = true, mixed |= from != c;
    }
    if (picked_) {
        row(R_Low)[3] = 0;
        std::fill(pick[3], pick[3] + 4, 0.f);
        row(R_Slope)[3] = pick[3][look.select[1] & 3] = hd.share ? 1 : hd_.gain;
        raster = mixed = true;
    }
    float around[2][3][4]{};
    if (rounded) {
        for (unsigned c = 0; c < (edged ? 4u : 3u); ++c) row(R_Low)[c] = 0, std::fill(pick[c], pick[c] + 4, 0.f);
        for (unsigned k = 0; k < 2; ++k) {
            const auto& view = moment_[k < moments_ ? k : 0].view.m;
            for (unsigned c = 0; c < 3; ++c) {
                const float share = kShare[v[hd.dark + c]];
                around[k][0][c] = view[c][1];
                around[k][1][c] = share * share;
                around[k][2][c] = share * share * hd_.round[c];
            }
            // By 1 - cos: close to its power of 2.3
            if (edged) around[k][1][3] = hd_.edge, around[k][2][3] = 1.7f * hd_.edge;
        }
        raster = mixed = true;
    }
    const bool shades = look.coordinate[0].generator == Generator::Light || look.coordinate[1].generator == Generator::Light || look.coordinate[2].generator == Generator::Light;
    unsigned count = R_MaterialFixed - R_Fog, lights = 0;
    if (raster || shades) {
        for (unsigned c = 0; c < 4; ++c) {
            const u32 channel = s.channel[c == 3];
            if (channel & ChannelVertexMaterial) row(R_MaterialVertex)[c] = 1.f / 255;
            else row(R_MaterialFixed)[c] = kShare[s.colors.material[c]];
        }
        count = R_Ambient - R_Fog;
        const u32 lit = (s.channel[0] | s.channel[1]) & ChannelLit;
        if (lit) {
            bools |= S_Lit | S_Normals;
            unsigned last = 0;
            for (unsigned c = 0; c < 4; ++c) row(R_Ambient)[c] = s.channel[c == 3] & ChannelLit ? kShare[s.colors.ambient[c]] : 1.f;
            for (unsigned n = 0; n < 2; ++n) {
                float* place = row(R_LightPlace0 + 2 * n);
                float* color = row(R_LightColor0 + 2 * n);
                place[1] = 1; // A light that is not there still needs a direction
                const u32 bit = ChannelLit | ChannelLight0 << n;
                const bool rgb = (s.channel[0] & bit) == bit, alpha = (s.channel[1] & bit) == bit;
                const Light* light = s.light[n];
                if (!light || (!rgb && !alpha)) continue;
                last = n;
                apply(moment_[0].view, light->place, place);
                lights |= 1u << n;
                for (unsigned c = 0; c < 3; ++c) color[c] = rgb ? light->color[c] : 0.f;
                color[3] = alpha ? light->color[3] : 0.f;
            }
            if (last) bools |= S_SecondLight;
            count = (last ? R_LightPlace1 + 2 : R_LightPlace0 + 2) - R_Fog;
        }
        if (mixed) {
            bools |= S_Picks;
            uniforms(R_Pick, 4, pick);
            if (lit) uniforms(R_Around, 3, around[0], moments_ == 2 ? around[1] : nullptr);
        }
    }
    row(R_LightPlace1)[3] = 0;
    if (noted && hd.sun) {
        bools |= S_Normals;
        row(R_LightPlace1)[3] = isClose_ ? kOutside * 2 * hd_.close / float(kCloseSize) : kOutside * 2 * hd_.reach / float(device::kSunSize);
    }
    const bool round = s.fogEnd > s.fogStart && s.fogRound;
    if (count <= R_LightPlace1 - R_Fog) uniforms(R_LightPlace1, 1, &rows[R_LightPlace1 - R_Fog]);
    if (moments_ == 2 && (lights || round)) {
        float others[R_Pick - R_Fog][4];
        std::memcpy(others, rows, count * sizeof rows[0]);
        if (round) fog(s, others[0], 1);
        for (unsigned n = 0; n < 2; ++n)
            if (lights >> n & 1) apply(moment_[1].view, s.light[n]->place, others[R_LightPlace0 + 2 * n - R_Fog]);
        uniforms(R_Fog, count, rows, others);
    } else uniforms(R_Fog, count, rows);
    if (plain_) coordinatesByHand(s, step);
    else switches_ = bools;
}

// The matrices of coordinates made from places and normals. As on the disc they start from the vertex as it is in
// the file and follow one joint, the material's. Models the original bent itself (Pose::bent) start from the bent
// vertex, which the vertex program has in front of the eye.
void Painter::measured(const Surface& s, const Pose& pose, unsigned joint, const float* origin) {
    for (unsigned u = 0; u < 3; ++u) {
        const Unit& unit = measured_[u];
        if (!unit.rows) continue;
        const bool world = s.worldTextures >> unit.from & 1;
        const auto& t = s.texture[unit.from] ? s.texture[unit.from]->m : kUnit.m;
        const Image* img = s.image[unit.from];
        const Cover* cover = img && (img->flags & ImageFrame) ? &covers_[img->picture] : nullptr;
        Front spare;
        u8 state = 0;
        const Front* front = pose.bent || (world && !pose.eye) ? nullptr : inFront(pose, joint, spare, state);
        float rows[2][3][4];
        for (unsigned k = 0; k < moments_; ++k) {
            Matrix own;
            const Matrix* from = &kUnit;
            if (pose.bent) from = world ? &moment_[k].back : &kUnit;
            else if (!front) own = inWorld(pose, joint, k), from = &own;
            else if (from = &front->m[k && state & Differs]; world) own = product(moment_[k].back, *from), from = &own;
            const auto& m = from->m;
            float raw[3][4];
            for (unsigned r = 0; r < unit.rows; ++r) {
                float* const to = cover ? raw[r] : rows[k][r];
                const float sz = cover ? 1.f : unit.size[r];
                const float x = t[r][0] * sz, y = t[r][1] * sz, z = t[r][2] * sz;
                for (unsigned c = 0; c < 4; ++c) to[c] = x * m[0][c] + y * m[1][c] + z * m[2][c];
                if (unit.normal) to[3] = 0;
                else if (!pose.bent) to[3] += to[0] * origin[0] + to[1] * origin[1] + to[2] * origin[2];
                to[3] += t[r][3] * sz;
            }
            if (cover) {
                // Map GC framebuffer UVs (s, t) into the 90-degree rotated 3DS copy texture:
                // u = u0 + u1 * t, v = v0 + v1 * s (with projective Q preserved when unit.rows == 3).
                if (unit.rows == 3) {
                    for (unsigned c = 0; c < 4; ++c) {
                        rows[k][0][c] = cover->u1 * raw[1][c] + cover->u0 * raw[2][c];
                        rows[k][1][c] = cover->v1 * raw[0][c] + cover->v0 * raw[2][c];
                        rows[k][2][c] = raw[2][c];
                    }
                } else {
                    for (unsigned c = 0; c < 4; ++c) {
                        rows[k][0][c] = cover->u1 * raw[1][c];
                        rows[k][1][c] = cover->v1 * raw[0][c];
                    }
                    rows[k][0][3] += cover->u0;
                    rows[k][1][3] += cover->v0;
                }
            }
        }
        uniforms(R_Texture + 3 * u, unit.rows, rows[0], moments_ == 2 ? rows[1] : nullptr);
        const u32 bits = pose.bent ? (unit.normal ? 5 : 7) : (unit.normal ? 6 : 2);
        switches_ = (switches_ & ~(7u * (S_Unit0 << 3 * u))) | bits * (S_Unit0 << 3 * u);
        if (pose.bent && unit.normal) switches_ |= S_Normals;
    }
}

void Painter::switches(bool odd) {
    // Stretched normals and the measured coordinates are known only at this point.
    const u32 flags = switches_ | (odd && !plain_ && switches_ & S_Normals ? u32(S_Stretched) : 0u);
    const u32 program = plain_ ? fixed_.entry[1] : sceneEntry(flags, units_, fixed_.entry[0]);
    set(reg::VertexEntry, program, entry_);
    set(reg::Bools, 0x7FFF0000 | flags, bools_);
}

Painter::MeshPlace Painter::placeOf(const Shape& s, const u8* base) {
    return {video_.mesh(base + s.vertices, s.vertexCount * s.stride), video_.mesh(base + s.indices, s.indexCount * 2)};
}

void Painter::vertices(u32 at, u32 flags, unsigned stride, const void* normals) {
    const u32 place = at - kVideoMemory;
    const u32 key = flags | u32(stride) << 16 | (normals ? 1u << 31 : 0);
    if (normals) {
        // A second loader supplies signed 1.14 XYZ and a zero matrix index.
        const u32 extra[3]{device::physical(normals) - kVideoMemory, 1, 8u << 16 | 1u << 28};
        w_->run(reg::VertexBuffer0 + 3, extra, 3);
    } else if (format_ >> 31) {
        static constexpr u32 off[3]{};
        w_->run(reg::VertexBuffer0 + 3, off, 3);
    }
    if (key == format_) {
        w_->one(reg::VertexBuffer0, place);
        return;
    }
    format_ = key;
    // Slots: position, normal with the matrix, two coordinates, colour. A slot the mesh does not have is fixed.
    enum : u32 { Byte = 1, Short = 2, Float = 3 };
    u32 formats = Float | 2 << 2, missing = 0, order = 0, parts = 1;
    const auto slot = [&](unsigned n, bool there, u32 type, unsigned size) {
        if (!there) { missing |= 1u << n; return; }
        formats |= (type | (size - 1) << 2) << 4 * n;
        order |= n << 4 * parts++;
    };
    if (normals) formats |= (Short | 3u << 2) << 4;
    else slot(1, flags & (ShapeNormal | ShapeSkin | ShapeMovement), Short, 4);
    slot(2, flags & ShapeTexture0, flags & ShapeTexture0Float ? Float : Short, 2);
    slot(3, flags & ShapeTexture1, flags & ShapeTexture1Float ? Float : Short, 2);
    slot(4, flags & ShapeColor, Byte, 4);
    const u32 format[2]{formats, missing << 16 | 4u << 28};
    w_->run(reg::VertexFormatLow, format, 2);
    // The GPU keeps these values where it puts those of a vertex: a mesh that has the slot leaves its last one there.
    // Azahar does not do that.
    const u32 buffer[3]{place, order, u32(stride) << 16 | parts << 28};
    w_->run(reg::VertexBuffer0, buffer, 3);
    constants(missing);
}

void Painter::palette(const Front* const* m, unsigned count, bool differs) {
    const float (*rows[kGroupMatrices])[4];
    if (differs) {
        sync();
        for (unsigned i = 0; i < count; ++i) rows[i] = m[i]->m[1].m;
        other_->matrices(R_Palette, count, rows);
    }
    for (unsigned i = 0; i < count; ++i) rows[i] = m[i]->m[0].m;
    w_->matrices(R_Palette, count, rows);
    if (differs) synced();
}

void Painter::indexed(u32 at, u32 count, bool strip) {
    if (!count) return;
    constexpr auto h = [](unsigned r, unsigned mask = 15) { return u32(mask << 16 | r); };
    const u32 words[]{
        strip ? 0x100u : 0x300u, h(reg::PrimitiveConfig, 2),
        1, h(reg::PrimitiveRestart),
        0x80000000u | (at - kVideoMemory), h(reg::IndexBuffer),
        count, h(reg::VertexCount),
        0, h(reg::FirstVertex),
        strip ? 0u : 0x100u, h(reg::GeometryConfig, 2),
        strip ? 0u : 0x100u, h(reg::GeometryConfig2, 2),
        0, h(reg::StartDraw, 1),
        1, h(reg::DrawElements),
        1, h(reg::StartDraw, 1),
        0, h(reg::GeometryConfig, 2),
        0, h(reg::GeometryConfig2, 2),
        1, h(reg::VertexFunction),
        0, h(reg::PrimitiveConfig, 8),
        0, h(reg::PrimitiveConfig, 8),
    };
    w_->copy(words, std::size(words));
    ++count_.draws;
    count_.triangles += strip ? count - 2 : count / 3;
}

void Painter::arrays(unsigned primitive, u32 count) {
    if (!count) return;
    constexpr auto h = [](unsigned r, unsigned mask = 15) { return u32(mask << 16 | r); };
    const u32 words[]{
        primitive, h(reg::PrimitiveConfig, 2),
        1, h(reg::PrimitiveRestart),
        0x80000000u, h(reg::IndexBuffer),
        count, h(reg::VertexCount),
        0, h(reg::FirstVertex),
        1, h(reg::GeometryConfig2, 1),
        0, h(reg::StartDraw, 1),
        1, h(reg::DrawArrays),
        1, h(reg::StartDraw, 1),
        0, h(reg::GeometryConfig2, 1),
        1, h(reg::VertexFunction),
    };
    w_->copy(words, std::size(words));
    ++count_.draws;
    count_.triangles += primitive ? count - 2 : count / 3;
}

bool Painter::outside(const float (&planes)[6][4], const float* c, const float* e) const {
    for (const auto& p : planes)
        if (p[0] * c[0] + p[1] * c[1] + p[2] * c[2] + p[3] + std::fabs(p[0]) * e[0] + std::fabs(p[1]) * e[1] + std::fabs(p[2]) * e[2] < 0) return true;
    return false;
}

void Painter::mesh(const MeshEntry& e) {
    const auto* base = reinterpret_cast<const u8*>(e.model);
    const Shape& s = reinterpret_cast<const Shape*>(base + e.model->shapes)[e.shape];
    if (!s.indexCount) return;
    const Surface& look = *e.surface;
    // A zero source alpha preserves the destination. Never skip depth or
    // stencil writers. Case 8614 can still request the unoptimized path.
    if (gHdTry != 50 && cellX_ < 0 && look.pixel.blend == kMixed && look.pixel.operation == kBlending &&
        !(look.pixel.depth & (kWriteDepth | kWriteAlpha)) && look.marks == Marks::None &&
        emptyAlphaMask(*look.look, look.colors)) return;
    const Pose& pose = *e.pose;
    const auto* group = reinterpret_cast<const Group*>(base + e.model->groups) + s.firstGroup;
    const auto* table = reinterpret_cast<const u16*>(base + e.model->matrixTable);
    motion(false);

    if (s.flags & ShapeSkin) {
        if (lamp_) return;           // Characters have the lamp in their own light
        surface(look, s.textureStep, false);
        if (measures_) measured(look, pose, s.joint, s.origin);
        const MeshPlace place = placeOf(s, base);
        vertices(place.vertices, s.flags, s.stride);
        for (unsigned g = 0; g < s.groupCount; ++g) {
            if (!w_->room(kGroupRoom)) { count_.overflow = true; return; }
            Front spare[kGroupMatrices];
            const Front* m[kGroupMatrices];
            u8 state = 0;
            for (unsigned k = 0; k < group[g].matrixCount; ++k) m[k] = inFront(pose, table[group[g].firstMatrix + k], spare[k], state);
            switches(state & Odd);
            palette(m, group[g].matrixCount, state & Differs);
            indexed(place.indices + 2 * group[g].firstIndex, group[g].indexCount, false);
        }
        return;
    }
    bool ready = false;
    MeshPlace place{};
    for (unsigned g = 0; g < s.groupCount; ++g) {
        Front f;
        u8 state = 0;
        if (const Front* made = inFront(pose, table[group[g].firstMatrix], f, state); made != &f) {
            f.m[0] = made->m[0];
            if (state & Differs) f.m[1] = made->m[1];
        }
        const unsigned moments = state & Differs ? 2 : 1;
        bool odd = state & Odd;
        if (s.matrixKind) odd = false;
        for (unsigned k = 0; k < moments; ++k) {
            Matrix& m = f.m[k];
            if (s.matrixKind) faceEye(s.matrixKind, m), odd |= uneven(m);
            float origin[3];
            apply(m, s.origin, origin);
            for (unsigned i = 0; i < 3; ++i) m.m[i][3] = origin[i];
        }
        // A picture that shows nothing of it has no planes; `seen` has a bit for each that may.
        Frustum::Planes planes[2];
        const bool boxed = s.groupCount == 1 && (s.extent[0] > 0 || s.extent[1] > 0 || s.extent[2] > 0);
        unsigned seen = 0;
        if (boxed) {
            for (unsigned k = 0; k < moments_; ++k)
                if (!moment_[k].frustum.rejects(f.m[k < moments ? k : 0].m, s.extent, planes[k])) seen |= 1u << k;
#ifdef WW_CHECK_PAIRS
            if (check == Check::Everything) seen = 4;
#endif
            if (!seen) {
                count_.culled += s.indexCount / 3;
                return;
            }
        }
        static constexpr float kMiddle[3]{};
        if (lamp_ && (!boxed || dark(f.m[0], kMiddle, s.extent))) return;
        if (!w_->room(kGroupRoom + (lamp_ ? kSurfaceRoom : 0))) { count_.overflow = true; return; }
        if (!ready) {
            surface(look, s.textureStep, false);
            if (measures_) measured(look, pose, s.joint, s.origin);
            place = placeOf(s, base);
            const void* normals = sunny_ && !casting_ && !lamp_ && pose.still && pose.shadowNormals
                ? pose.shadowNormals[e.shape] : nullptr;
            vertices(place.vertices, s.flags, s.stride, normals);
            ready = true;
        }
        switches(odd);
        const Front* one = &f;
        palette(&one, 1, moments == 2);
        const bool two = sunny_ && boxed && !casting_ && !lamp_ && far_.known && !isClose_ && gHdTry != 27;
        if (!s.clusterCount || !boxed) {
            if (two) sunFrom(isAfar(f.m[0], kMiddle, s.extent));
            indexed(place.indices + 2 * group[g].firstIndex, group[g].indexCount, false);
            if (two) sunFrom(false);
            continue;
        }
        // Runs of clusters in view go out as one draw.
        const auto* cluster = reinterpret_cast<const Cluster*>(base + e.model->clusters) + s.firstCluster;
        u32 from = 0, count = 0;
        const auto send = [&] {
            if (!count) return;
            if (w_->room(kGroupRoom)) indexed(place.indices + 2 * from, count, false);
            else count_.overflow = true;
            count = 0;
        };
        for (unsigned n = 0; n < s.clusterCount; ++n) {
            const Cluster& c = cluster[n];
            if (!((seen & 4) || (seen & 1 && !outside(planes[0], c.center, c.extent)) || (seen & 2 && !outside(planes[1], c.center, c.extent)))) {
                count_.culled += c.indexCount / 3;
                send();
                continue;
            }
            if (lamp_ && dark(f.m[0], c.center, c.extent)) { send(); continue; }
            if (two && isAfar(f.m[0], c.center, c.extent) != sunAfar_) send(), sunFrom(!sunAfar_);
            if (!count) from = c.firstIndex;
            count += c.indexCount;
        }
        send();
        if (two) sunFrom(false);
    }
}

// One shape for every matrix of the pose: its file holds as many copies as a draw shall take at most.
void Painter::copies(const MeshEntry& e) {
    const auto* base = reinterpret_cast<const u8*>(e.model);
    const Shape& s = *reinterpret_cast<const Shape*>(base + e.model->shapes);
    const Pose& pose = *e.pose;
    const unsigned most = std::min<unsigned>(e.model->drawMatrixCount, kGroupMatrices);
    if (!most) return;
    motion(false);
    surface(*e.surface, s.textureStep, false);
    if (measures_) measured(*e.surface, pose, 0, s.origin);
    const MeshPlace place = placeOf(s, base);
    vertices(place.vertices, s.flags, s.stride);
    for (unsigned done = 0; done < pose.count;) {
        if (!w_->room(kGroupRoom)) { count_.overflow = true; return; }
        Front spare[kGroupMatrices];
        const Front* m[kGroupMatrices];
        u8 state = 0;
        unsigned count = 0;
        for (; count < most && done < pose.count; ++done) {
            m[count] = inFront(pose, done, spare[count], state);
            // Hundreds of blades: only those throw a shadow whose shadow can be seen from near.
            // A moving blade can cross the edge of the close shadow map between
            // pictures. Both lists use this batch, so keep it for either one.
            if (casting_) {
                const auto inside = [&](const Matrix& matrix) {
                    const float x = matrix.m[0][3], y = matrix.m[1][3];
                    return x >= near_[0][0] && x <= near_[0][1] && y >= near_[1][0] && y <= near_[1][1];
                };
#ifdef WW_CHECK_PAIRS
                if (check != Check::Everything)
#endif
                if (!inside(m[count]->m[0]) && (moments_ == 1 || !inside(m[count]->m[1]))) continue;
            }
            ++count;
        }
        if (!count) break;
        switches(state & Odd);
        palette(m, count, state & Differs);
        indexed(place.indices, s.indexCount / most * count, false);
    }
}

void Painter::batch(const BatchEntry& e) {
    if (!e.count || !e.vertices) return;
    static constexpr float step[2]{1, 1}, origin[3]{};
    Front spare;
    u8 state = 0;
    const Front* m = inFront(*e.pose, 0, spare, state);

    // PICA200 hardware clip guard (ported from twilight-princess-3d):
    // Real 3DS PICA200 hangs P3D when CPU-built triangles/quads (e.g. close-up
    // jump-slash impact starburst particles) have NaN/Inf vertices, vertices
    // behind the near plane (w < 1/1024), or screen coordinates exceeding
    // |x|,|y| <= 8*w (overflowing PICA200's 12.4 fixed-point +/-2048 px range).
    const bool persp0 = isPerspective(moment_[0].projection);
    const bool checkSecond = moments_ == 2 && isPerspective(moment_[1].projection);
    const float movePart = (e.flags & ShapeMovement) ? moment_[0].vertexPart : 0.f;
    const auto* base = static_cast<const u8*>(e.vertices);
    const auto vertexFinite = [&](u32 idx) -> bool {
        float pos[3];
        std::memcpy(pos, base + std::size_t(idx) * e.stride, sizeof pos);
        return std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]);
    };
    const auto vertexSafe = [&](u32 idx) -> bool {
        const u8* vp = base + std::size_t(idx) * e.stride;
        float pos[3];
        std::memcpy(pos, vp, sizeof pos);
        if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) return false;
        const auto checkClip = [&](const float (&pt)[3], const Matrix& mv, const float (&p)[4][4]) -> bool {
            const float ex = mv.m[0][0] * pt[0] + mv.m[0][1] * pt[1] + mv.m[0][2] * pt[2] + mv.m[0][3];
            const float ey = mv.m[1][0] * pt[0] + mv.m[1][1] * pt[1] + mv.m[1][2] * pt[2] + mv.m[1][3];
            const float ez = mv.m[2][0] * pt[0] + mv.m[2][1] * pt[1] + mv.m[2][2] * pt[2] + mv.m[2][3];
            const float cx = p[0][0] * ex + p[0][1] * ey + p[0][2] * ez + p[0][3];
            const float cy = p[1][0] * ex + p[1][1] * ey + p[1][2] * ez + p[1][3];
            const float cw = p[3][0] * ex + p[3][1] * ey + p[3][2] * ez + p[3][3];
            constexpr float kClipMinW = 1.0f / 1024.0f;
            constexpr float kClipGuard = 8.0f;
            return std::isfinite(cx) && std::isfinite(cy) && std::isfinite(cw) &&
                   cw >= kClipMinW && std::fabs(cx) <= kClipGuard * cw && std::fabs(cy) <= kClipGuard * cw;
        };
        if (persp0) {
            float pos0[3]{pos[0], pos[1], pos[2]};
            if (movePart != 0.f) {
                s16 way[3];
                std::memcpy(way, vp + 12, sizeof way);
                pos0[0] += way[0] * movePart;
                pos0[1] += way[1] * movePart;
                pos0[2] += way[2] * movePart;
            }
            if (!checkClip(pos0, m->m[0], moment_[0].projection)) return false;
        }
        if (checkSecond && !checkClip(pos, (state & Differs) ? m->m[1] : m->m[0], moment_[1].projection)) return false;
        return true;
    };

    // Only explicit 360-degree continuous world meshes (d_a_sea Great Sea, sky
    // cloud dome) opt into hardwareClip (NaN/Inf check only). All other indexed
    // batches (JPAPen::putBent / render::shared, JPAPen::Sheet / drawStripe,
    // smoke puffs) and Strip/Fan batches use the full PICA200 clip guard.
    if (e.indices) {
        if (e.hardwareClip) {
            for (u32 i = 0; i < e.count; ++i)
                if (!vertexFinite(e.indices[i])) return;
        } else {
            for (u32 i = 0; i < e.count; ++i)
                if (!vertexSafe(e.indices[i])) return;
        }
    } else if (e.primitive == Primitive::Strip || e.primitive == Primitive::Fan) {
        for (u32 i = 0; i < e.count; ++i)
            if (!vertexSafe(i)) return;
    }

    surface(*e.surface, step, true);
    if (measures_) measured(*e.surface, *e.pose, 0, origin);
    switches(state & Odd);
    motion(e.flags & ShapeMovement);
    vertices(device::physical(e.vertices), e.flags, e.stride);
    palette(&m, 1, state & Differs);
    if (e.indices) return indexed(device::physical(e.indices), e.count, false);
    switch (e.primitive) {
    case Primitive::Triangles: {
        const u32 tris = e.count / 3;
        u32 runStart = 0;
        bool moved = false;
        const auto flushTris = [&](u32 start, u32 end) {
            if (end <= start) return;
            if (!w_->room(kGroupRoom)) { count_.overflow = true; return; }
            if (start || moved) {
                vertices(device::physical(base + std::size_t(start) * 3 * e.stride), e.flags, e.stride);
                moved = true;
            }
            arrays(0, (end - start) * 3);
        };
        for (u32 t = 0; t < tris; ++t) {
            const u32 v0 = t * 3;
            if (!vertexSafe(v0) || !vertexSafe(v0 + 1) || !vertexSafe(v0 + 2)) {
                flushTris(runStart, t);
                runStart = t + 1;
            }
        }
        flushTris(runStart, tris);
        break;
    }
    case Primitive::Strip: arrays(0x100, e.count); break;
    case Primitive::Fan: arrays(0x200, e.count); break;
    case Primitive::Quads: {
        const u32 quads = e.count / 4;
        u32 runStart = 0;
        bool moved = false;
        const auto flushQuads = [&](u32 start, u32 end) {
            for (u32 q = start; q < end; q += kQuads) {
                const u32 part = std::min<u32>(end - q, kQuads);
                if (!w_->room(kGroupRoom)) { count_.overflow = true; return; }
                if (q || moved) {
                    vertices(device::physical(base + std::size_t(q) * 4 * e.stride), e.flags, e.stride);
                    moved = true;
                }
                indexed(device::physical(fixed_.quads), part * 6, false);
            }
        };
        for (u32 q = 0; q < quads; ++q) {
            const u32 v0 = q * 4;
            if (!vertexSafe(v0) || !vertexSafe(v0 + 1) || !vertexSafe(v0 + 2) || !vertexSafe(v0 + 3)) {
                flushQuads(runStart, q);
                runStart = q + 1;
            }
        }
        flushQuads(runStart, quads);
        break;
    }
    }
}

void Painter::mistQuad(const Surface& s) {
    // In target coordinates, with no change to the scene camera or its pose cache.
    static constexpr float identity[4][4]{{1,0,0,0},{0,1,0,0},{0,0,1,0},{0,0,0,1}};
    static constexpr float step[2]{1, 1};
    uniforms(R_Projection, 4, identity);
    surface(s, step, true);
    switches(false);
    motion(false);
    vertices(device::physical(fixed_.screenQuad), Vertex::kFlags, sizeof(Vertex));
    static constexpr Front unit{{kUnit, kUnit}};
    const Front* m = &unit;
    palette(&m, 1, false);
    indexed(device::physical(fixed_.quads), 6, false);
    sendProjection();
    last_ = nullptr;
}


void Painter::into(const device::Target& t, const Surface& s) {
    Words& w = *w_;
    w.one(reg::PictureFlush, 1);
    target(t);
    w.one(reg::UnitConfig, 1u << 16, 4); // What was drawn last is read now
    const u32 viewport[]{float24(t.width / 2.f), float31(2.f / t.width) << 1, float24(t.height / 2.f), float31(2.f / t.height) << 1};
    w.run(reg::ViewportWidth, viewport, 4);
    w.one(reg::ViewportPlace, 0);
    w.one(reg::ScissorMode, 0);
    last_ = nullptr;
    mistQuad(s);
}

// The end of the scene in the HD mode. The picture times 1 + its alpha is its light; what of that is brighter than the
// threshold is spread by six passes over a sixteenth of the pixels and laid over it.
void Painter::brighten(const BrightenEntry& e) {
    Words& w = *w_;
    if (cellX_ >= 0 || !fixed_.glow[device::kGlows - 1] || !w.room(18 * (kSurfaceRoom + kGroupRoom) + 1152)) return;
    using namespace hand;
    const float kept[4]{window_[0], window_[1], window_[2], window_[3]};
    const bool glow = e.glow && hd_.glow > 0;
    const bool corners = e.glow && hd_.corners > 0;
    const bool packedShade = gHdTry == 48;
    // The buffers hold the picture in the first 240 columns and the last 400 rows of a texture.
    static constexpr Matrix whole{{{239.f / 256, 0, 0, 0.5f / 256}, {0, 399.f / 512, 0, 112.5f / 512}}};
    if (glow) {
        static constexpr auto copy = look({{keep(Image0), keep(Image0)}});
        Surface small = hand::surface(copy, kAsItIs);
        small.image[0] = fixed_.wide;
        small.texture[0] = &whole;
        into(device::glow(0), small);

        static constexpr auto was = look({{keep(Image0), timesAdd(Image0, hand::Fixed, hand::Fixed), all(P_Eighth + 4)}, // TEMPORARY
                                          {times(Before, alphaOf(Before)), keep(Before)},
                                          {fourfold(subtract(Before, hand::Fixed)), keep(hand::Fixed), C0}});
        // Half of the light is colour (1/2 + alpha/2): light beyond white still fits. A pixel shines by how bright it is
        // as a whole, red and green for that. Each channel on its own let the blue of the sea shine, a haze on what
        // stands before it.
        static constexpr auto bright = look({{keep(Image0), timesAdd(Image0, hand::Fixed, hand::Fixed), all(P_Eighth + 4)},
                                             {times(Before, alphaOf(Before)), keep(Before)},
                                             {keep(Before), mix(redOf(Before), greenOf(Before), hand::Fixed), all(P_Eighth + 4)},
                                             {keep(Before), fourfold(subtract(Before, hand::Fixed)), C0},
                                             {doubled(times(Before, alphaOf(Before))), keep(hand::Fixed), Full}});
        Surface light = hand::surface(gHdTry == 26 ? was : bright, kAsItIs);
        light.image[0] = fixed_.glow[0];
        for (unsigned c = 0; c < 4; ++c) light.colors.color[0][c] = std::int16_t(hd_.threshold * 127.5f);
        into(device::glow(1), light);

        static constexpr auto blur = look({{times(Image0, hand::Fixed), keep(hand::Fixed), K0},
                                           {timesAdd(Image1, hand::Fixed, Before), keep(hand::Fixed), K1},
                                           {timesAdd(Image2, hand::Fixed, Before), keep(hand::Fixed), K1}});
        Surface soft = hand::surface(blur, kAsItIs);
        for (unsigned c = 0; c < 4; ++c) soft.colors.konst[0][c] = 76, soft.colors.konst[1][c] = 90;
        for (unsigned pass = 0; pass < 6; ++pass) {
            static constexpr float ways[3]{1.3333f, 3.2f, 6.5f}; // Together some 20 pixels of the picture
            const float way = ways[pass / 2];
            Matrix place[2]{kUnit, kUnit};
            const unsigned across = pass & 1;
            for (unsigned k = 0; k < 2; ++k) place[k].m[across][3] = (k ? way : -way) / (across ? 128 : 64);
            for (unsigned u = 0; u < 3; ++u) soft.image[u] = fixed_.glow[1 + (pass & 1)];
            soft.texture[1] = &place[0], soft.texture[2] = &place[1];
            into(device::glow(2 - (pass & 1)), soft);
        }
    }

    // Ambient occlusion: how deep a pixel lies between its neighbours at two opposite sides. In the depth buffer a flat
    // surface rises evenly over the screen, so the mean of the two less the middle is 0 there and grows in a corner.
    // A mean far above the middle, in proportion, is something else in front of a wide view and no corner: from a
    // twentieth on it is taken off again.
    // Of the 24 bits the middle eight tell enough, but nearer than 256 units they start again at 0, and something near
    // looks as far as the sea behind it. So the depth is first read into a small image of its own: up to 256 units in
    // the colour, from there to 128 in the alpha, each 0 or 1 beyond. That image also ends where the picture ends;
    // beside the picture the depth buffer holds what other pictures left there.
    if (corners) {
        constexpr Arg high = greenOf(Image0), middle_ = blueOf(Image0);
        static constexpr auto ranges = look({{fourfold(keep(high)), fourfold(subtract(high, hand::Fixed)), C0},
                                             {fourfold(keep(Before)), fourfold(keep(Before))},
                                             {fourfold(keep(Before)), fourfold(keep(Before))},
                                             {fourfold(keep(Before)), fourfold(keep(Before))},
                                             {add(Before, middle_), timesAdd(redOf(Before), middle_, alphaOf(Before))}});
        Surface clean = hand::surface(ranges, kAsItIs);
        clean.image[0] = fixed_.picture[unsigned(Copy::Depth)];
        clean.texture[0] = &whole;
        for (unsigned c = 0; c < 4; ++c) clean.colors.color[0][c] = 1;
        into(device::glow(3), clean);

        // Red gets the shade. Green and blue take both depths along through the smoothing: it carries the shade of a thing
        // over its outline, and there the smoothed depth tells that it is not the ground's or the sea's own.
        static constexpr auto depths = look({{times(Image0, hand::Fixed), keep(hand::Fixed), C0},
                                             {timesAdd(alphaOf(Image0), hand::Fixed, Before), keep(hand::Fixed), C1}});
        Surface both = hand::surface(depths, kAsItIs);
        both.image[0] = fixed_.glow[3];
        both.colors.color[0][1] = both.colors.color[1][2] = 255;
        if (!packedShade) into(device::glow(0), both);

        static constexpr auto hollow = [](Arg one, Arg two, Arg middle) {
            return look({{mix(one, two, hand::Fixed), mix(one, two, hand::Fixed), all(P_Eighth + 4)},
                         {fourfold(subtract(Before, middle)), times(Before, hand::Fixed), C1},
                         {fourfold(subtract(Before, hand::Fixed)), fourfold(subtract(Before, middle)), C0},
                         {keep(Before), fourfold(keep(Before))},
                         {subtract(Before, alphaOf(Before)), keep(hand::Fixed), Full},
                         {times(Before, hand::Fixed), keep(hand::Fixed), C2}});
        };
        static constexpr auto far = hollow(blueOf(Image0), blueOf(Image1), blueOf(Image2));
        static constexpr auto near = hollow(alphaOf(Image0), alphaOf(Image1), alphaOf(Image2));
        // The fourth and fifth stages can carry the shade in alpha. Use
        // their RGB lanes to forward the centre depths from the same sample,
        // so that the first direction replaces the separate depth copy.
        static constexpr auto packed = [](Look l) {
            l.stageCount -= 2;
            addStage(l, {mix(Image2, alphaOf(Image2), hand::Fixed), subtract(redOf(Before), alphaOf(Before)), K0});
            addStage(l, {keep(Before), times(Before, hand::Fixed), C2});
            return l;
        };
        static constexpr auto packedFar = packed(far), packedNear = packed(near);
        static constexpr auto addShade = hand::pixels({Factor::Zero, Factor::One}, Added, NoDepth);
        constexpr float kWide = 3;   // Texels of the small image, of some 1.7 pixels: whole ones, never between two depths
        for (unsigned pass = 0; pass < 4; ++pass) {
            Surface deep = hand::surface(pass & 2 ? near : far, hand::pixels(Added, NoDepth));
            if (packedShade) {
                deep.look = pass & 2 ? &packedNear : &packedFar;
                deep.pixel = pass ? addShade : kAsItIs;
                deep.colors.konst[0][2] = 255;
            }
            for (unsigned u = 0; u < 3; ++u) deep.image[u] = fixed_.glow[3];
            Matrix place[2]{kUnit, kUnit};
            for (unsigned k = 0; k < 2; ++k) place[k].m[pass & 1][3] = (k ? kWide : -kWide) / (pass & 1 ? 256 : 128);
            deep.texture[0] = &place[0], deep.texture[1] = &place[1];
            for (unsigned c = 0; c < 4; ++c) deep.colors.color[0][c] = 4, deep.colors.color[1][c] = 243;
            deep.colors.color[2][packedShade ? 3 : 0] = std::int16_t(hd_.corners * 255);
            if (packedShade && pass) mistQuad(deep); // Same input and destination, no texture feedback.
            else into(device::glow(0), deep);
        }

        static constexpr auto smooth = look({{times(Image0, hand::Fixed), times(Image0, hand::Fixed), K0},
                                             {timesAdd(Image1, hand::Fixed, Before), timesAdd(Image1, hand::Fixed, Before), K1},
                                             {timesAdd(Image2, hand::Fixed, Before), timesAdd(Image2, hand::Fixed, Before), K1}});
        for (unsigned pass = 0; pass < 2; ++pass) {
            Surface soft = hand::surface(smooth, kAsItIs);
            for (unsigned c = 0; c < 4; ++c) soft.colors.konst[0][c] = 95, soft.colors.konst[1][c] = 80;
            Matrix place[2]{kUnit, kUnit};
            for (unsigned k = 0; k < 2; ++k) place[k].m[pass][3] = (k ? 1.4f : -1.4f) / (pass ? 128 : 64);
            for (unsigned u = 0; u < 3; ++u) soft.image[u] = fixed_.glow[pass ? 2 : 0];
            soft.texture[1] = &place[0], soft.texture[2] = &place[1];
            into(device::glow(pass ? 0 : 2), soft);
        }
    }

    w.one(reg::PictureFlush, 1);
    target(device::screen());
    w.one(reg::UnitConfig, 1u << 16, 4);
    last_ = nullptr;
    window(0, 0, device::kScreenWidth, device::kScreenHeight);
    w.one(reg::ScissorMode, 0);
    if (hd_.gain > 0 || corners) {   // Corners are dark where the sun does not reach: its share stays
        static constexpr auto one = look({{keep(hand::Fixed), keep(hand::Fixed), Full}});
        // The shade, less by what the smoothed depth is nearer than the pixel's own, and none where the sun shines: on the
        // Wii U only the light of the air knows corners. The picture's own alpha is read before its pixel is written.
        static constexpr auto shaded = look({{fourfold(subtract(greenOf(Image0), Image1)), fourfold(subtract(blueOf(Image0), Image1))},
                                             {add(Before, alphaOf(Before)), fourfold(keep(Image2))},
                                             {subtract(redOf(Image0), Before), keep(Before)},
                                             {times(Before, inverse(alphaOf(Before))), keep(Before)},
                                             {keep(inverse(Before)), keep(hand::Fixed), Full}});
        static constexpr auto fromAlpha = [] {
            Look l = shaded;
            l.stageCount = 2;
            addStage(l, {subtract(alphaOf(Image0), Before), keep(Before)});
            l.stageCount = shaded.stageCount;
            return l;
        }();
        static constexpr auto times1 = hand::surface(one, hand::pixels({Factor::Destination, Factor::DestinationAlpha}, {Factor::Zero, Factor::Zero}, NoDepth));
        Surface light = times1;
        static constexpr Matrix same{{{240.f / 256, 0, 0, 0}, {0, 400.f / 512, 0, 112.f / 512}}};
        if (corners) {
            light.look = packedShade ? &fromAlpha : &shaded;
            light.image[0] = fixed_.glow[0], light.image[1] = fixed_.glow[3], light.image[2] = fixed_.picture[unsigned(Copy::Sharp)];
            light.texture[2] = &same;
        }
        if (gHdTry == 11) light.pixel.blend = native::blendWord(Factor::DestinationAlpha, Factor::Zero), light.look = &one;
        if (gHdTry == 24) light.pixel.blend = kNoBlend;
        mistQuad(light);
    }
    if (glow) {
        static constexpr auto spread = look({{times(Image0, hand::Fixed), keep(hand::Fixed), C0}});
        Surface over = hand::surface(spread, hand::pixels({Factor::OneMinusDestination, Factor::One}, NoDepth));
        over.image[0] = fixed_.glow[1];
        for (unsigned c = 0; c < 4; ++c) over.colors.color[0][c] = std::int16_t(hd_.glow * 255 * (c < 3 ? hd_.tint[c] : 1.f));
        mistQuad(over);
    }
    if (gHdTry == 23) {              // TEMPORARY: the depth itself
        static constexpr auto raw = look({{keep(Image0), keep(hand::Fixed), Full}});
        Surface view = hand::surface(raw, kAsItIs);
        view.image[0] = fixed_.picture[unsigned(Copy::Depth)];
        static constexpr Matrix exact{{{240.f / 256, 0, 0, 0}, {0, 400.f / 512, 0, 112.f / 512}}};
        view.texture[0] = &exact;
        mistQuad(view);
    }
    hd_ = {};                        // What follows is drawn as it is
    window(kept[0], kept[1], kept[2], kept[3]);
    clip(scissor_);
}

void Painter::mist(const BatchEntry& e) {
    // The field is only valid for the whole view. Preserve the direct path
    // for other viewports, including original-aspect comparisons.
    if (!fixed_.mist || cellX_ >= 0 || window_[0] != 0 || window_[1] != 0 ||
        window_[2] != device::kScreenWidth || window_[3] != device::kScreenHeight ||
        !w_->room(3 * (kSurfaceRoom + kGroupRoom) + 192)) {
        batch(e);
        return;
    }
    Words& w = *w_;
    const auto& t = device::mist();
    w.one(reg::PictureFlush, 1);
    target(t);
    const u32 viewport[]{float24(t.width / 2.f), float31(2.f / t.width) << 1,
                         float24(t.height / 2.f), float31(2.f / t.height) << 1};
    w.run(reg::ViewportWidth, viewport, 4);
    w.one(reg::ViewportPlace, 0);
    w.one(reg::ScissorMode, 0);
    last_ = nullptr;
    static constexpr auto zero = hand::look({{hand::keep(hand::Fixed), hand::keep(hand::Fixed), hand::Nothing}});
    static constexpr auto clear = hand::surface(zero, hand::pixels(hand::Opaque, hand::NoDepth));
    mistQuad(clear);

    // Accumulate source-over into transparent black in the original order.
    // The field contains premultiplied RGB and the coverage of all layers.
    Surface fog = *e.surface;
    fog.pixel.blend = blendWord(Factor::SourceAlpha, Factor::OneMinusSourceAlpha,
                                Factor::One, Factor::OneMinusSourceAlpha);
    fog.pixel.depth |= kWriteAlpha;
    BatchEntry clouds = e;
    clouds.surface = &fog;
    batch(clouds);

    w.one(reg::PictureFlush, 1);
    target(device::screen());
    w.one(reg::UnitConfig, 1u << 16, 4);
    last_ = nullptr;
    window(0, 0, device::kScreenWidth, device::kScreenHeight);
    clip(scissor_);
    static constexpr auto image = hand::look({{hand::keep(hand::Image0), hand::keep(hand::Image0)}});
    Surface overlay = hand::surface(image, hand::pixels({Factor::One, Factor::OneMinusSourceAlpha}, hand::NoDepth));
    overlay.image[0] = fixed_.mist;
    mistQuad(overlay);
}

// A fill and copies are jobs for other parts of the GPU, but the list would end before each, and every job waits its turn
// (device.cpp). Drawn, they cost about the same.

// The start of a picture: one colour, depth 0, which is the far plane, no marks.
void Painter::empty(u32 rgba) {
    static constexpr auto one = hand::look({{hand::keep(hand::Fixed), hand::keep(hand::Fixed), hand::C0}});
    native::PixelState all = kAsItIs;
    all.depth = native::depthWord(Compare::Always, kWriteColor | kWriteAlpha | kWriteDepth);
    Surface s = hand::marked(hand::surface(one, all), Marks::Number, 0);
    for (unsigned c = 0; c < 4; ++c) s.colors.color[0][c] = u8(rgba >> (24 - 8 * c));
    Words& w = *w_;
    const auto& t = device::screen();
    const u32 viewport[]{float24(t.width / 2.f), float31(2.f / t.width) << 1, float24(t.height / 2.f), float31(2.f / t.height) << 1};
    static constexpr u32 far[2]{};
    const u32 usual[2]{float24(-1), 0};
    w.run(reg::ViewportWidth, viewport, 4);
    w.one(reg::ViewportPlace, 0);
    // The shadow passes leave a scissor in shadow-map coordinates. In
    // particular the 128x128 close map would clear only a corner of the
    // rotated LCD, leaving colour, depth and stencil from the last frame.
    w.one(reg::ScissorMode, 0);
    w.run(reg::DepthMapScale, far, 2);
    mistQuad(s);
    w.run(reg::DepthMapScale, usual, 2);
}

// Copies the picture so far, a pixel for a pixel, or the mean of four for the small copy. False: there is no room.
bool Painter::drawCopy(unsigned copy) {
    Words& w = *w_;
    if (cellX_ >= 0 || !w.room(2 * (kSurfaceRoom + kGroupRoom) + 192)) return false;
    static constexpr auto image = hand::look({{hand::keep(hand::Image0), hand::keep(hand::Image0)}});
    static constexpr auto solid = hand::look({{hand::keep(hand::Image0), hand::keep(hand::Fixed), hand::C0}});
    // The small one is shown as an image without alpha.
    Surface s = hand::surface(Copy(copy) == Copy::Soft ? solid : image, kAsItIs);
    s.colors.color[0][3] = 255;
    s.image[0] = fixed_.picture[copy];
    const auto& t = device::copyTarget(copy);
    w.one(reg::PictureFlush, 1);
    target(t);
    w.one(reg::UnitConfig, 1u << 16, 4);
    const u32 viewport[]{float24(t.width / 2.f), float31(2.f / t.width) << 1, float24(t.height / 2.f), float31(2.f / t.height) << 1};
    w.run(reg::ViewportWidth, viewport, 4);
    w.one(reg::ViewportPlace, 0);
    // The picture lies at the beginning of the texture's memory, which is its upper end.
    const u32 rows = device::kScreenWidth * t.height / 512;
    const u32 clip_[3]{3, u32(t.height - rows) << 16, u32(t.height - 1) << 16 | (t.width - 1u)};
    w.run(reg::ScissorMode, clip_, 3);
    last_ = nullptr;
    mistQuad(s);
    w.one(reg::PictureFlush, 1);
    target(device::screen());
    w.one(reg::UnitConfig, 1u << 16, 4); // The image changed under its address
    last_ = nullptr;
    window(window_[0], window_[1], window_[2], window_[3]);
    clip(scissor_);
    return true;
}

// Ends the list so far; the next one goes on with the state that this one leaves.
void Painter::endList(unsigned copy) {
    sync();
    endOne(0, copy);
    if (other_) endOne(1, copy);
    synced();
}
void Painter::endOne(unsigned which, unsigned copy, const ReadEntry* read) {
    Words& w = which ? *other_ : *w_;
    Count& count = which ? otherCount_ : count_;
    u32*& start = which ? otherStart_ : listStart_;
    w.one(reg::PictureFlush, 1);
    w.one(reg::PictureInvalidate, 1);
    if (copy == device::kNoCopy) w.one(reg::EarlyDepthClear, 1);
    w.finish();
    count.part[count.parts++] = {start, std::size_t(w.at() - start), copy, read ? read->to : nullptr, read ? read->first : u16(0), read ? read->columns : u16(0)};
    start = w.at();
}

// Whether something that is drawn after a copy shows it, up to the next copy of its kind.
static bool shows(const CopyEntry& c) {
    const Surface* before = nullptr;
    for (const Entry* e = c.next; e; e = e->next) {
        const Surface* s = nullptr;
        if (e->kind == Kind::Mesh || e->kind == Kind::Copies) s = static_cast<const MeshEntry*>(e)->surface;
        else if (e->kind == Kind::Batch) s = static_cast<const BatchEntry*>(e)->surface;
        else if (e->kind == Kind::Copy && static_cast<const CopyEntry*>(e)->copy == c.copy) return false;
        if (!s || s == before) continue;
        before = s;
        for (unsigned u = 0; u < 3; ++u)
            if (s->look->unit[u] != U_None && s->image[u] && s->image[u]->flags & ImageFrame && s->image[u]->picture == u8(c.copy)) return true;
    }
    return false;
}

const Entry* Painter::copy(const CopyEntry& c, bool consecutive) {
    if (!c.looked) c.shown = shows(c), c.looked = true;
    if (!c.shown && !c.keep) return nullptr;
    // The buffer's columns run up the screen and its rows to the left, the lowest row in memory being the screen's
    // right edge. Behind the picture's upper and right edge the image holds nothing: a half-size copy ends a screen
    // pixel earlier there, so that the linear filter does not reach over.
    const float width = float(device::kScreenWidth), height = float(device::kScreenHeight), rim = c.copy == Copy::Soft ? 1.f : 0.f;
    const float across = (width - rim) / width / 512, up = (height - rim) / height / 256;
    covers_[unsigned(c.copy)] = {(height - rim) / 256 - c.y * up, -c.height * up, 1 - c.x * across, -c.width * across,
                                 (height - std::max(rim, 0.5f)) / 256, 1 - (width - std::max(rim, 0.5f)) / 512, c.width, c.height};
    // Never bind gDepth as a texture while it is the active DepthPlace (hangs PICA200 on New 3DS),
    // and never drawCopy into Bank B targets (gCopy[1]/gCopy[2]) that share Bank B with gDepth.
    // Only Copy::Soft (Bank A, gCopy[0]) uses inline drawCopy; full-size Sharp/Depth copies use GX_RequestDma.
    if (c.copy == Copy::Soft && drawCopy(unsigned(c.copy))) return nullptr;
    if (std::max(count_.parts, otherCount_.parts) + 1 >= device::kMostParts) return nullptr;
    // Depth of field requests colour and depth with no draw between them.
    // Both transfers can follow one flushed list, in their original order.
    // The next list still invalidates textures after both transfers.
    static_assert(unsigned(Copy::Depth) == device::kDepthCopy);
    if (consecutive && count_.parts && count_.part[count_.parts-1].pairWith(unsigned(c.copy))) {
        if (other_) otherCount_.part[otherCount_.parts-1].pairWith(unsigned(c.copy));
        return nullptr;
    }
    endList(unsigned(c.copy));
    w_->one(reg::UnitConfig, 1u << 16, 4); // The image changes under its address
    last_ = nullptr;
    return c.next;
}

Count Painter::paint(const Record& record, bool halfway, bool first, Words& out, float stereoEye) {
    w_ = &out;
    other_ = nullptr;
    halfway_ = halfway;
    first_ = first;
    stereo_ = stereoEye;
    walk(record);
    stereo_ = 0.f;
    return count_;
}

void Painter::paintBoth(const Record& record, Words& halfway, Words& now, Count (&counts)[2]) {
    w_ = &halfway;
    other_ = &now;
    halfway_ = first_ = true;
    stereo_ = 0.f;
    walk(record);
    counts[0] = count_;
    counts[1] = count_;              // The same but for its lists
    counts[1].parts = otherCount_.parts;
    std::copy(std::begin(otherCount_.part), std::end(otherCount_.part), counts[1].part);
    counts[1].words = otherCount_.words;
    other_ = nullptr;
}

// Asks for what the entry after this one will need, which was itself asked for one entry ago. The Old 3DS has no second
// cache: each line that nobody asked for in time is some sixty cycles of waiting, and a mesh reads about fifteen.
static void askFor(const Entry* next) {
    const auto ask = [](const void* at, unsigned lines) {
        if (!at) return; // The last entry has no successor to prefetch.
        for (unsigned i = 0; i < lines; ++i) __builtin_prefetch(static_cast<const char*>(at) + 32 * i);
    };
    if (!next) return;
    ask(next->next, 2);
    if (next->kind == Kind::Mesh) {
        const auto& m = *static_cast<const MeshEntry*>(next);
        ask(reinterpret_cast<const Shape*>(reinterpret_cast<const u8*>(m.model) + m.model->shapes) + m.shape, 3);
        ask(m.surface, (sizeof(Surface) + 31) / 32);
        ask(m.pose, 1);
    } else if (next->kind == Kind::Batch) {
        const auto& b = *static_cast<const BatchEntry*>(next);
        ask(b.surface, (sizeof(Surface) + 31) / 32);
        ask(b.pose, 1);
    }
}

void Painter::walk(const Record& record) {
    Words& out = *w_;
    count_ = otherCount_ = {};
    listStart_ = out.at();
    otherStart_ = other_ ? other_->at() : nullptr;
    synced_ = 0;
    for (Moment& m : moment_) m.view = m.half = m.back = kUnit, m.moving = false, m.vertexPart = 0;
    moments_ = 1;
    ++stamp_;
    used_ = 0;
#ifdef WW_CHECK_PAIRS
    if (check == Check::None)
#endif
    video_.begin(other_ ? 2 : 1);
    hd_ = record.hd;
    start(); // Also sets the initial motion and fog row for both pictures.
    if (hd_.gain > 0) w_->one(reg::BlendColor, u32(hd_.gain * 0.6f * 255) << 24);
    sunlight(record);
    closeSun(record);
    empty(record.clear);
    if (gHdTry == 42) w_->one(reg::EarlyDepthClear, 1);
    window(0, 0, device::kScreenWidth, device::kScreenHeight);
    ScissorEntry whole{};
    whole.width = device::kScreenWidth, whole.height = device::kScreenHeight;
    clip(whole);
    const Entry* afterCopy = nullptr;
    for (const Entry* e = record.first; e; e = e->next) {
        if (!out.room(kSurfaceRoom + kGroupRoom + 32)) {
            count_.overflow = true;
            break;
        }
        const unsigned before = count_.draws;
        const Entry* const source = e;
        askFor(e->next);
        switch (e->kind) {
        case Kind::Camera: eye(*static_cast<const CameraEntry*>(e)->eye); break;
        case Kind::Viewport: {
            const auto& v = *static_cast<const ViewportEntry*>(e);
            window(v.x, v.y, v.width, v.height);
            break;
        }
        case Kind::Scissor: clip(*static_cast<const ScissorEntry*>(e)); break;
        case Kind::Mesh: {
            const auto& m = *static_cast<const MeshEntry*>(e);
            if (m.actor != actor_) actor_ = m.actor, last_ = nullptr;
            if (const bool close = actor_ && isClose(m); close != isClose_) isClose_ = close, last_ = nullptr;
            const unsigned had = count_.triangles;
            mesh(m);
            if (hd_.lamps && !actor_ && count_.triangles > had) lamps(m);
            if (gHdTry == 9 && gHdMeshes < 256 && count_.triangles > had) {
                Noted n;
                gHdMesh[gHdMeshes++] = {m.model, m.shape, m.surface->pixel.blend, m.surface->pixel.alphaTest, m.surface->look->flags, m.surface->pixel.depth,
                                        noteLight(*m.surface, n) ? n.sun ? 2u : 1u : 0u, count_.triangles - had, m.actor, m.pose->still, m.surface->look->unit[2]};
            }
            break;
        }
        case Kind::Copies:
            if (isClose_) isClose_ = false, last_ = nullptr;
            copies(*static_cast<const MeshEntry*>(e));
            break;
        case Kind::Batch: batch(*static_cast<const BatchEntry*>(e)); break;
        case Kind::Brighten: brighten(*static_cast<const BrightenEntry*>(e)); break;
        case Kind::Mist: mist(*static_cast<const BatchEntry*>(e)); break;
        case Kind::Copy: afterCopy = copy(*static_cast<const CopyEntry*>(e), e==afterCopy); break;
        case Kind::Read: {
            // Of the step itself, so only in the other list where there are two.
            const auto* read = static_cast<const ReadEntry*>(e);
            const unsigned which = other_ ? 1 : 0;
            if ((halfway_ && !which) || (which ? otherCount_ : count_).parts + 1 >= device::kMostParts) break;
            sync();
            endOne(which, read->columns ? device::kReadDepth : device::kRead, read);
            break;
        }
        case Kind::Silhouette: e = silhouette(*static_cast<const SilhouetteEntry*>(e)); break;
        }
        if (notes)
            for (unsigned d = before; d < std::min(count_.draws, kNotes); ++d) notes[d] = source;
    }
#ifdef WW_CHECK_COPIES               // Of the finished picture, which device.cpp then compares with them
    for (unsigned c = 0; c < device::kCopies; ++c) drawCopy(c);
#endif
    if (other_ && cellX_ >= 0) synced(), cellX_ = -1; // It ended for want of room
    endList(device::kNoCopy);
    count_.words = unsigned(out.size());
    if (other_) otherCount_.words = unsigned(other_->size());
}

} // namespace render
