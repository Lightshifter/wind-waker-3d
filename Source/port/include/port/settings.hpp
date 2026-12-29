// What the player chooses on the lower screen, kept in settings.txt beside the save.
//
// The defaults are the original game. The kind of sound and the way of targeting are not here: they belong to the
// game's own save, as on the GameCube. Only `mono` is, which stands for the GameCube's own memory (OSGetSoundMode).
#ifndef WW_PORT_SETTINGS_HPP
#define WW_PORT_SETTINGS_HPP

namespace settings {

constexpr int kFull = 10;            // The loudest

struct Values {
    bool original = false;           // The 4:3 picture; from the next start on (port/picture.hpp)
    bool shake = true, focus = true; // The camera shakes; far things are blurred
    bool hd = false;                 // The light and glow of the Wii U version; New 3DS only (port/hd.hpp)
    bool rate = true;                // The lower screen shows the pictures per second
    bool mirrorX = false, mirrorY = false, aimMirrorY = false, aimRight = false;
    bool mono = false;
    bool gyro = true, gyroInvert = false;  // Gyro aiming in first-person views, on by default; both its axes inverted
    int volume = kFull, music = kFull, effects = kFull;
    int gyroSpeed = 100;             // Gyro aiming sensitivity in percent, 10 to 200
};
extern Values now;                   // Written between two steps of the game, read by every thread

void load(const char* path);         // Remembers the path, too
void changed();                      // Something in `now` is new
void keep(bool atOnce = false);      // Writes the file once the player has stopped changing things. Not for the game's thread
float loudness(int level);           // 0 to 1; every level sounds like the same step

} // namespace settings

#endif // WW_PORT_SETTINGS_HPP
