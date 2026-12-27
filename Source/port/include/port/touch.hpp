#pragma once
namespace touch {
struct Treasure {
    int sector, number, type, sample, x, y, record;
    bool open, complete, decoded;
    bool operator==(const Treasure&) const = default;
};
struct State {
    bool shards[8], pearls[3];
    bool playing, ready, sea, known[49], songs[6], map, compass, bossKey, toggle;
    int rupees, arrows, bombs, room, slots[56], buttons[3], current, floor, lo, hi;
    int gear[3], sound, hp, maxHp, wallet, wind, counts[56], charts, recovered;
    // Position on the 161-pixel sea chart and forward direction in 1/256 units.
    int chartX, chartY, forwardX, forwardY;
    Treasure treasure[49];
    char stage[12], pattern[6][7];
    static constexpr int kIconSide = 48;
    unsigned short icons[22][kIconSide * kIconSide];
    unsigned char iconAlpha[22][kIconSide * kIconSide];
    unsigned char rooms[154 * 154];
};
void read(State &, bool chart, int floor, bool local);
// Compare the sea chart's drawing inputs only. Item pages and local maps
// have their own publication rules.
inline bool sameSea(const State& a, const State& b) {
    if (!a.playing || !b.playing || !a.sea || !b.sea || a.floor || b.floor ||
        a.room!=b.room || a.chartX!=b.chartX || a.chartY!=b.chartY ||
        a.forwardX!=b.forwardX || a.forwardY!=b.forwardY || a.wind!=b.wind ||
        a.charts!=b.charts || a.recovered!=b.recovered) return false;
    for (int i=0; i<49; ++i) if (a.known[i]!=b.known[i]) return false;
    for (int i=0; i<a.charts; ++i) if (a.treasure[i]!=b.treasure[i]) return false;
    return true;
}
bool showsWallet(); // Queried by the game thread at HUD draw time.
bool takeZoom();
bool equip(int slot, int button);
bool targeting(bool toggle);
bool sound(int mode); // 0 mono, 1 stereo, 2 surround
bool openChart(const Treasure &);
} // namespace touch
