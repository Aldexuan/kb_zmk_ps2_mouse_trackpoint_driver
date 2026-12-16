/*
 * Copyright (c) 2021 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>

int zmk_mouse_ps2_settings_log();
int zmk_mouse_ps2_settings_reset();

int zmk_mouse_ps2_tp_sensitivity_change(int amount);
int zmk_mouse_ps2_tp_neg_inertia_change(int amount);
int zmk_mouse_ps2_tp_value6_upper_plateau_speed_change(int amount);
int zmk_mouse_ps2_tp_pts_threshold_change(int amount);

/*
 * Submits a work item onto the driver's dedicated PS/2 maintenance work queue
 * (single-threaded, low priority). All blocking PS/2 operations (idle
 * power-up/down, full device reset, runtime setting adjustments) must run here
 * instead of the Zephyr system work queue, so they never block ZMK's keyboard
 * input pipeline. Safe to call from any thread context.
 */
struct k_work;
int zmk_mouse_ps2_submit_work(struct k_work *work);

/*
 * Idle handling
 *
 * zmk_mouse_ps2_idle_enter() / _exit() are the only entry points the idle-PM
 * glue module uses; which primitive they call depends on the configured idle
 * mode (ZMK_INPUT_MOUSE_PS2_IDLE_SUSPEND vs the legacy ..._IDLE_POWER_SAVING).
 * Both are safe from a work queue but MUST NOT be called from an ISR: they
 * block for hundreds of milliseconds.
 *
 * With ZMK_INPUT_MOUSE_PS2_IDLE_OFF the glue module is not even compiled, so
 * these are never called from an activity-state change, and they return 0.
 *
 * zmk_mouse_ps2_suspend_transport() / _resume_transport() implement the
 * drift-free mode: reporting off plus a parked bus, VCC untouched, so no
 * Power-On-Reset and therefore no recalibration on wake. They are idempotent.
 */
int zmk_mouse_ps2_idle_enter(void);
int zmk_mouse_ps2_idle_exit(void);

int zmk_mouse_ps2_suspend_transport(void);
int zmk_mouse_ps2_resume_transport(void);

/*
 * Legacy idle power path: cuts VCC. Only used by
 * ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING; kept public because the glue module
 * and out-of-tree code may still call them directly.
 */
int zmk_mouse_ps2_power_down(void);
int zmk_mouse_ps2_power_up(void);

/*
 * Full device reset (MS_TP_RESET): a real VCC power-cycle (rail off, discharge,
 * rail on, wait out the device's own POR, re-detect, restore settings) whenever
 * the devicetree exposes vcc-gpios. Falls back to an RST-only reset otherwise.
 * Runs on the driver's dedicated maintenance work queue, so it is safe to call
 * from the keymap thread.
 */
int zmk_mouse_ps2_reset_device(void);

/*
 * Snipe-mode speed adjustment: steps the geometric divisor ladder up or down.
 * Negative delta = smaller divisor = faster cursor, positive = slower. The
 * initial level is derived from the devicetree snipe-divisor at init.
 */
int zmk_mouse_ps2_snipe_speed_adjust(int delta);

/*
 * Scroll speed adjustment for scroll mode: offsets the scroll divisor pair.
 * Range -50..+50. Positive = slower scrolling, negative = faster.
 */
int zmk_mouse_ps2_scroll_speed_adjust(int amount);

/*
 * Cursor speed gain: a software multiplier applied only to normal (non-snipe,
 * non-scroll) cursor movement, so the pointer can go faster than the hardware
 * sensitivity register (0-255) allows. The gain is a geometric ladder of
 * integer multipliers; level 0 = 1x (no change). It is gated by an on/off
 * state, both of which are persisted.
 *
 * zmk_mouse_ps2_cursor_gain_adjust(): step the gain ladder. Positive delta =
 * larger multiplier = faster. zmk_mouse_ps2_cursor_gain_set_enabled(): turn the
 * gain on or off; when off, cursor movement is 1:1 regardless of the level.
 */
int zmk_mouse_ps2_cursor_gain_adjust(int delta);
int zmk_mouse_ps2_cursor_gain_set_enabled(bool enabled);
