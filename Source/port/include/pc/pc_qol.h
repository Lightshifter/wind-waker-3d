/*
 * pc_qol.h - quality-of-life switches of the game tree.
 *
 * The shared game sources (SwitchWaker's game/) can change text speed, sailing, climbing and more. The New
 * 3DS port plays the original game, so every switch is the constant 0 and the compiler removes the
 * alternative code. Do not turn one on here: a change of behaviour belongs in Docs/DIVERGENCES.md first.
 */
#ifndef PC_QOL_H
#define PC_QOL_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum PcQol {
    PC_QOL_INSTANT_TEXT = 0,
    PC_QOL_FAST_ROLL,
    PC_QOL_FAST_BLOCKS,
    PC_QOL_FAST_GRAPPLE,
    PC_QOL_FAST_CLIMB,
    PC_QOL_FAST_BALLAD,
    PC_QOL_REVEAL_CHART,
    PC_QOL_TINGLE_CHESTS,
    PC_QOL_SAIL,
    PC_QOL_SWING_TURN,
    PC_QOL_NO_SONG_REPLAY,
    PC_QOL_FREE_BOAT,
    PC_QOL_SKIP_INTRO,
    PC_QOL_FIX_BUGS,
    PC_QOLS
} PcQol;

#define PC_QOL_SAIL_SWIFT 1
#define PC_QOL_SAIL_BRISK 2
#define PC_QOL_SAIL_WIND 3

/* WWHD / BetterWW save-compatible QoL switches enabled for this build. */
static inline int pc_qol(PcQol which) {
    switch (which) {
    case PC_QOL_INSTANT_TEXT:
    case PC_QOL_FAST_ROLL:
    case PC_QOL_FAST_BLOCKS:
    case PC_QOL_FAST_GRAPPLE:
    case PC_QOL_FAST_CLIMB:
    case PC_QOL_FAST_BALLAD:
    case PC_QOL_TINGLE_CHESTS:
    case PC_QOL_SWING_TURN:
    case PC_QOL_NO_SONG_REPLAY:
        return 1;
    case PC_QOL_SAIL:
        return PC_QOL_SAIL_SWIFT;
    default:
        return 0;
    }
}
static inline int pc_qol_fast_sail(void) {
    return PC_QOL_SAIL_SWIFT;
}

#ifdef __cplusplus
}
#endif

#endif /* PC_QOL_H */
