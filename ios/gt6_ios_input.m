// SPDX-License-Identifier: GPL-2.0-or-later
// Native iOS / iPadOS input bridge: fuses Bluetooth/MFi GCController
// (DualSense, DualShock 4, Xbox Wireless, Backbone, Kishi) + touch controls +
// optional CoreMotion tilt steering into ps3recomp's cellPad HLE.

#import "gt6_ios_input.h"
#import "cellPad.h"

#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#import <CoreMotion/CoreMotion.h>
#import <UIKit/UIKit.h>

#include <math.h>
#include <stdatomic.h>
#include <string.h>

static atomic_uint s_touch_buttons;
static atomic_int  s_touch_steer_q;   /* -1000..+1000 */
static atomic_int  s_touch_brake_q;   /* 0..1000 */
static atomic_int  s_touch_gas_q;     /* 0..1000 */
static atomic_int  s_gyro_enabled;
static atomic_int  s_gyro_steer_q;    /* -1000..+1000 */

static CMMotionManager* s_motion = nil;
static id s_connect_obs = nil;
static id s_disconnect_obs = nil;

static uint8_t float_axis_to_u8(float v, int invert)
{
    if (invert) v = -v;
    if (v < -1.0f) v = -1.0f;
    if (v >  1.0f) v =  1.0f;
    if (fabsf(v) < 0.06f) return 128u;
    int iv = (int)lroundf((v * 0.5f + 0.5f) * 255.0f);
    if (iv < 0) iv = 0;
    if (iv > 255) iv = 255;
    return (uint8_t)iv;
}

static uint8_t float_trig_to_u8(float v)
{
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    int iv = (int)lroundf(v * 255.0f);
    if (iv < 0) iv = 0;
    if (iv > 255) iv = 255;
    return (uint8_t)iv;
}

void gt6_ios_input_init(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        s_connect_obs = [[NSNotificationCenter defaultCenter]
            addObserverForName:GCControllerDidConnectNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification* note) {
                        GCController* c = (GCController*)note.object;
                        NSLog(@"[gt6-ios-input] Controller connected: %@", c.vendorName ?: @"Gamepad");
                    }];
        s_disconnect_obs = [[NSNotificationCenter defaultCenter]
            addObserverForName:GCControllerDidDisconnectNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification* note) {
                        GCController* c = (GCController*)note.object;
                        NSLog(@"[gt6-ios-input] Controller disconnected: %@", c.vendorName ?: @"Gamepad");
                    }];
        [GCController startWirelessControllerDiscoveryWithCompletionHandler:nil];
    });
}

void gt6_ios_input_shutdown(void)
{
    if (s_motion) {
        [s_motion stopDeviceMotionUpdates];
        s_motion = nil;
    }
    atomic_store(&s_gyro_enabled, 0);
}

void gt6_ios_touch_set_button(uint16_t mask, int down)
{
    if (down) atomic_fetch_or(&s_touch_buttons, (unsigned int)mask);
    else      atomic_fetch_and(&s_touch_buttons, ~(unsigned int)mask);
}

void gt6_ios_touch_set_steer(float x)
{
    if (x < -1.0f) x = -1.0f;
    if (x >  1.0f) x =  1.0f;
    atomic_store(&s_touch_steer_q, (int)lroundf(x * 1000.0f));
}

void gt6_ios_touch_set_pedals(float brake, float gas)
{
    if (brake < 0.0f) brake = 0.0f;
    if (brake > 1.0f) brake = 1.0f;
    if (gas < 0.0f) gas = 0.0f;
    if (gas > 1.0f) gas = 1.0f;
    atomic_store(&s_touch_brake_q, (int)lroundf(brake * 1000.0f));
    atomic_store(&s_touch_gas_q,   (int)lroundf(gas * 1000.0f));
}

void gt6_ios_touch_clear_all(void)
{
    atomic_store(&s_touch_buttons, 0u);
    atomic_store(&s_touch_steer_q, 0);
    atomic_store(&s_touch_brake_q, 0);
    atomic_store(&s_touch_gas_q,   0);
}

void gt6_ios_set_gyro_steer(int enabled)
{
    const int on = enabled ? 1 : 0;
    atomic_store(&s_gyro_enabled, on);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (on) {
            if (!s_motion) s_motion = [[CMMotionManager alloc] init];
            if (s_motion.isDeviceMotionAvailable && !s_motion.isDeviceMotionActive) {
                s_motion.deviceMotionUpdateInterval = 1.0 / 60.0;
                [s_motion startDeviceMotionUpdatesToQueue:[NSOperationQueue mainQueue]
                                              withHandler:^(CMDeviceMotion* dm, NSError* err) {
                    (void)err;
                    if (!dm) return;
                    /* Landscape steering wheel tilt from gravity vector:
                     * ±35 deg maps to full lock (-1..+1). */
                    double gx = dm.gravity.x;
                    double gy = dm.gravity.y;
                    double tilt = (gx >= 0.0) ? gy : -gy;
                    float steer = (float)(tilt / 0.58); /* sin(35 deg) ~= 0.574 */
                    if (steer < -1.0f) steer = -1.0f;
                    if (steer >  1.0f) steer =  1.0f;
                    if (fabsf(steer) < 0.05f) steer = 0.0f;
                    atomic_store(&s_gyro_steer_q, (int)lroundf(steer * 1000.0f));
                }];
            }
        } else {
            if (s_motion && s_motion.isDeviceMotionActive) {
                [s_motion stopDeviceMotionUpdates];
            }
            atomic_store(&s_gyro_steer_q, 0);
        }
    });
}

