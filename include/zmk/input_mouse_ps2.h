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
 * Idle power-saving API
 *
 * These functions are called by the idle-PM module when ZMK activity state
 * transitions between IDLE and ACTIVE. They are safe to call from a work
 * queue but MUST NOT be called from an ISR (they sleep for hundreds of ms
 * while running the TrackPoint Power-On-Reset sequence).
 *
 * They are no-ops (return 0) if CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING
 * is not enabled.
 */
int zmk_mouse_ps2_power_down(void);
int zmk_mouse_ps2_power_up(void);

/*
 * Full device reset (MS_TP_RESET): VCC power-cycle + POR + re-init, equivalent
 * to unplugging and re-plugging the keyboard. Runs on the driver's dedicated
 * maintenance work queue, so it is safe to call from the keymap thread.
 */
int zmk_mouse_ps2_reset_device(void);

/*
 * Slow mode: halves cursor movement while enabled (precise positioning).
 */
int zmk_mouse_ps2_slow_mode_toggle(void);
int zmk_mouse_ps2_slow_mode_set(bool enable);

/*
 * Scroll speed adjustment for scroll mode: offsets the scroll divisor pair.
 * Range -50..+50. Positive = slower scrolling, negative = faster.
 */
int zmk_mouse_ps2_scroll_speed_adjust(int amount);
