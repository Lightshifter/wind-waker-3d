/*
 * pc_controls.h - camera, aiming and sound options of the game tree.
 *
 * The player chooses them on the lower screen (port/settings.hpp). Untouched, the camera shakes, no axis is
 * inverted and only the main stick aims, exactly as on the GameCube. The heat haze is always drawn.
 */
#ifndef PC_CONTROLS_H
#define PC_CONTROLS_H

#ifdef __cplusplus
extern "C" {
#endif

int pc_camera_invert_x(void);
int pc_camera_invert_y(void);
int pc_aim_right_stick(void);
int pc_aim_invert_y(void);
int pc_camera_shake(void);
/* What the volume of the music (0) or of the sound effects (1) is multiplied with. */
float pc_sound_level(int effects);
/* The gyroscope's turn since the last call (settings.cpp): a first-person view opens (reset), and
 * each aim step (turn: *yaw in degrees to the left, *pitch in degrees up; 0 when there is none). */
void pc_aim_gyro_reset(void);
int pc_aim_gyro_turn(int pad, float* yaw, float* pitch);
static inline int pc_heat_haze(void) {
    return 1;
}
/* Nonzero when an emitter of that particle user index must not be drawn: never. */
static inline int pc_heat_haze_hidden(unsigned short user_id) {
    (void)user_id;
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* PC_CONTROLS_H */
