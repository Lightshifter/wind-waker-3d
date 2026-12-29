#include "port/settings.hpp"

#include "pc/pc_controls.h"
#include "pc/pc_gpu_opts.h"
#include "port/host.hpp"
#include "port/log.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace settings {
namespace {

struct Switch { const char* name; bool Values::*value; };
struct Level { const char* name; int Values::*value; };
constexpr Switch kSwitches[]{{"original_shape", &Values::original}, {"camera_shake", &Values::shake}, {"far_blur", &Values::focus}, {"show_rate", &Values::rate}, {"hd_mode", &Values::hd},
                             {"camera_mirror_x", &Values::mirrorX}, {"camera_mirror_y", &Values::mirrorY}, {"aim_mirror_y", &Values::aimMirrorY}, {"aim_right_stick", &Values::aimRight},
                             {"mono", &Values::mono}, {"gyro_aim", &Values::gyro}, {"gyro_invert", &Values::gyroInvert}};
constexpr Level kLevels[]{{"volume", &Values::volume}, {"music", &Values::music}, {"effects", &Values::effects}};
constexpr int kGyroSlowest = 10, kGyroFastest = 200;
constexpr double kPatience = 700;    // Milliseconds after the last change

std::string gPath;
std::atomic<unsigned> gChanges;
unsigned gKept;
std::atomic<double> gLast;

} // namespace

Values now;

void load(const char* path) {
    gPath = path;
    // The second: written, but the console went off before the exchange.
    for (const std::string& name : {gPath, gPath + ".new"}) {
        std::FILE* f = std::fopen(name.c_str(), "rb");
        if (!f) continue;
        char line[64], word[32];
        int value;
        while (std::fgets(line, sizeof line, f)) {
            if (std::sscanf(line, "%31[a-z_] = %d", word, &value) != 2) continue;
            for (const Switch& s : kSwitches) if (!std::strcmp(word, s.name)) now.*s.value = value != 0;
            for (const Level& l : kLevels) if (!std::strcmp(word, l.name)) now.*l.value = std::clamp(value, 0, kFull);
            if (!std::strcmp(word, "gyro_sensitivity")) now.gyroSpeed = std::clamp(value, kGyroSlowest, kGyroFastest);
        }
        std::fclose(f);
        port::log("Settings: %s\n", name.c_str());
        return;
    }
}

void changed() { gLast = os::milliseconds(), ++gChanges; }

void keep(bool atOnce) {
    const unsigned changes = gChanges;
    if (changes == gKept || gPath.empty() || (!atOnce && os::milliseconds() - gLast < kPatience)) return;
    gKept = changes;                 // A card that cannot be written is not asked again before the next change
    char text[512];
    int size = 0;
    for (const Switch& s : kSwitches) size += std::snprintf(text + size, sizeof text - size, "%s = %d\n", s.name, int(now.*s.value));
    for (const Level& l : kLevels) size += std::snprintf(text + size, sizeof text - size, "%s = %d\n", l.name, now.*l.value);
    size += std::snprintf(text + size, sizeof text - size, "gyro_sensitivity = %d\n", now.gyroSpeed);
    const std::string fresh = gPath + ".new";
    std::FILE* f = std::fopen(fresh.c_str(), "wb");
    bool good = f && std::fwrite(text, 1, std::size_t(size), f) == std::size_t(size);
    if (f) good = std::fclose(f) == 0 && good;
    if (good) std::remove(gPath.c_str()), good = std::rename(fresh.c_str(), gPath.c_str()) == 0;
    port::log(good ? "Settings kept\n" : "Settings: the card could not be written\n");
}

float loudness(int level) {
    const float part = float(level) / kFull;
    return part * part;
}

} // namespace settings

// ---- What the game's source asks (pc/pc_controls.h, pc/pc_gpu_opts.h) ----

extern "C" {
int pc_camera_invert_x(void) { return settings::now.mirrorX; }
int pc_camera_invert_y(void) { return settings::now.mirrorY; }
int pc_aim_right_stick(void) { return settings::now.aimRight; }
int pc_aim_invert_y(void) { return settings::now.aimMirrorY; }
int pc_camera_shake(void) { return settings::now.shake; }
int pc_dof_enabled(void) { return settings::now.focus; }
float pc_sound_level(int effects) { return settings::loudness(effects ? settings::now.effects : settings::now.music); }

}

// Gyro aiming (platforms/3ds/system/gyro_aim_ctru.cpp): radians, yaw positive to the left, pitch positive down.
namespace dusk::native {
void gyroAimDrop();
bool gyroAimTake(float& yawLeft, float& pitchDown);
}

extern "C" {
void pc_aim_gyro_reset(void) { dusk::native::gyroAimDrop(); }
int pc_aim_gyro_turn(int pad, float* yaw, float* pitch) {
    (void)pad;
    float yawLeft = 0.0f, pitchDown = 0.0f;
    const bool moved = dusk::native::gyroAimTake(yawLeft, pitchDown);
    *yaw = *pitch = 0.0f;
    if (!moved || !settings::now.gyro) return 0;
    constexpr float degreesPerRadian = 57.2957795f;
    const float gain = float(settings::now.gyroSpeed) / 100.0f * (settings::now.gyroInvert ? -1.0f : 1.0f);
    *yaw = yawLeft * degreesPerRadian * gain;
    *pitch = -pitchDown * degreesPerRadian * gain;
    return *yaw != 0.0f || *pitch != 0.0f;
}
}
