/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Optional glue module: maps ZMK activity state changes onto the driver's idle
 * entry points.
 *
 * Compilation
 * -----------
 * This file is only built for CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_HANDLING, which
 * is set by choosing ZMK_INPUT_MOUSE_PS2_IDLE_SUSPEND or the legacy
 * ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING and is unset for the default
 * ZMK_INPUT_MOUSE_PS2_IDLE_OFF. With the default there is no listener, no
 * subscription and no work item, so an activity state change cannot affect the
 * pointing device in any way.
 *
 * Which primitive runs is decided inside the driver (zmk_mouse_ps2_idle_enter
 * / _exit), so this module stays independent of the selected idle mode:
 *
 *   IDLE_SUSPEND       -> stop reporting + park the bus, keep VCC (no POR)
 *   IDLE_POWER_SAVING  -> the same, then cut VCC (POR + recalibration on wake)
 *
 * Trigger / exit
 * --------------
 * The trigger is ZMK's own activity state machine - the same signal that dims
 * the RGB and eventually enters deep sleep - so there is no extra timer here:
 * CONFIG_ZMK_IDLE_TIMEOUT defines when we act, ZMK_ACTIVITY_ACTIVE undoes it.
 * A dedicated "parked" flag keeps the common case cheap and correct:
 *
 *   - ACTIVE with nothing parked submits no work at all, so normal typing
 *     never touches the PS/2 maintenance queue.
 *   - A repeat IDLE (ZMK can emit several) does not re-enter.
 *   - Both calls block for hundreds of milliseconds, so they are always
 *     submitted to the driver's own queue rather than run in the listener,
 *     which executes in a restricted context on the event thread.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/activity.h>

#include <zmk/input_mouse_ps2.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

static void mouse_ps2_idle_enter_work_cb(struct k_work *work);
static void mouse_ps2_idle_exit_work_cb(struct k_work *work);

static K_WORK_DEFINE(mouse_ps2_idle_enter_work, mouse_ps2_idle_enter_work_cb);
static K_WORK_DEFINE(mouse_ps2_idle_exit_work, mouse_ps2_idle_exit_work_cb);

/*
 * Set as soon as enter work is queued, cleared once exit work succeeds. It
 * means "we consider the device parked", not "the device is definitely
 * parked": if enter reports an error the flag is left set anyway, because the
 * bus is far more likely to be parked than active by that point, and the only
 * safe recovery is to run the exit path and let it re-establish reporting.
 */
static bool mouse_ps2_is_parked = false;

static void mouse_ps2_idle_enter_work_cb(struct k_work *work) {
    ARG_UNUSED(work);

    int err = zmk_mouse_ps2_idle_enter();
    if (err) {
        /* Keep the flag set: the exit path is idempotent and will bring
         * reporting back if it is needed. Clearing it here and then never
         * resuming is what leaves the pointer dead while the keys still work. */
        LOG_WRN("idle enter failed (%d); recovering on the next active state", err);
    }
}

static void mouse_ps2_idle_exit_work_cb(struct k_work *work) {
    ARG_UNUSED(work);

    int err = zmk_mouse_ps2_idle_exit();
    if (err) {
        /* Leave the flag set so the next ACTIVE transition retries. Clearing it
         * would make that retry short-circuit and strand the device. */
        LOG_WRN("idle exit failed (%d)", err);
        return;
    }

    mouse_ps2_is_parked = false;
}

static int mouse_ps2_activity_listener(const zmk_event_t *eh) {
    struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    switch (ev->state) {
    case ZMK_ACTIVITY_ACTIVE:
        /* Nothing to undo unless we parked it. This is the hot path - it runs
         * on every wake from idle - and it must not queue work when idle
         * handling never engaged.
         *
         * The work goes to the driver's PS/2 maintenance queue, never to the
         * system work queue: resuming blocks on PS/2 traffic, and on the system
         * queue that would delay the key-up of the key that woke the board,
         * which the host turns into typematic auto-repeat. */
        if (mouse_ps2_is_parked) {
            /* Queue on the driver's maintenance queue. A negative result means
             * the work was not queued (the return of k_work_submit_* is 1/0 for
             * queued/already-queued and negative on failure); keep the flag set
             * in that case so a later ACTIVE transition tries again instead of
             * leaving the pointer parked forever. */
            if (zmk_mouse_ps2_submit_work(&mouse_ps2_idle_exit_work) < 0) {
                LOG_ERR("Could not queue idle exit; will retry on the next active state");
            }
        }
        break;

    case ZMK_ACTIVITY_IDLE:
    case ZMK_ACTIVITY_SLEEP:
        /* SLEEP is handled the same way as IDLE: on this board the soft-off
         * path removes power entirely and wake re-runs the driver's init
         * thread, so there is nothing for us to restore. Parking the bus on the
         * way in still matters, because it keeps SCL/SDA from back-feeding the
         * TrackPoint through its ESD clamps while the rail collapses. */
        if (!mouse_ps2_is_parked) {
            /* Only claim "parked" once the work is actually queued. Setting the
             * flag unconditionally left it true with nothing pending when the
             * submission failed, so the exit path on the next ACTIVE would run
             * against a bus that was never parked. */
            if (zmk_mouse_ps2_submit_work(&mouse_ps2_idle_enter_work) < 0) {
                LOG_ERR("Could not queue idle entry; device stays active");
            } else {
                mouse_ps2_is_parked = true;
            }
        }
        break;

    default:
        break;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(mouse_ps2_idle_pm, mouse_ps2_activity_listener);
ZMK_SUBSCRIPTION(mouse_ps2_idle_pm, zmk_activity_state_changed);
