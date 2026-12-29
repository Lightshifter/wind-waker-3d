// Included in touch.inc: what the tab OPCIONES offers. Three menus of lines, each with a value to step through like the
// options of Twilight Princess. The two looks of the lower screen (touch.inc, gamepad.inc) draw them and say what was
// touched.
enum Menu { Home, Graphics, Sound, Controls, Gyro };
constexpr const char *menuNames[] = {"Options", "Display", "Sound", "Controls", "Gyro aiming"};
// Controls has a sixth line, "Gyro aiming", which opens the Gyro page (three lines).
int optionCount(int menu) { return menu == Home ? 0 : menu == Controls ? 6 : menu == Gyro ? 3 : menu == Graphics && !os::old3ds() ? 5 : 4; }
constexpr int mostOptions = 5;
// The second line of the screen's menu is the HD mode, which an Old 3DS does not have.
int optionId(int menu, int line) { return menu * 8 + (menu == Graphics && line && os::old3ds() ? line + 1 : line); }

struct Option {
    const char *label, *value;
    int level;    // 0 to settings::kFull, or -1: one of several words
    bool usable;  // The game's own options lie in the save: without a game there is nothing to change
};
Option option(const View &v, int menu, int line) {
    const auto &s = settings::now;
    const auto word = [](const char *label, const char *value, bool usable = true) { return Option{label, usable ? value : "-", -1, usable}; };
    const auto yes = [&](const char *label, bool on) { return word(label, on ? "Yes" : "No"); };
    const auto way = [&](const char *label, bool mirrored) { return word(label, mirrored ? "Inverted" : "Normal"); };
    constexpr const char *sounds[] = {"Mono", "Stereo", "Surround"};
    switch (optionId(menu, line)) {
    case Graphics * 8: return word("Aspect ratio", s.original ? "Original 4:3" : "Wide 5:3");
    case Graphics * 8 + 1: return word("HD mode", s.hd ? "On" : "Off");   // From the next step of the game on
    case Graphics * 8 + 2: return yes("Distance blur", s.focus);
    case Graphics * 8 + 3: return yes("Camera shake", s.shake);
    case Graphics * 8 + 4: return yes("Show FPS", s.rate);
    case Sound * 8: return word("Output", sounds[std::clamp(v.game.sound, 0, 2)], v.game.playing);
    case Sound * 8 + 1: return {"Volume", "", s.volume, true};
    case Sound * 8 + 2: return {"Music", "", s.music, true};
    case Sound * 8 + 3: return {"Effects", "", s.effects, true};
    case Controls * 8: return word("Target lock", v.game.toggle ? "Toggle" : "Hold", v.game.playing);
    case Controls * 8 + 1: return way("Camera X-axis", s.mirrorX);
    case Controls * 8 + 2: return way("Camera Y-axis", s.mirrorY);
    case Controls * 8 + 3: return way("Aim Y-axis", s.aimMirrorY);
    case Controls * 8 + 4: return yes(os::old3ds() ? "Touch aiming" : "C-Stick aiming", s.aimRight);
    case Controls * 8 + 5: return word("Gyro aiming", s.gyro ? "On  >" : "Off  >");
    case Gyro * 8: return word("Gyro aiming", s.gyro ? "On" : "Off");
    case Gyro * 8 + 1: { static char percent[8]; std::snprintf(percent, sizeof percent, "%d%%", s.gyroSpeed); return word("Sensitivity", percent); }
    case Gyro * 8 + 2: return way("Gyro axes", s.gyroInvert);
    }
    return {"", "", -1, false};
}

// One step to the left or right, or a level straight away. What the owner has to know about it, or null.
const char *choose(const View &v, int menu, int line, int by, int level = -1) {
    auto &s = settings::now;
    const auto &g = v.game;
    if (!option(v, menu, line).usable)
        return "Load a game first";
    if (menu == Sound && line == 0)
        return touch::sound((g.sound + by + 3) % 3) ? nullptr : "Not now";
    if (menu == Controls && line == 0)
        return touch::targeting(!g.toggle) ? nullptr : "Not now";
    if (menu == Gyro) {
        if (line == 0) s.gyro = !s.gyro;
        else if (line == 1) s.gyroSpeed = std::clamp(s.gyroSpeed + 10 * (by < 0 ? -1 : 1), 10, 200);
        else s.gyroInvert = !s.gyroInvert;
        settings::changed();
        port::log("option %d of menu %d changed\n", line, menu);
        return nullptr;
    }
    const char *notice = nullptr;
    if (menu == Sound) {
        int &value = line == 1 ? s.volume : line == 2 ? s.music : s.effects;
        value = std::clamp(level >= 0 ? level : value + by, 0, settings::kFull);
    } else if (menu == Graphics && line == 0) {
        // The game places hearts and map when it makes them: once a game has begun, the shape waits for the next start.
        static bool begun;
        begun |= g.playing;
        s.original = !s.original;
        const auto shape = s.original ? picture::Shape::Original : picture::Shape::Wide;
        if (!begun)
            picture::setShape(shape);
        else if (shape != picture::shape())
            notice = "Applies after restart";
    } else {
        bool *graphics[] = {nullptr, &s.hd, &s.focus, &s.shake, &s.rate};
        bool *controls[] = {nullptr, &s.mirrorX, &s.mirrorY, &s.aimMirrorY, &s.aimRight};
        bool *value = menu == Graphics ? graphics[optionId(menu, line) & 7] : controls[line];
        *value = !*value;
    }
    settings::changed();
    port::log("option %d of menu %d changed\n", line, menu);
    return notice;
}

// The lines share the height between the title and the buttons.
int lineHeight(int menu) { return optionCount(menu) > 5 ? 21 : optionCount(menu) > 4 ? 26 : 32; }
int lineAt(int menu, int line) { return (optionCount(menu) > 5 ? 74 : optionCount(menu) > 4 ? 77 : 82) + line * lineHeight(menu); }
int lineOf(int menu, int y) {
    const int from = y - lineAt(menu, 0) + lineHeight(menu) / 2, line = from / lineHeight(menu);
    return from >= 0 && line < optionCount(menu) ? line : -1;
}

void rateText(char (&text)[16]) {
    if (frame.fps > 0) std::snprintf(text, sizeof text, "%d FPS", frame.fps);
    else std::strcpy(text, "-- FPS");
}
