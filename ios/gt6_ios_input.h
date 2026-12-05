/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GT6_IOS_INPUT_H
#define GT6_IOS_INPUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Must match Ps3IosPadState in third_party/ps3recomp/libs/input/cellPad.c. */
typedef struct Ps3IosPadState {
    int      connected;
    uint16_t buttons;
    uint8_t  analog_lx;
    uint8_t  analog_ly;
    uint8_t  analog_rx;
    uint8_t  analog_ry;
    uint8_t  trigger_l2;
    uint8_t  trigger_r2;
} Ps3IosPadState;

/* Initialize GCController discovery and optional CoreMotion tilt steering. */
void gt6_ios_input_init(void);
void gt6_ios_input_shutdown(void);

/* Touch HUD state updates (called from UIKit main thread). */
void gt6_ios_touch_set_button(uint16_t mask, int down);
void gt6_ios_touch_set_steer(float x);               /* -1.0 (left) .. +1.0 (right) */
void gt6_ios_touch_set_pedals(float brake, float gas); /* 0.0 .. 1.0 */
void gt6_ios_touch_clear_all(void);

/* Toggle tilt-to-steer via CoreMotion accelerometer/gravity. */
void gt6_ios_set_gyro_steer(int enabled);
int  gt6_ios_get_gyro_steer(void);

/* Returns number of connected Bluetooth/MFi GCControllers (0..4). */
int  gt6_ios_connected_controller_count(void);

/* Hooks called by ps3recomp cellPad.c on iOS. */
void ps3_ios_pad_poll(Ps3IosPadState* out, int port);
void ps3_ios_pad_set_rumble(int port, uint16_t lo, uint16_t hi);

#ifdef __cplusplus
}
#endif

#endif /* GT6_IOS_INPUT_H */