int gt6_ios_get_gyro_steer(void)
{
    return atomic_load(&s_gyro_enabled);
}

int gt6_ios_connected_controller_count(void)
{
    @autoreleasepool {
        return (int)[GCController controllers].count;
    }
}

void ps3_ios_pad_poll(Ps3IosPadState* out, int port)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->analog_lx = out->analog_ly = out->analog_rx = out->analog_ry = 128u;

    @autoreleasepool {
        NSArray<GCController*>* ctrls = [GCController controllers];
        uint16_t btns = 0;
        float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
        float l2 = 0.0f, r2 = 0.0f;
        int connected = 0;

        if (port >= 0 && (NSUInteger)port < ctrls.count) {
            GCController* gc = ctrls[(NSUInteger)port];
            GCExtendedGamepad* gp = gc.extendedGamepad;
            if (gp) {
                connected = 1;
                if (gp.dpad.up.isPressed)    btns |= CELL_PAD_CTRL_UP;
                if (gp.dpad.down.isPressed)  btns |= CELL_PAD_CTRL_DOWN;
                if (gp.dpad.left.isPressed)  btns |= CELL_PAD_CTRL_LEFT;
                if (gp.dpad.right.isPressed) btns |= CELL_PAD_CTRL_RIGHT;

                /* Map Apple GCExtendedGamepad face buttons -> PlayStation layout:
                 * buttonA (bottom) = Cross, buttonB (right) = Circle,
                 * buttonX (left) = Square, buttonY (top) = Triangle. */
                if (gp.buttonA.isPressed) btns |= CELL_PAD_CTRL_CROSS;
                if (gp.buttonB.isPressed) btns |= CELL_PAD_CTRL_CIRCLE;
                if (gp.buttonX.isPressed) btns |= CELL_PAD_CTRL_SQUARE;
                if (gp.buttonY.isPressed) btns |= CELL_PAD_CTRL_TRIANGLE;

                if (gp.leftShoulder.isPressed)  btns |= CELL_PAD_CTRL_L1;
                if (gp.rightShoulder.isPressed) btns |= CELL_PAD_CTRL_R1;
                if (gp.leftTrigger.value  > 0.15f) btns |= CELL_PAD_CTRL_L2;
                if (gp.rightTrigger.value > 0.15f) btns |= CELL_PAD_CTRL_R2;
                if (gp.leftThumbstickButton  && gp.leftThumbstickButton.isPressed)  btns |= CELL_PAD_CTRL_L3;
                if (gp.rightThumbstickButton && gp.rightThumbstickButton.isPressed) btns |= CELL_PAD_CTRL_R3;
                if (gp.buttonMenu.isPressed) btns |= CELL_PAD_CTRL_START;
                if (gp.buttonOptions && gp.buttonOptions.isPressed) btns |= CELL_PAD_CTRL_SELECT;

                lx = gp.leftThumbstick.xAxis.value;
                ly = gp.leftThumbstick.yAxis.value;
                rx = gp.rightThumbstick.xAxis.value;
                ry = gp.rightThumbstick.yAxis.value;
                l2 = gp.leftTrigger.value;
                r2 = gp.rightTrigger.value;
            }
        }

        /* Merge touch & gyro overlay onto port 0 so players can drive seamlessly
         * with touch controls, tilt steering, or a Bluetooth controller at any time. */
        if (port == 0) {
            connected = 1;
            const uint16_t tbtns = (uint16_t)(atomic_load(&s_touch_buttons) & 0xFFFFu);
            btns |= tbtns;

            const float tsteer = (float)atomic_load(&s_touch_steer_q) / 1000.0f;
            const float gsteer = atomic_load(&s_gyro_enabled)
                                     ? ((float)atomic_load(&s_gyro_steer_q) / 1000.0f)
                                     : 0.0f;
            if (fabsf(lx) < 0.08f) {
                if (fabsf(tsteer) >= 0.05f)      lx = tsteer;
                else if (fabsf(gsteer) >= 0.05f) lx = gsteer;
                else if (tbtns & CELL_PAD_CTRL_LEFT)  lx = -1.0f;
                else if (tbtns & CELL_PAD_CTRL_RIGHT) lx =  1.0f;
            }
            if (fabsf(ly) < 0.08f) {
                if (tbtns & CELL_PAD_CTRL_UP)        ly =  1.0f;
                else if (tbtns & CELL_PAD_CTRL_DOWN) ly = -1.0f;
            }

            const float tbrake = (float)atomic_load(&s_touch_brake_q) / 1000.0f;
            const float tgas   = (float)atomic_load(&s_touch_gas_q) / 1000.0f;
            if (tbrake > l2) l2 = tbrake;
            if (tgas   > r2) r2 = tgas;
            if (tbrake > 0.15f) btns |= CELL_PAD_CTRL_L2;
            if (tgas   > 0.15f) btns |= CELL_PAD_CTRL_R2;
        }

        out->connected  = connected;
        out->buttons    = btns;
        out->analog_lx  = float_axis_to_u8(lx, 0);
        out->analog_ly  = float_axis_to_u8(ly, 1); /* GCController +Y is up; PS3 0 is up */
        out->analog_rx  = float_axis_to_u8(rx, 0);
        out->analog_ry  = float_axis_to_u8(ry, 1);
        out->trigger_l2 = float_trig_to_u8(l2);
        out->trigger_r2 = float_trig_to_u8(r2);
    }
}

void ps3_ios_pad_set_rumble(int port, uint16_t lo, uint16_t hi)
{
    (void)port; (void)lo; (void)hi;
    /* Optional CoreHaptics motor bridge can be expanded per GCController.haptics. */
}
