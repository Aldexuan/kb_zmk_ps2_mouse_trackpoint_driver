/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zmk_input_mouse_ps2

#include <stdlib.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/ps2.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/util.h>

#include <zmk/event_manager.h>
#include <zmk/activity.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/*
 * Settings
 */

// Delay mouse init to give the mouse time to send the init sequence.
#define ZMK_MOUSE_PS2_INIT_THREAD_DELAY_MS 1000

// How often the driver try to initialize a mouse before we give up.
#define MOUSE_PS2_INIT_ATTEMPTS 10

// Mouse activity packets are at least three bytes.
// This defines how much time between bytes can pass before
// we give up on the packet and start fresh.
#define MOUSE_PS2_TIMEOUT_ACTIVITY_PACKET K_MSEC(500)

// A single packet can encode a movement of up to ±255 counts, but a genuine
// TrackPoint report never gets anywhere near that at normal sample rates.
// Anything beyond this is almost certainly a byte-stream misalignment, so we
// drop the packet and resync instead of forwarding a cursor jump to the host.
#define MOUSE_PS2_MOVEMENT_SANITY_LIMIT 60

// Bytes within one PS/2 packet arrive back-to-back (~1ms apart at the PS/2
// clock rate), whereas consecutive packets are separated by the sample
// interval (~10ms at 100Hz). A gap larger than this therefore means the byte
// we just received starts a new packet rather than continuing the current one,
// which is the only reliable way to recover byte-level alignment: the 3-byte
// packet format has no framing, so a stream that is off by one byte stays off
// by one byte until a boundary is identified this way.
#define MOUSE_PS2_INTER_PACKET_GAP_MS CONFIG_ZMK_INPUT_MOUSE_PS2_INTER_PACKET_GAP_MS

/*
 * Snipe-mode speed ladder.
 *
 * A geometric divisor ladder so each step changes the cursor speed by roughly
 * the same ratio (~0.75x per step), instead of the 1/div hyperbola produced by
 * a linear +/-1 divisor (where 1->2 halves the speed but 15->16 is imperceptible).
 * Level 0 = full speed (divisor 1); higher levels = slower. The devicetree
 * `snipe-divisor` (default 2) is mapped onto the nearest level at init.
 */
static const uint8_t snipe_divisor_table[] = {1, 2, 3, 4, 6, 8, 12, 16, 24, 32};
#define MOUSE_PS2_SNIPE_LEVEL_COUNT ARRAY_SIZE(snipe_divisor_table)

/*
 * Cursor speed gain ladder: a symmetric slow/fast "knob" applied only to normal
 * cursor movement (never snipe or scroll), so the pointer can be driven both
 * slower and faster than the TrackPoint's native output.
 *
 * Each step is a rational multiplier num/den:
 *   - slower-than-1x steps divide with a residue accumulator (same idea as
 *     snipe mode) so small movements are carried instead of floored to zero,
 *     which keeps slow motion smooth;
 *   - faster-than-1x steps use integer multiplication (no residue, no jitter).
 * Level 0 = 1x is the "back to normal" position. Level indices are signed so
 * negative levels mean "slower than normal".
 */
struct cursor_gain_step {
    int16_t num;       /* multiplier numerator */
    int16_t den;       /* multiplier denominator */
    const char *label; /* human-readable speed for logs */
};

static const struct cursor_gain_step cursor_gain_table[] = {
    {1, 4, "0.25x"}, /* level -2 */
    {1, 2, "0.5x"},  /* level -1 */
    {1, 1, "1x"},    /* level  0 */
    {2, 1, "2x"},    /* level +1 */
    {3, 1, "3x"},    /* level +2 */
    {4, 1, "4x"},    /* level +3 */
    {6, 1, "6x"},    /* level +4 */
    {8, 1, "8x"},    /* level +5 */
};
#define MOUSE_PS2_CURSOR_GAIN_LEVEL_COUNT ARRAY_SIZE(cursor_gain_table)
/* Number of "slower than 1x" steps; level 0 (1x) sits right after them. */
#define MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET 2
#define MOUSE_PS2_CURSOR_GAIN_LEVEL_MIN (-MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET)
#define MOUSE_PS2_CURSOR_GAIN_LEVEL_MAX                                             \
    (MOUSE_PS2_CURSOR_GAIN_LEVEL_COUNT - 1 - MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET)

/*
 * PS/2 Defines
 */

// According to the `IBM TrackPoint System Version 4.0 Engineering
// Specification`...
// "The POR shall be timed to occur 600 ms ± 20 % from the time power is
//  applied to the TrackPoint controller."
#define MOUSE_PS2_POWER_ON_RESET_TIME K_MSEC(CONFIG_ZMK_INPUT_MOUSE_PS2_POWER_ON_RESET_TIME)

// Common PS/2 Mouse commands
#define MOUSE_PS2_CMD_GET_DEVICE_ID "\xf2"
#define MOUSE_PS2_CMD_GET_DEVICE_ID_RESP_LEN 1

#define MOUSE_PS2_CMD_SET_SAMPLING_RATE "\xf3"
#define MOUSE_PS2_CMD_SET_SAMPLING_RATE_RESP_LEN 0
#define MOUSE_PS2_CMD_SET_SAMPLING_RATE_DEFAULT 100

#define MOUSE_PS2_CMD_ENABLE_REPORTING "\xf4"
#define MOUSE_PS2_CMD_ENABLE_REPORTING_RESP_LEN 0

#define MOUSE_PS2_CMD_DISABLE_REPORTING "\xf5"
#define MOUSE_PS2_CMD_DISABLE_REPORTING_RESP_LEN 0

#define MOUSE_PS2_CMD_RESEND "\xfe"
#define MOUSE_PS2_CMD_RESEND_RESP_LEN 0

#define MOUSE_PS2_CMD_RESET "\xff"
#define MOUSE_PS2_CMD_RESET_RESP_LEN 0

// Trackpoint Commands
// They can be found in the `IBM TrackPoint System Version 4.0 Engineering
// Specification` (YKT3Eext.pdf)...

#define MOUSE_PS2_CMD_TP_GET_SECONDARY_ID "\xe1"
#define MOUSE_PS2_CMD_TP_GET_SECONDARY_ID_RESP_LEN 2

#define MOUSE_PS2_CMD_TP_GET_ROM_ID "\xe2\x46"
#define MOUSE_PS2_CMD_TP_GET_ROM_ID_RESP_LEN 1

#define MOUSE_PS2_CMD_TP_GET_CONFIG_BYTE "\xe2\x80\x2c"
#define MOUSE_PS2_CMD_TP_GET_CONFIG_BYTE_RESP_LEN 1

#define MOUSE_PS2_CMD_TP_SET_CONFIG_BYTE "\xe2\x81\x2c"
#define MOUSE_PS2_CMD_TP_SET_CONFIG_BYTE_RESP_LEN 0

#define MOUSE_PS2_ST_TP_SENSITIVITY "tp_sensitivity"
#define MOUSE_PS2_CMD_TP_GET_SENSITIVITY "\xe2\x80\x4a"
#define MOUSE_PS2_CMD_TP_GET_SENSITIVITY_RESP_LEN 1

#define MOUSE_PS2_CMD_TP_SET_SENSITIVITY "\xe2\x81\x4a"
#define MOUSE_PS2_CMD_TP_SET_SENSITIVITY_RESP_LEN 0
#define MOUSE_PS2_CMD_TP_SET_SENSITIVITY_MIN 0
#define MOUSE_PS2_CMD_TP_SET_SENSITIVITY_MAX 255
#define MOUSE_PS2_CMD_TP_SET_SENSITIVITY_DEFAULT 255

#define MOUSE_PS2_ST_TP_NEG_INERTIA "tp_neg_inertia"
#define MOUSE_PS2_CMD_TP_GET_NEG_INERTIA "\xe2\x80\x4d"
#define MOUSE_PS2_CMD_TP_GET_NEG_INERTIA_RESP_LEN 1

#define MOUSE_PS2_CMD_TP_SET_NEG_INERTIA "\xe2\x81\x4d"
#define MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_RESP_LEN 0
#define MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_MIN 0
#define MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_MAX 255
#define MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_DEFAULT 0x06

#define MOUSE_PS2_ST_TP_VALUE6 "tp_value6"
#define MOUSE_PS2_CMD_TP_GET_VALUE6_UPPER_PLATEAU_SPEED "\xe2\x80\x60"
#define MOUSE_PS2_CMD_TP_GET_VALUE6_UPPER_PLATEAU_SPEED_RESP_LEN 1

#define MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED "\xe2\x81\x60"
#define MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_RESP_LEN 0
#define MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_MIN 0
#define MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_MAX 255
#define MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_DEFAULT 0x61

#define MOUSE_PS2_ST_TP_PTS_THRESHOLD "tp_pts_threshold"
#define MOUSE_PS2_CMD_TP_GET_PTS_THRESHOLD "\xe2\x80\x5c"
#define MOUSE_PS2_CMD_TP_GET_PTS_THRESHOLD_RESP_LEN 1

#define MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD "\xe2\x81\x5c"
#define MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_RESP_LEN 0
#define MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_MIN 0
#define MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_MAX 255
#define MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_DEFAULT 0x08

// Cursor speed gain (software multiplier, not a TrackPoint register)
#define MOUSE_PS2_ST_CURSOR_GAIN_LEVEL "cursor_gain_level"
#define MOUSE_PS2_ST_CURSOR_GAIN_ENABLED "cursor_gain_enabled"

// Trackpoint Config Bits
#define MOUSE_PS2_TP_CONFIG_BIT_PRESS_TO_SELECT 0x00
#define MOUSE_PS2_TP_CONFIG_BIT_RESERVED 0x01
#define MOUSE_PS2_TP_CONFIG_BIT_BUTTON2 0x02
#define MOUSE_PS2_TP_CONFIG_BIT_INVERT_X 0x03
#define MOUSE_PS2_TP_CONFIG_BIT_INVERT_Y 0x04
#define MOUSE_PS2_TP_CONFIG_BIT_INVERT_Z 0x05
#define MOUSE_PS2_TP_CONFIG_BIT_SWAP_XY 0x06
#define MOUSE_PS2_TP_CONFIG_BIT_FORCE_TRANSPARENT 0x07

// Responses
#define MOUSE_PS2_RESP_SELF_TEST_PASS 0xaa
#define MOUSE_PS2_RESP_SELF_TEST_FAIL 0xfc

/*
 * ZMK Defines
 */

#define MOUSE_PS2_BUTTON_L_IDX 0
#define MOUSE_PS2_BUTTON_R_IDX 1
#define MOUSE_PS2_BUTTON_M_IDX 3

#define MOUSE_PS2_THREAD_STACK_SIZE 2048
#define MOUSE_PS2_THREAD_PRIORITY 10

/*
 * Global Variables
 */

#define MOUSE_PS2_SETTINGS_SUBTREE "mouse_ps2"

/* ============================================================================
 * ⭐⭐⭐ Async Adjustment Execution (Fix Sticky Key Issue)
 * ============================================================================
 * To prevent blocking the ZMK event system (10-20ms), sensitivity adjustments
 * are executed asynchronously in a system work queue.
 * 
 * Problem: PS/2 commands block for 10-20ms, causing:
 *   1. Auto-mouse layer timer to expire prematurely
 *   2. Key release events to be misinterpreted on wrong layer
 *   3. TrackPoint reporting pause to starve the auto-mouse timer
 * 
 * Solution: Submit adjustment requests to work queue, return immediately (<1ms).
 */

static int pending_sensitivity_change = 0;
static K_MUTEX_DEFINE(sensitivity_adjustment_mutex);

static void zmk_mouse_ps2_sensitivity_adjustment_work_handler(struct k_work *work);
static K_WORK_DEFINE(sensitivity_adjustment_work, zmk_mouse_ps2_sensitivity_adjustment_work_handler);

/* ============================================================================
 * ⭐⭐⭐ Dedicated work queue for blocking PS/2 maintenance work
 * ============================================================================
 * Every "heavy" PS/2 operation — idle power-up/down, full device reset and
 * runtime sensitivity/scroll adjustments — performs blocking k_sleep() and
 * blocking PS/2 read/write (each byte can take tens to hundreds of ms, and
 * the wake POR sequence sleeps 600ms+). These MUST NOT run on the Zephyr
 * system work queue, because ZMK's keyboard input pipeline (kscan -> position
 * event -> keymap -> HID) also runs there. If the system work queue is blocked
 * for ~1s during an idle->active wake, the *release* of the very key that woke
 * the board gets stuck behind it, the host never sees the key-up in time and
 * fires typematic auto-repeat (the "first key repeats/stuck on idle wake" bug).
 *
 * A single dedicated, single-threaded queue is used so all PS/2 maintenance
 * work is serialized (they all talk to the same device and must not overlap),
 * while leaving the system work queue free to service keyboard input.
 *
 * Priority is intentionally *below* the system work queue (which defaults to a
 * cooperative priority): these operations spend most of their time sleeping /
 * waiting for the device anyway, so a low preemptible priority guarantees that
 * key scanning always wins the CPU.
 */
#define MOUSE_PS2_WORK_QUEUE_STACK_SIZE 2048
#define MOUSE_PS2_WORK_QUEUE_PRIORITY 10

K_THREAD_STACK_DEFINE(zmk_mouse_ps2_work_queue_stack, MOUSE_PS2_WORK_QUEUE_STACK_SIZE);
static struct k_work_q zmk_mouse_ps2_work_queue;
static bool zmk_mouse_ps2_work_queue_ready = false;

/*
 * Submit a work item to the dedicated PS/2 maintenance queue.
 *
 * Falls back to the system work queue only if the dedicated queue has not been
 * started yet (should never happen in practice: the queue is started during
 * device init at POST_KERNEL, long before any activity-state change or user
 * reset can occur). Exposed via input_mouse_ps2.h so the idle-PM glue module
 * can share the same queue.
 */
int zmk_mouse_ps2_submit_work(struct k_work *work) {
    if (zmk_mouse_ps2_work_queue_ready) {
        return k_work_submit_to_queue(&zmk_mouse_ps2_work_queue, work);
    }

    LOG_WRN("PS/2 work queue not ready yet; falling back to system work queue");
    return k_work_submit(work);
}

typedef enum {
    MOUSE_PS2_PACKET_MODE_PS2_DEFAULT,
    MOUSE_PS2_PACKET_MODE_SCROLL,
} zmk_mouse_ps2_packet_mode;

struct zmk_mouse_ps2_config {
    const struct device *ps2_device;
    struct gpio_dt_spec rst_gpio;
    int rst_gpio_port_num;
    struct gpio_dt_spec vcc_gpio; /* GPIO controlling the device's VCC rail */
    int vcc_gpio_port_num;

    bool scroll_mode;
    bool disable_clicking;
    int sampling_rate;

    bool tp_press_to_select;
    int tp_press_to_select_threshold;
    int tp_sensitivity;
    int tp_neg_inertia;
    int tp_val6_upper_speed;
    bool tp_x_invert;
    bool tp_y_invert;
    bool tp_xy_swap;

    /* Mouse-mode behavior (ported from 0.1's zmk,input-listener-ps2).
     * Scroll / snipe mode are selected either by a physical key position
     * (preferred, zero-latency) or by the highest active layer (fallback). */
    int scroll_mode_key_position; /* -1 = disabled */
    int snipe_mode_key_position;  /* -1 = disabled */
    int scroll_layer;             /* -1 = disabled */
    int snipe_layer;              /* -1 = disabled */
    int scroll_deadzone;
    int scroll_divisor_slow;
    int scroll_divisor_fast;
    int scroll_input_max;
    bool scroll_dominant_axis;
    int snipe_divisor;

    /* Direction correction used by the scroll-conversion path only. Keep in
     * sync with the input-transform / scaler processors on the listener so
     * scroll directions and magnitudes match the cursor. */
    bool xy_swap;
    bool x_invert;
    bool y_invert;
    int scale_multiplier;
    int scale_divisor;
};

struct zmk_mouse_ps2_packet {
    int16_t mov_x;
    int16_t mov_y;
    int8_t scroll;
    bool overflow_x;
    bool overflow_y;
    bool button_l;
    bool button_m;
    bool button_r;
};

struct zmk_mouse_ps2_data {
    const struct device *dev;
    struct gpio_dt_spec rst_gpio; /* GPIO used for Power-On-Reset line */

    K_KERNEL_STACK_MEMBER(thread_stack, MOUSE_PS2_THREAD_STACK_SIZE);
    struct k_thread thread;

    zmk_mouse_ps2_packet_mode packet_mode;
    uint8_t packet_buffer[4];
    int packet_idx;
    struct zmk_mouse_ps2_packet prev_packet;
    struct k_work_delayable packet_buffer_timeout;

    bool button_l_is_held;
    bool button_m_is_held;
    bool button_r_is_held;

    bool activity_reporting_on;
    bool is_trackpoint;
    uint8_t manufacturer_id;
    uint8_t secondary_id;
    uint8_t rom_id;

    uint8_t sampling_rate;
    uint8_t tp_sensitivity;
    uint8_t tp_neg_inertia;
    uint8_t tp_value6;
    uint8_t tp_pts_threshold;

    // Power saving: Track wake-up packets to discard initial drift
    uint8_t wake_up_packets_to_discard;

    // True while SCL/SDA/RX have been parked by a suspend (idle handling or
    // the first half of a VCC power-cycle). Used to make suspend/resume
    // idempotent, so nested callers - e.g. a user reset arriving while the
    // device is already idled - do not queue PS/2 traffic onto a parked bus.
    bool transport_parked;

    // Uptime (ms) at which the previous activity byte was handled. Used to
    // detect the inter-packet gap and recover byte-level alignment.
    uint32_t last_byte_time;

    // Post-wake drift suppression window. While uptime is before this, small
    // movements are treated as TrackPoint recalibration drift and dropped.
    // Zero means "not in a wake window".
    uint32_t wake_deadzone_until;
    uint32_t wake_deadzone_start;

    /* Runtime behavioral state (ported from 0.1's zmk,input-listener-ps2). */
    uint8_t snipe_level;     /* Snipe speed level, index into snipe_divisor_table */
    int16_t snipe_residue_x; /* Snipe horizontal residue accumulator */
    int16_t snipe_residue_y; /* Snipe vertical residue accumulator */
    int16_t scroll_speed_adjustment; /* Scroll divisor offset, -50..+50; positive = slower */

    int8_t cursor_gain_level;    /* Cursor gain level, signed index into cursor_gain_table */
    bool cursor_gain_enabled;    /* Cursor gain on/off (persisted) */
    int32_t cursor_gain_residue_x; /* Cursor gain horizontal residue accumulator */
    int32_t cursor_gain_residue_y; /* Cursor gain vertical residue accumulator */

    bool scroll_mode_key_pressed;  /* Set by the position-state listener */
    bool snipe_mode_key_pressed;   /* Set by the position-state listener */
    bool in_scroll_mode;           /* Scroll mode was active on the previous movement */
    int16_t scroll_residue_x;      /* Horizontal scroll accumulator */
    int16_t scroll_residue_y;      /* Vertical scroll accumulator */
    int64_t scroll_last_activity_ms; /* Watchdog: last scroll processing timestamp */
};

static const struct zmk_mouse_ps2_config zmk_mouse_ps2_config = {
    .ps2_device = DEVICE_DT_GET(DT_INST_PHANDLE(0, ps2_device)),

#if DT_INST_NODE_HAS_PROP(0, rst_gpios)
    .rst_gpio = GPIO_DT_SPEC_INST_GET(0, rst_gpios),
    .rst_gpio_port_num = DT_PROP(DT_INST_PHANDLE(0, rst_gpios), port),
#else
    .rst_gpio =
        {
            .port = NULL,
            .pin = 0,
            .dt_flags = 0,
        },
    .rst_gpio_port_num = 0,
#endif

#if DT_INST_NODE_HAS_PROP(0, vcc_gpios)
    .vcc_gpio = GPIO_DT_SPEC_INST_GET(0, vcc_gpios),
    .vcc_gpio_port_num = DT_PROP(DT_INST_PHANDLE(0, vcc_gpios), port),
#else
    .vcc_gpio =
        {
            .port = NULL,
            .pin = 0,
            .dt_flags = 0,
        },
    .vcc_gpio_port_num = 0,
#endif

    .scroll_mode = DT_INST_PROP_OR(0, scroll_mode, false),
    .disable_clicking = DT_INST_PROP_OR(0, disable_clicking, false),
    .sampling_rate = DT_INST_PROP_OR(0, sampling_rate, MOUSE_PS2_CMD_SET_SAMPLING_RATE_DEFAULT),
    .tp_press_to_select = DT_INST_PROP_OR(0, tp_press_to_select, false),
    .tp_press_to_select_threshold = DT_INST_PROP_OR(0, tp_press_to_select_threshold, -1),
    .tp_sensitivity = DT_INST_PROP_OR(0, tp_sensitivity, -1),
    .tp_neg_inertia = DT_INST_PROP_OR(0, tp_neg_inertia, -1),
    .tp_val6_upper_speed = DT_INST_PROP_OR(0, tp_val6_upper_speed, -1),
    .tp_x_invert = DT_INST_PROP_OR(0, tp_x_invert, false),
    .tp_y_invert = DT_INST_PROP_OR(0, tp_y_invert, false),
    .tp_xy_swap = DT_INST_PROP_OR(0, tp_xy_swap, false),

    .scroll_mode_key_position = DT_INST_PROP_OR(0, scroll_mode_key_position, -1),
    .snipe_mode_key_position = DT_INST_PROP_OR(0, snipe_mode_key_position, -1),
    .scroll_layer = DT_INST_PROP_OR(0, scroll_layer, -1),
    .snipe_layer = DT_INST_PROP_OR(0, snipe_layer, -1),
    .scroll_deadzone = DT_INST_PROP_OR(0, scroll_deadzone, 2),
    .scroll_divisor_slow = DT_INST_PROP_OR(0, scroll_divisor_slow, 60),
    .scroll_divisor_fast = DT_INST_PROP_OR(0, scroll_divisor_fast, 20),
    .scroll_input_max = DT_INST_PROP_OR(0, scroll_input_max, 128),
    .scroll_dominant_axis = DT_INST_PROP_OR(0, scroll_dominant_axis, false),
    .snipe_divisor = DT_INST_PROP_OR(0, snipe_divisor, 2),
    .xy_swap = DT_INST_PROP_OR(0, xy_swap, false),
    .x_invert = DT_INST_PROP_OR(0, x_invert, false),
    .y_invert = DT_INST_PROP_OR(0, y_invert, false),
    .scale_multiplier = DT_INST_PROP_OR(0, scale_multiplier, 1),
    .scale_divisor = DT_INST_PROP_OR(0, scale_divisor, 1),
};

static struct zmk_mouse_ps2_data zmk_mouse_ps2_data = {
    .packet_mode = MOUSE_PS2_PACKET_MODE_PS2_DEFAULT,
    .packet_idx = 0,
    .prev_packet =
        {
            .button_l = false,
            .button_r = false,
            .button_m = false,
            .overflow_x = 0,
            .overflow_y = 0,
            .mov_x = 0,
            .mov_y = 0,
            .scroll = 0,
        },

    .button_l_is_held = false,
    .button_m_is_held = false,
    .button_r_is_held = false,

    // Data reporting is disabled on init
    .activity_reporting_on = false,

    // Device Info
    .is_trackpoint = false,
    .manufacturer_id = 0x0,
    .secondary_id = 0x0,
    .rom_id = 0x0,

    // PS2 devices initialize with this rate
    .sampling_rate = MOUSE_PS2_CMD_SET_SAMPLING_RATE_DEFAULT,
    .tp_sensitivity = MOUSE_PS2_CMD_TP_SET_SENSITIVITY_DEFAULT,
    .tp_neg_inertia = MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_DEFAULT,
    .tp_value6 = MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_DEFAULT,
    .tp_pts_threshold = MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_DEFAULT,

    // Cursor gain defaults to "off at 1x" so a fresh boot behaves exactly as
    // before this feature existed.
    .cursor_gain_level = 0,
    .cursor_gain_enabled = false,
};

static int allowed_sampling_rates[] = {
    10, 20, 40, 60, 80, 100, 200,
};

/*
 * Function Definitions
 */

int zmk_mouse_ps2_settings_save();
void zmk_mouse_ps2_apply_tp_settings(void);

/*
 * Helpers
 */

#define MOUSE_PS2_GET_BIT(data, bit_pos) ((data >> bit_pos) & 0x1)
#define MOUSE_PS2_SET_BIT(data, bit_val, bit_pos) (data |= (bit_val) << bit_pos)

/*
 * Mouse Activity Packet Reading
 */

void zmk_mouse_ps2_activity_process_cmd(zmk_mouse_ps2_packet_mode packet_mode, uint8_t packet_state,
                                        uint8_t packet_x, uint8_t packet_y, uint8_t packet_extra);
void zmk_mouse_ps2_activity_abort_cmd();
void zmk_mouse_ps2_activity_move_mouse(int16_t mov_x, int16_t mov_y);
void zmk_mouse_ps2_activity_scroll(int8_t scroll_y);
void zmk_mouse_ps2_activity_click_buttons(bool button_l, bool button_m, bool button_r);
void zmk_mouse_ps2_activity_reset_packet_buffer();
struct zmk_mouse_ps2_packet
zmk_mouse_ps2_activity_parse_packet_buffer(zmk_mouse_ps2_packet_mode packet_mode,
                                           uint8_t packet_state, uint8_t packet_x, uint8_t packet_y,
                                           uint8_t packet_extra);
void zmk_mouse_ps2_activity_toggle_layer();

void zmk_mouse_ps2_release_all_buttons(void);
void zmk_mouse_ps2_request_wake_up_discard(uint8_t packets);
void zmk_mouse_ps2_activity_reset_prev_packet(void);
void zmk_mouse_ps2_start_wake_deadzone(void);
static void zmk_mouse_ps2_vcc_set(bool powered);

/* Defined with the power-management block further down; forward declared
 * because the idle power-up path shares the same strict post-POR handshake. */
static int zmk_mouse_ps2_power_cycle_handshake(const struct device *dev);

// Called by the PS/2 driver whenver the mouse sends a byte and
// reporting is enabled through `zmk_mouse_ps2_activity_reporting_enable`.
void zmk_mouse_ps2_activity_callback(const struct device *ps2_device, uint8_t byte) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    k_work_cancel_delayable(&data->packet_buffer_timeout);

    /* Byte-level resynchronisation.
     *
     * If we are mid-packet but a long gap has elapsed since the previous byte,
     * the bytes we already buffered belong to an earlier packet that never
     * completed, and this byte is the start of a fresh one. Re-anchoring here
     * is what actually fixes a one-byte misalignment: discarding whole packets
     * cannot, because it removes bytes in groups of three at the wrong offset
     * and preserves the misalignment exactly.
     *
     * We only re-anchor when this byte also passes the bit-3 test below, i.e.
     * when it is plausible as a first byte. Without that guard a merely slow
     * work queue could drop a perfectly good partial packet and create the very
     * misalignment we are trying to remove. The timestamp is taken here rather
     * than in the UART ISR, so the measured gap includes work-queue latency;
     * that is why the threshold is tunable and defaults well above the ~1ms
     * intra-packet spacing.
     */
    uint32_t now = k_uptime_get_32();
    if (data->packet_idx != 0 && (now - data->last_byte_time) >= MOUSE_PS2_INTER_PACKET_GAP_MS &&
        MOUSE_PS2_GET_BIT(byte, 3) == 1) {
        LOG_DBG("Inter-packet gap of %ums at idx=%d; re-anchoring packet start",
                now - data->last_byte_time, data->packet_idx);
        zmk_mouse_ps2_activity_reset_packet_buffer();
    }
    data->last_byte_time = now;

    // LOG_DBG("Received mouse movement data: 0x%x", byte);

    data->packet_buffer[data->packet_idx] = byte;

    if (data->packet_idx == 0) {

        // Bit 3 of the first command byte should always be 1
        // If it is not, then we are definitely out of alignment.
        // So we ask the device to resend the entire 3-byte command
        // again.
        int alignment_bit = MOUSE_PS2_GET_BIT(byte, 3);
        if (alignment_bit != 1) {

            zmk_mouse_ps2_activity_abort_cmd("Bit 3 of packet is 0 instead of 1");
            return;
        }
    } else if (data->packet_idx == 1) {
        // Do nothing
    } else if ((data->packet_mode == MOUSE_PS2_PACKET_MODE_PS2_DEFAULT && data->packet_idx == 2) ||
               (data->packet_mode == MOUSE_PS2_PACKET_MODE_SCROLL && data->packet_idx == 3)) {

        zmk_mouse_ps2_activity_process_cmd(data->packet_mode, data->packet_buffer[0],
                                           data->packet_buffer[1], data->packet_buffer[2],
                                           data->packet_buffer[3]);
        zmk_mouse_ps2_activity_reset_packet_buffer();
        return;
    }

    data->packet_idx += 1;

    k_work_schedule(&data->packet_buffer_timeout, MOUSE_PS2_TIMEOUT_ACTIVITY_PACKET);
}

void zmk_mouse_ps2_activity_abort_cmd(char *reason) {
#if IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_RESEND_ON_ABORT)
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    const struct device *ps2_device = config->ps2_device;

    LOG_ERR("PS/2 Mouse cmd buffer is out of alignment. Requesting resend: %s", reason);
    ps2_write(ps2_device, MOUSE_PS2_CMD_RESEND[0]);
#else
    /* 0.1 robustness strategy (default): do NOT request a resend here.
     *
     * The device is already mid-stream when the misalignment is noticed, and an
     * extra 0xFE makes it inject the retransmitted bytes into a stream that is
     * still running, which compounds the byte shift instead of removing it.
     * Recovery is handled by the bit-3 alignment check, the inter-packet gap
     * re-anchor and the packet timeout instead. Enable
     * ZMK_INPUT_MOUSE_PS2_RESEND_ON_ABORT to restore the upstream 0.3 behaviour. */
    LOG_ERR("PS/2 Mouse cmd buffer is out of alignment. Ignoring (resend disabled): %s", reason);
#endif

    zmk_mouse_ps2_activity_reset_packet_buffer();
}

#if IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_ENABLE_PS2_RESEND_CALLBACK)

// Called if the PS/2 driver encounters a transmission error and asks the
// device to resend the packet.
// The device will resend all bytes of the packet. So we need to reset our
// buffer.
void zmk_mouse_ps2_activity_resend_callback(const struct device *ps2_device) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    LOG_WRN("Mouse movement cmd had transmission error on idx=%d", data->packet_idx);

    zmk_mouse_ps2_activity_reset_packet_buffer();
}

#endif /* IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_ENABLE_PS2_RESEND_CALLBACK) */

// Called if no new byte arrives within
// MOUSE_PS2_TIMEOUT_ACTIVITY_PACKET
void zmk_mouse_ps2_activity_packet_timout(struct k_work *item) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    LOG_DBG("Mouse movement cmd timed out on idx=%d", data->packet_idx);

    // Reset the cmd buffer in case we are out of alignment.
    // This way if the mouse ever gets out of alignment, the user
    // can reset it by just not moving it for a second.
    zmk_mouse_ps2_activity_reset_packet_buffer();

    // The stream has stopped, so the delta baseline is stale. Drop it too, or
    // the first packet after the pause gets measured against an arbitrarily old
    // one and can be discarded as a bogus jump.
    zmk_mouse_ps2_activity_reset_prev_packet();
}

void zmk_mouse_ps2_activity_reset_packet_buffer() {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    data->packet_idx = 0;
    memset(data->packet_buffer, 0x0, sizeof(data->packet_buffer));
}

/*
 * Drop the delta baseline used by the movement-jump heuristic.
 *
 * prev_packet only means anything for packets that are adjacent in time. After
 * an inter-packet timeout the next packet may be minutes newer, so comparing
 * against the stale one is meaningless — and actively harmful, because the
 * x_delta/y_delta check would reject the user's first real movement after a
 * pause as a "malformed packet". Zeroing it makes the first packet after a gap
 * compare against a neutral baseline instead.
 */
void zmk_mouse_ps2_activity_reset_prev_packet() {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    memset(&data->prev_packet, 0x0, sizeof(data->prev_packet));
}

/*
 * Request that the next `packets` activity packets be dropped.
 *
 * This only ever *raises* the counter. Several stages of a single wake
 * sequence each ask for a discard window (POR, power_up, reporting_enable),
 * and they run in an order that is not fully fixed. A plain assignment let a
 * later stage silently shrink an earlier stage's larger request, so the
 * effective window was whatever happened to run last rather than what any
 * caller asked for. Taking the maximum makes the widest request win no matter
 * how the stages are ordered.
 */
void zmk_mouse_ps2_request_wake_up_discard(uint8_t packets) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (packets > data->wake_up_packets_to_discard) {
        data->wake_up_packets_to_discard = packets;
    }
}

/*
 * Open the post-wake drift-suppression window.
 *
 * A TrackPoint re-establishes its strain-gauge zero baseline every time it goes
 * through power-on reset. If anything is loading the stick while that happens
 * the baseline latches slightly off, and the device then emits a steady stream
 * of small non-zero deltas until its internal drift correction re-converges —
 * roughly one to two seconds of the cursor sliding on its own.
 *
 * Discarding whole packets cannot fix this well: the drift lasts far longer
 * than a sensible discard window, and a window wide enough to cover it also
 * swallows the first movement the user actually intends. A magnitude deadzone
 * separates the two instead, because drift and intent differ in amplitude
 * (drift is a couple of counts, a deliberate push is much larger).
 *
 * The threshold decays linearly to zero across the window rather than being
 * switched off at the end, so sensitivity is restored gradually instead of
 * changing abruptly under the user's finger.
 */
void zmk_mouse_ps2_start_wake_deadzone(void) {
#if CONFIG_ZMK_INPUT_MOUSE_PS2_WAKE_DEADZONE_MS > 0
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    data->wake_deadzone_start = k_uptime_get_32();
    data->wake_deadzone_until =
        data->wake_deadzone_start + CONFIG_ZMK_INPUT_MOUSE_PS2_WAKE_DEADZONE_MS;

    LOG_DBG("Wake drift deadzone active for %dms (threshold %d)",
            CONFIG_ZMK_INPUT_MOUSE_PS2_WAKE_DEADZONE_MS,
            CONFIG_ZMK_INPUT_MOUSE_PS2_WAKE_DEADZONE_THRESHOLD);
#endif
}

/*
 * Current deadzone threshold, or 0 when the window is closed / disabled.
 * Ramps from the configured value down to 0 over the window.
 */
static int zmk_mouse_ps2_wake_deadzone_threshold(void) {
#if CONFIG_ZMK_INPUT_MOUSE_PS2_WAKE_DEADZONE_MS > 0
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (data->wake_deadzone_until == 0) {
        return 0;
    }

    uint32_t now = k_uptime_get_32();

    /* Signed comparison so this still terminates correctly if uptime wraps. */
    if ((int32_t)(now - data->wake_deadzone_until) >= 0) {
        data->wake_deadzone_until = 0;
        LOG_DBG("Wake drift deadzone expired");
        return 0;
    }

    uint32_t elapsed = now - data->wake_deadzone_start;
    uint32_t total = data->wake_deadzone_until - data->wake_deadzone_start;
    int full = CONFIG_ZMK_INPUT_MOUSE_PS2_WAKE_DEADZONE_THRESHOLD;

    /* Linear ramp: full at the start of the window, 0 at its end. */
    return (int)((full * (total - elapsed)) / total);
#else
    return 0;
#endif
}

void zmk_mouse_ps2_activity_process_cmd(zmk_mouse_ps2_packet_mode packet_mode, uint8_t packet_state,
                                        uint8_t packet_x, uint8_t packet_y, uint8_t packet_extra) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    // Discard initial packets after wake-up to avoid drift/desync
    if (data->wake_up_packets_to_discard > 0) {
        data->wake_up_packets_to_discard--;
        LOG_DBG("Discarding wake-up packet (%d remaining)", data->wake_up_packets_to_discard);
        return;
    }

    struct zmk_mouse_ps2_packet packet;
    packet = zmk_mouse_ps2_activity_parse_packet_buffer(packet_mode, packet_state, packet_x,
                                                        packet_y, packet_extra);

    int x_delta = abs(data->prev_packet.mov_x - packet.mov_x);
    int y_delta = abs(data->prev_packet.mov_y - packet.mov_y);

    LOG_DBG("Got mouse activity cmd "
            "(mov_x=%d, mov_y=%d, o_x=%d, o_y=%d, scroll=%d, "
            "b_l=%d, b_m=%d, b_r=%d) and ("
            "x_delta=%d, y_delta=%d)",
            packet.mov_x, packet.mov_y, packet.overflow_x, packet.overflow_y, packet.scroll,
            packet.button_l, packet.button_m, packet.button_r, x_delta, y_delta);

    /* Overflow on both axes at once is not something a TrackPoint reports in
     * normal operation; it is the fingerprint of a protocol byte that leaked
     * into the packet stream and got decoded as a state byte.
     *
     * The concrete case: ps2_uart's write path waits up to 300ms for a command
     * ACK (PS2_UART_TIMEOUT_WRITE_AWAIT_RESPONSE) and then clears
     * write_awaits_resp regardless of whether the ACK arrived. An ACK that
     * shows up after that deadline is no longer recognised as a write response,
     * so it is delivered to us as ordinary data. 0xFA decodes as
     * button_r=1, both sign bits set and both overflow bits set — a stuck right
     * button plus a large negative jump on both axes — and its bit 3 is 1, so
     * the alignment check waves it through. It also shifts every following
     * packet by one byte.
     *
     * This check is deliberately outside ENABLE_ERROR_MITIGATION (which
     * defaults to n): the stray-ACK path above exists regardless of which PS/2
     * transport is in use, so gating the only cheap detector for it behind an
     * off-by-default option leaves the failure completely unguarded. */
    if (packet.overflow_x == 1 && packet.overflow_y == 1) {
        LOG_WRN("Detected overflow in both x and y. "
                "Probably mistransmission. Aborting...");

        /* Clear anything a previous misaligned packet may have latched, for the
         * same reason as in the movement sanity check below. */
        zmk_mouse_ps2_release_all_buttons();

        zmk_mouse_ps2_activity_abort_cmd("Overflow in both x and y");
        return;
    }

#if IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_ENABLE_ERROR_MITIGATION)
    // If the mouse exceeds the allowed threshold of movement, it's probably
    // a mistransmission or misalignment.
    // But we only do this check if there was prior movement that wasn't
    // reset in `zmk_mouse_ps2_activity_packet_timout`.
    if ((packet.mov_x != 0 && packet.mov_y != 0) && (x_delta > 150 || y_delta > 150)) {
        LOG_WRN("Detected malformed packet with "
                "(mov_x=%d, mov_y=%d, o_x=%d, o_y=%d, scroll=%d, "
                "b_l=%d, b_m=%d, b_r=%d) and ("
                "x_delta=%d, y_delta=%d)",
                packet.mov_x, packet.mov_y, packet.overflow_x, packet.overflow_y, packet.scroll,
                packet.button_l, packet.button_m, packet.button_r, x_delta, y_delta);
        zmk_mouse_ps2_activity_abort_cmd("Exceeds movement threshold.");
        return;
    }
#endif

    // Safety check: if movement is unreasonably large, it's likely a desync
    // artifact. This must run BEFORE we report anything, otherwise the bogus
    // jump has already reached the host and resyncing afterwards is pointless.
    if (abs(packet.mov_x) > MOUSE_PS2_MOVEMENT_SANITY_LIMIT ||
        abs(packet.mov_y) > MOUSE_PS2_MOVEMENT_SANITY_LIMIT) {
        LOG_WRN("Detected abnormal movement (x=%d, y=%d), forcing resync.", packet.mov_x,
                packet.mov_y);

        // Force reset the packet buffer to regain synchronization
        zmk_mouse_ps2_activity_reset_packet_buffer();

        /* A packet this malformed means the byte stream is misaligned, and a
         * misaligned state byte decodes random bits as button presses. If we
         * simply returned here, a phantom press latched by an earlier packet
         * would never see its release: every packet in the desync burst gets
         * rejected at this very check, so click_buttons() is never reached and
         * the host stays stuck in a drag for the whole burst.
         *
         * Movement from this packet is untrustworthy, but "release" is the
         * safe direction regardless of alignment, so we always let it through.
         * We never latch a *press* from an untrusted packet. */
        zmk_mouse_ps2_release_all_buttons();

        /* Recovery policy: go through the same abort path as every other
         * misalignment, instead of writing 0xFE directly from here.
         *
         * This function runs on the packet callback queue, and a ps2_write() is
         * a fully blocking transaction: it holds the write mutex, reconfigures
         * pinctrl to write mode and can wait up to 5 x (byte + 300ms) for an
         * ACK. Doing that while the device is still streaming means every byte
         * that arrives meanwhile is lost, which makes the desync worse and
         * stalls the pointer for over a second. With
         * CONFIG_ZMK_INPUT_MOUSE_PS2_RESEND_ON_ABORT the abort path still sends
         * the 0xFE, so the old behaviour remains available. */
        zmk_mouse_ps2_activity_abort_cmd("Abnormal movement");

        // Deliberately do not store this packet as prev_packet: it is garbage,
        // and using it as the delta baseline would make the next legitimate
        // packet look like a huge jump too.
        return;
    }

    /* Post-wake drift suppression. Only movement is gated: buttons stay fully
     * live, because a click is unambiguous intent that must never be swallowed,
     * and drift never produces one.
     *
     * The test requires *both* axes to be drift-sized before either is zeroed,
     * rather than gating each axis on its own. Independent per-axis gating would
     * turn a slow diagonal push of e.g. (2,3) into (0,3) and visibly skew the
     * direction; treating the packet as a unit keeps the vector intact and only
     * drops it when the whole movement is within drift amplitude. */
    int deadzone = zmk_mouse_ps2_wake_deadzone_threshold();
    if (deadzone > 0) {
        if (abs(packet.mov_x) <= deadzone && abs(packet.mov_y) <= deadzone) {
            LOG_DBG("Wake deadzone (%d) suppressed drift (x=%d, y=%d)", deadzone, packet.mov_x,
                    packet.mov_y);
            packet.mov_x = 0;
            packet.mov_y = 0;
        } else {
            /* Real movement means the user has taken over; the baseline
             * question is moot from here on, so close the window early rather
             * than keep attenuating what they are doing. */
            LOG_DBG("Wake deadzone released early by real movement (x=%d, y=%d)", packet.mov_x,
                    packet.mov_y);
            data->wake_deadzone_until = 0;
        }
    }

    zmk_mouse_ps2_activity_move_mouse(packet.mov_x, packet.mov_y);
    zmk_mouse_ps2_activity_click_buttons(packet.button_l, packet.button_m, packet.button_r);

    data->prev_packet = packet;
}

struct zmk_mouse_ps2_packet
zmk_mouse_ps2_activity_parse_packet_buffer(zmk_mouse_ps2_packet_mode packet_mode,
                                           uint8_t packet_state, uint8_t packet_x, uint8_t packet_y,
                                           uint8_t packet_extra) {
    struct zmk_mouse_ps2_packet packet;

    packet.button_l = MOUSE_PS2_GET_BIT(packet_state, 0);
    packet.button_r = MOUSE_PS2_GET_BIT(packet_state, 1);
    packet.button_m = MOUSE_PS2_GET_BIT(packet_state, 2);
    packet.overflow_x = MOUSE_PS2_GET_BIT(packet_state, 6);
    packet.overflow_y = MOUSE_PS2_GET_BIT(packet_state, 7);
    packet.scroll = 0;

    // The coordinates are delivered as a signed 9bit integers.
    // But a PS/2 packet is only 8 bits, so the most significant
    // bit with the sign is stored inside the state packet.
    //
    // Since we are converting the uint8_t into a int16_t
    // we must pad the unused most significant bits with
    // the sign bit.
    //
    // Example:
    //                              ↓ x sign bit
    //  - State: 0x18 (          0001 1000)
    //                             ↑ y sign bit
    //  - X:     0xfd (          1111 1101) / decimal 253
    //  - New X:      (1111 1111 1111 1101) / decimal -3
    //
    //  - Y:     0x02 (          0000 0010) / decimal 2
    //  - New Y:      (0000 0000 0000 0010) / decimal 2
    //
    // The code below creates a signed int and is from...
    // https://wiki.osdev.org/PS/2_Mouse
    packet.mov_x = packet_x - ((packet_state << 4) & 0x100);
    packet.mov_y = packet_y - ((packet_state << 3) & 0x100);

    // If packet mode scroll or scroll+5 buttons is used,
    // then the first 4 bit of the extra byte are used for the
    // scroll wheel. It is a signed number with the rango of
    // -8 to +7.
    if (packet_mode == MOUSE_PS2_PACKET_MODE_SCROLL) {
        MOUSE_PS2_SET_BIT(packet.scroll, MOUSE_PS2_GET_BIT(packet_extra, 0), 0);
        MOUSE_PS2_SET_BIT(packet.scroll, MOUSE_PS2_GET_BIT(packet_extra, 1), 1);
        MOUSE_PS2_SET_BIT(packet.scroll, MOUSE_PS2_GET_BIT(packet_extra, 2), 2);
        packet.scroll = packet_extra - ((packet.scroll << 3) & 0x100);
    }

    return packet;
}

/*
 * Mouse Moving and Clicking
 */

static bool zmk_mouse_ps2_is_non_zero_1d_movement(int16_t speed) { return speed != 0; }

/*
 * Mouse-mode state helpers (0.1 parity).
 *
 * Scroll / snipe mode are controlled the same way as in 0.1's
 * zmk,input-listener-ps2: either by a physical key position (preferred,
 * zero-latency) or by the highest active layer (fallback). The settings live
 * on the zmk,input-mouse-ps2 node.
 */
/*
 * True when the highest active layer is the given devicetree layer position.
 *
 * Newer ZMK splits layers into a stable layer ID and a reorderable layer
 * index (DYA Studio enables layer reordering). zmk_keymap_highest_layer_active()
 * returns the current index, while the devicetree scroll/snipe-layer values
 * identify layers by their stable ID, so translate before comparing.
 */
static bool zmk_mouse_ps2_highest_layer_is(int layer) {
    zmk_keymap_layer_index_t highest = zmk_keymap_highest_layer_active();

    return zmk_keymap_layer_index_to_id(highest) == (zmk_keymap_layer_id_t)layer;
}

static bool zmk_mouse_ps2_in_scroll_mode(const struct zmk_mouse_ps2_config *config,
                                         struct zmk_mouse_ps2_data *data) {
    if (config->scroll_mode_key_position >= 0) {
        return data->scroll_mode_key_pressed;
    }
    if (config->scroll_layer >= 0) {
        return zmk_mouse_ps2_highest_layer_is(config->scroll_layer);
    }
    return false;
}

static bool zmk_mouse_ps2_in_snipe_mode(const struct zmk_mouse_ps2_config *config,
                                        struct zmk_mouse_ps2_data *data) {
    if (config->snipe_mode_key_position >= 0) {
        return data->snipe_mode_key_pressed;
    }
    if (config->snipe_layer >= 0) {
        return zmk_mouse_ps2_highest_layer_is(config->snipe_layer);
    }
    return false;
}

/*
 * Scroll-mode pipeline (ported 1:1 from 0.1's input-listener-ps2 sync block).
 *
 * Converts the packet's (mov_x, mov_y) into horizontal/vertical wheel events:
 *   - 0.1 applied xy-swap / x-invert / y-invert / scale per event before
 *     converting X -> HWHEEL and Y -> WHEEL. The same corrections are applied
 *     here from the driver's copies of those settings, so scroll directions
 *     and magnitudes match 0.1 exactly. (The official input processors only
 *     match INPUT_REL_X/Y, so they never touch these wheel events.)
 *   - dominant-axis locking (3:2), deadzone + residue damping, hybrid divisor
 *     curve, zero-crossing protection, residue watchdog and a per-frame output
 *     clamp - all identical to 0.1.
 * Wheel codes are mapped by the official listener exactly like 0.1 mapped its
 * own output: HWHEEL -> scroll_set.x, WHEEL -> scroll_set.y.
 */
static void zmk_mouse_ps2_scroll_process(const struct zmk_mouse_ps2_config *config,
                                         struct zmk_mouse_ps2_data *data, int16_t mov_x,
                                         int16_t mov_y) {
    /* Divisor sanity. These all come straight from devicetree and the hybrid
     * divisor curve below divides by them on every packet: a 0 in
     * scale-divisor or scroll-input-max would trap the CPU with a divide-by-zero
     * on Cortex-M (UsageFault -> hang) instead of merely misbehaving. */
    const int scale_divisor = config->scale_divisor > 0 ? config->scale_divisor : 1;
    const int32_t input_max = config->scroll_input_max > 0 ? config->scroll_input_max : 128;

    /* 0.1 event filter: swap -> invert -> scale, then axis conversion. */
    int k_x = config->xy_swap ? (config->y_invert ? -1 : 1) : (config->x_invert ? -1 : 1);
    int k_y = config->xy_swap ? (config->x_invert ? -1 : 1) : (config->y_invert ? -1 : 1);
    int vx = (int)(((int32_t)mov_x * k_x * config->scale_multiplier) / scale_divisor);
    int vy = (int)(((int32_t)mov_y * k_y * config->scale_multiplier) / scale_divisor);

    int sx = config->xy_swap ? -vy : vx; /* Horizontal scroll input */
    int sy = config->xy_swap ? vx : -vy; /* Vertical scroll input */

    /* Clear residues when entering scroll mode for a smooth start. */
    if (!data->in_scroll_mode) {
        data->scroll_residue_x = 0;
        data->scroll_residue_y = 0;
        LOG_DBG("Entering scroll mode, residues cleared");
    }
    data->in_scroll_mode = true;

    /* Watchdog: clear residues if idle too long. */
    int64_t now_ms = k_uptime_get();
    if (data->scroll_last_activity_ms > 0 &&
        (now_ms - data->scroll_last_activity_ms) > CONFIG_ZMK_INPUT_MOUSE_PS2_SCROLL_WDT_MS) {
        LOG_DBG("Scroll watchdog: clearing residues after %lldms idle",
                now_ms - data->scroll_last_activity_ms);
        data->scroll_residue_x = 0;
        data->scroll_residue_y = 0;
    }
    data->scroll_last_activity_ms = now_ms;

    /* Dominant axis locking: 3:2 ratio, one axis must be 1.5x the other to
     * "win"; otherwise both are zeroed (diagonal deadzone). */
    if (config->scroll_dominant_axis) {
        int abs_sx = abs(sx);
        int abs_sy = abs(sy);

        if (abs_sy * 2 > abs_sx * 3) {
            sx = 0; /* pure vertical */
        } else if (abs_sx * 2 > abs_sy * 3) {
            sy = 0; /* pure horizontal */
        } else {
            sx = 0;
            sy = 0; /* diagonal deadzone */
        }
    }

    /* Process each scroll axis with:
     *   deadzone -> watchdog/damping -> hybrid divisor -> accumulator */
    int16_t scroll_out_x = 0;
    int16_t scroll_out_y = 0;

    /* Save actual divisor for accurate unit conversion in clamping */
    int actual_divisor_x = 1;
    int actual_divisor_y = 1;

    /* Calculate base divisor boundaries */
    int base_divisor_slow = config->scroll_divisor_slow + data->scroll_speed_adjustment;
    int base_divisor_fast = config->scroll_divisor_fast + data->scroll_speed_adjustment;

    /* Clamp divisor values to safe ranges */
    if (base_divisor_slow < 10) {
        base_divisor_slow = 10;
    }
    if (base_divisor_fast < 5) {
        base_divisor_fast = 5;
    }
    if (base_divisor_slow > 200) {
        base_divisor_slow = 200;
    }
    if (base_divisor_fast > 100) {
        base_divisor_fast = 100;
    }

    /* --- X axis (horizontal scroll) --- */
    {
        int abs_val = abs(sx);
        if (abs_val <= config->scroll_deadzone) {
            /* Below deadzone: apply damping (3/4 decay) only when no input.
             * This prevents residual value from triggering on noise. */
            data->scroll_residue_x = (data->scroll_residue_x * 3) / 4;
        } else {
            if (abs_val > input_max) {
                abs_val = input_max;
            }

            /* Hybrid divisor curve: 50% Linear + 50% Quadratic
             * Reduces high-speed explosion while maintaining responsiveness. */
            int32_t max_val = input_max;
            int32_t t_linear = abs_val;
            int32_t t_quad = ((int32_t)abs_val * abs_val) / max_val;
            int32_t t_hybrid = (t_linear + t_quad) / 2;

            actual_divisor_x =
                base_divisor_slow -
                (int)(((int32_t)(base_divisor_slow - base_divisor_fast) * t_hybrid) / max_val);
            if (actual_divisor_x < 1) {
                actual_divisor_x = 1;
            }

            int16_t old_residue_x = data->scroll_residue_x;
            data->scroll_residue_x += sx;

            /* Progressive zero-crossing protection:
             * Large residue (>15): clear immediately for fast direction change
             * Small residue (<=15): keep value to avoid noise-induced clearing */
            if ((old_residue_x > 0 && data->scroll_residue_x < 0) ||
                (old_residue_x < 0 && data->scroll_residue_x > 0)) {
                if (abs(old_residue_x) > 15) {
                    LOG_DBG("X residue crossed zero (was %d, input %d), clearing", old_residue_x,
                            sx);
                    data->scroll_residue_x = 0;
                }
            }

            scroll_out_x = data->scroll_residue_x / actual_divisor_x;
            if (scroll_out_x != 0) {
                data->scroll_residue_x %= actual_divisor_x;
            }
            /* NOTE: no damping when there is input (light-push responsiveness). */
        }
    }

    /* --- Y axis (vertical scroll) --- */
    {
        int abs_val = abs(sy);
        if (abs_val <= config->scroll_deadzone) {
            /* Below deadzone: apply damping (3/4 decay) only when no input.
             * This prevents residual value from triggering on noise. */
            data->scroll_residue_y = (data->scroll_residue_y * 3) / 4;
        } else {
            if (abs_val > input_max) {
                abs_val = input_max;
            }

            /* Hybrid divisor curve: 50% Linear + 50% Quadratic
             * Reduces high-speed explosion while maintaining responsiveness. */
            int32_t max_val = input_max;
            int32_t t_linear = abs_val;
            int32_t t_quad = ((int32_t)abs_val * abs_val) / max_val;
            int32_t t_hybrid = (t_linear + t_quad) / 2;

            actual_divisor_y =
                base_divisor_slow -
                (int)(((int32_t)(base_divisor_slow - base_divisor_fast) * t_hybrid) / max_val);
            if (actual_divisor_y < 1) {
                actual_divisor_y = 1;
            }

            int16_t old_residue_y = data->scroll_residue_y;
            data->scroll_residue_y += sy;

            /* Progressive zero-crossing protection:
             * Large residue (>15): clear immediately for fast direction change
             * Small residue (<=15): keep value to avoid noise-induced clearing */
            if ((old_residue_y > 0 && data->scroll_residue_y < 0) ||
                (old_residue_y < 0 && data->scroll_residue_y > 0)) {
                if (abs(old_residue_y) > 15) {
                    LOG_DBG("Y residue crossed zero (was %d, input %d), clearing", old_residue_y,
                            sy);
                    data->scroll_residue_y = 0;
                }
            }

            scroll_out_y = data->scroll_residue_y / actual_divisor_y;
            if (scroll_out_y != 0) {
                data->scroll_residue_y %= actual_divisor_y;
            }
            /* NOTE: no damping when there is input (light-push responsiveness). */
        }
    }

    /* --- Clamp output per frame for smooth scrolling with unit-accurate truncation --- */
    const int16_t MAX_SCROLL_PER_FRAME = 2;
    const int16_t MAX_RESIDUE_ALLOWED = 200;

    /* X axis clamping with truncation (not discard) */
    if (scroll_out_x > MAX_SCROLL_PER_FRAME) {
        int16_t excess = scroll_out_x - MAX_SCROLL_PER_FRAME;
        /* Convert output units back to input units using actual_divisor_x */
        int32_t target_residue = (int32_t)data->scroll_residue_x + (excess * actual_divisor_x);

        if (target_residue > MAX_RESIDUE_ALLOWED) {
            data->scroll_residue_x = MAX_RESIDUE_ALLOWED;
            LOG_DBG("X residue truncated to %d (target was %d)", MAX_RESIDUE_ALLOWED,
                    (int)target_residue);
        } else {
            data->scroll_residue_x = (int16_t)target_residue;
        }
        scroll_out_x = MAX_SCROLL_PER_FRAME;
    } else if (scroll_out_x < -MAX_SCROLL_PER_FRAME) {
        int16_t excess = scroll_out_x + MAX_SCROLL_PER_FRAME; /* negative */
        int32_t target_residue = (int32_t)data->scroll_residue_x + (excess * actual_divisor_x);

        if (target_residue < -MAX_RESIDUE_ALLOWED) {
            data->scroll_residue_x = -MAX_RESIDUE_ALLOWED;
            LOG_DBG("X residue truncated to %d (target was %d)", -MAX_RESIDUE_ALLOWED,
                    (int)target_residue);
        } else {
            data->scroll_residue_x = (int16_t)target_residue;
        }
        scroll_out_x = -MAX_SCROLL_PER_FRAME;
    }

    /* Y axis clamping with truncation (not discard) */
    if (scroll_out_y > MAX_SCROLL_PER_FRAME) {
        int16_t excess = scroll_out_y - MAX_SCROLL_PER_FRAME;
        /* Convert output units back to input units using actual_divisor_y */
        int32_t target_residue = (int32_t)data->scroll_residue_y + (excess * actual_divisor_y);

        if (target_residue > MAX_RESIDUE_ALLOWED) {
            data->scroll_residue_y = MAX_RESIDUE_ALLOWED;
            LOG_DBG("Y residue truncated to %d (target was %d)", MAX_RESIDUE_ALLOWED,
                    (int)target_residue);
        } else {
            data->scroll_residue_y = (int16_t)target_residue;
        }
        scroll_out_y = MAX_SCROLL_PER_FRAME;
    } else if (scroll_out_y < -MAX_SCROLL_PER_FRAME) {
        int16_t excess = scroll_out_y + MAX_SCROLL_PER_FRAME; /* negative */
        int32_t target_residue = (int32_t)data->scroll_residue_y + (excess * actual_divisor_y);

        if (target_residue < -MAX_RESIDUE_ALLOWED) {
            data->scroll_residue_y = -MAX_RESIDUE_ALLOWED;
            LOG_DBG("Y residue truncated to %d (target was %d)", -MAX_RESIDUE_ALLOWED,
                    (int)target_residue);
        } else {
            data->scroll_residue_y = (int16_t)target_residue;
        }
        scroll_out_y = -MAX_SCROLL_PER_FRAME;
    }

    if (scroll_out_x != 0 || scroll_out_y != 0) {
        bool have_x = scroll_out_x != 0;
        bool have_y = scroll_out_y != 0;

        if (have_x) {
            input_report_rel(data->dev, INPUT_REL_HWHEEL, (int32_t)scroll_out_x, !have_y,
                             K_NO_WAIT);
        }
        if (have_y) {
            input_report_rel(data->dev, INPUT_REL_WHEEL, (int32_t)scroll_out_y, true, K_NO_WAIT);
        }
    }
}

void zmk_mouse_ps2_activity_move_mouse(int16_t mov_x, int16_t mov_y) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    int ret = 0;

    /* Scroll mode: movement is converted to wheel output by the pipeline. */
    if (zmk_mouse_ps2_in_scroll_mode(config, data)) {
        zmk_mouse_ps2_scroll_process(config, data, mov_x, mov_y);
        return;
    }
    data->in_scroll_mode = false;

    /* Snipe mode: divide movement for precise targeting. The divisor comes
     * from a geometric ladder, and a residue accumulator carries the truncated
     * remainder so small movements are not floored to zero (which made the
     * cursor lurch between "moving" and "dead" at certain levels). */
    bool snipe = zmk_mouse_ps2_in_snipe_mode(config, data);
    if (snipe) {
        int div = snipe_divisor_table[data->snipe_level];

        data->snipe_residue_x += mov_x;
        data->snipe_residue_y += mov_y;

        mov_x = (int16_t)(data->snipe_residue_x / div);
        mov_y = (int16_t)(data->snipe_residue_y / div);

        if (mov_x != 0) {
            data->snipe_residue_x %= div;
        }
        if (mov_y != 0) {
            data->snipe_residue_y %= div;
        }
    }

    /* Cursor speed gain: a software multiplier applied to normal cursor
     * movement only. Snipe must stay precise/slow and scroll is handled (and
     * returned) above, so neither is affected. Slower-than-1x steps divide with
     * a residue accumulator (smooth); faster steps multiply (integer, no jitter). */
    if (!snipe && data->cursor_gain_enabled) {
        const struct cursor_gain_step *step =
            &cursor_gain_table[data->cursor_gain_level + MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET];

        data->cursor_gain_residue_x += (int32_t)mov_x * step->num;
        data->cursor_gain_residue_y += (int32_t)mov_y * step->num;

        mov_x = (int16_t)(data->cursor_gain_residue_x / step->den);
        mov_y = (int16_t)(data->cursor_gain_residue_y / step->den);

        if (mov_x != 0) {
            data->cursor_gain_residue_x %= step->den;
        }
        if (mov_y != 0) {
            data->cursor_gain_residue_y %= step->den;
        }
    }

    bool have_x = zmk_mouse_ps2_is_non_zero_1d_movement(mov_x);
    bool have_y = zmk_mouse_ps2_is_non_zero_1d_movement(mov_y);

    if (have_x) {
        ret = input_report_rel(data->dev, INPUT_REL_X, mov_x, !have_y, K_NO_WAIT);
    }
    if (have_y) {
        ret = input_report_rel(data->dev, INPUT_REL_Y, mov_y, true, K_NO_WAIT);
    }
}

/*
 * Unconditionally release every button we currently believe is held.
 *
 * This deliberately bypasses zmk_mouse_ps2_activity_click_buttons(): that
 * function treats "more than one button changed at once" as a transmission
 * error and drops the whole update, which is exactly wrong when we are trying
 * to clear multiple stuck buttons. Releasing is always the safe direction, so
 * it is never filtered.
 *
 * Used on the wake / reset paths and whenever a packet is rejected as garbage,
 * so a phantom press decoded from a misaligned byte stream cannot leave the
 * host stuck in a drag.
 */
void zmk_mouse_ps2_release_all_buttons(void) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    /* K_NO_WAIT, not K_FOREVER: this runs on the dedicated PS/2 maintenance
     * queue, which is also where an incoming VCC power-cycle waits. Blocking
     * here would stall the reset behind a key report that nobody is going to
     * consume, which looks exactly like "the reset key does nothing". */
    if (data->button_l_is_held) {
        LOG_INF("Force-releasing button_l");
        input_report_key(data->dev, INPUT_BTN_0, 0, true, K_NO_WAIT);
        data->button_l_is_held = false;
    }
    if (data->button_r_is_held) {
        LOG_INF("Force-releasing button_r");
        input_report_key(data->dev, INPUT_BTN_1, 0, true, K_NO_WAIT);
        data->button_r_is_held = false;
    }
    if (data->button_m_is_held) {
        LOG_INF("Force-releasing button_m");
        input_report_key(data->dev, INPUT_BTN_2, 0, true, K_NO_WAIT);
        data->button_m_is_held = false;
    }
}

void zmk_mouse_ps2_activity_click_buttons(bool button_l, bool button_m, bool button_r) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;

    // TODO: Integrate this with the proper button mask instead
    // of hardcoding the mouse button indeces.
    // Check hid.c and zmk_hid_mouse_buttons_press() for more info.

    int buttons_pressed = 0;
    int buttons_released = 0;

    // First we check which mouse button press states have changed
    bool button_l_pressed = false;
    bool button_l_released = false;
    if (button_l == true && data->button_l_is_held == false) {
        LOG_INF("Pressed button_l");

        button_l_pressed = true;
        buttons_pressed++;
    } else if (button_l == false && data->button_l_is_held == true) {
        LOG_INF("Releasing button_l");

        button_l_released = true;
        buttons_released++;
    }

    bool button_m_released = false;
    bool button_m_pressed = false;
    if (button_m == true && data->button_m_is_held == false) {
        LOG_INF("Pressing button_m");

        button_m_pressed = true;
        buttons_pressed++;
    } else if (button_m == false && data->button_m_is_held == true) {
        LOG_INF("Releasing button_m");

        button_m_released = true;
        buttons_released++;
    }

    bool button_r_released = false;
    bool button_r_pressed = false;
    if (button_r == true && data->button_r_is_held == false) {
        LOG_INF("Pressing button_r");

        button_r_pressed = true;
        buttons_pressed++;
    } else if (button_r == false && data->button_r_is_held == true) {
        LOG_INF("Releasing button_r");

        button_r_released = true;
        buttons_released++;
    }

    // Then we check if this is likely a transmission error
    if (buttons_pressed > 1 || buttons_released > 1) {
        LOG_WRN("Ignoring button presses: Received %d button presses "
                "and %d button releases in one packet. "
                "Probably tranmission error.",
                buttons_pressed, buttons_released);

        zmk_mouse_ps2_activity_abort_cmd("Multiple button presses");
        return;
    }

    if (config->disable_clicking != true) {
        // If it wasn't, we actually send the events.
        if (buttons_pressed > 0 || buttons_released > 0) {

            bool have_l = button_l_pressed || button_l_released;
            bool have_r = button_r_pressed || button_r_released;
            bool have_m = button_m_pressed || button_m_released;

            /* `sync` must be set on exactly the last event of the group: that is
             * what makes ZMK emit the HID report. The previous version
             * decremented a running counter after the left and right slots even
             * when nothing was reported there, so a lone right click (or middle
             * click) ended up with sync=false and stayed invisible on the host
             * until the next movement packet flushed it. Deciding per slot from
             * "are there any later events?" keeps the single-report behaviour
             * for combined press/release without ever dropping the last one. */
            if (have_l) {
                input_report_key(data->dev, INPUT_BTN_0, button_l_pressed ? 1 : 0,
                                 !(have_r || have_m), K_FOREVER);
                data->button_l_is_held = button_l_pressed;
            }

            // Right button
            if (have_r) {
                input_report_key(data->dev, INPUT_BTN_1, button_r_pressed ? 1 : 0, !have_m,
                                 K_FOREVER);
                data->button_r_is_held = button_r_pressed;
            }

            // Middle Button
            if (have_m) {
                input_report_key(data->dev, INPUT_BTN_2, button_m_pressed ? 1 : 0, true,
                                 K_FOREVER);
                data->button_m_is_held = button_m_pressed;
            }
        }
    }
}

/*
 * PS/2 Command Sending Wrapper
 */
int zmk_mouse_ps2_activity_reporting_enable();
int zmk_mouse_ps2_activity_reporting_disable();

struct zmk_mouse_ps2_send_cmd_resp {
    int err;
    char err_msg[80];
    uint8_t resp_buffer[8];
    int resp_len;
};

struct zmk_mouse_ps2_send_cmd_resp zmk_mouse_ps2_send_cmd(char *cmd, int cmd_len, uint8_t *arg,
                                                          int resp_len, bool pause_reporting) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    const struct device *ps2_device = config->ps2_device;
    int err = 0;
    bool prev_activity_reporting_on = data->activity_reporting_on;

    struct zmk_mouse_ps2_send_cmd_resp resp = {
        .err = 0,
        .err_msg = "",
        .resp_len = 0,
    };
    memset(resp.resp_buffer, 0x0, sizeof(resp.resp_buffer));

    // Don't send the string termination NULL byte
    int cmd_bytes = cmd_len - 1;
    if (cmd_bytes < 1) {
        resp.err = -10;
        snprintf(resp.err_msg, sizeof(resp.err_msg),
                 "Cannot send cmd with less than 1 byte length");

        return resp;
    }

    if (resp_len > (int)sizeof(resp.resp_buffer)) {
        resp.err = -11;
        snprintf(resp.err_msg, sizeof(resp.err_msg),
                 "Response can't be longer than the resp_buffer (%d)", (int)sizeof(resp.resp_buffer));

        return resp;
    }

    if (pause_reporting == true && data->activity_reporting_on == true) {
        LOG_DBG("Disabling mouse activity reporting...");

        resp.err = zmk_mouse_ps2_activity_reporting_disable();
        if (resp.err) {
            snprintf(resp.err_msg, sizeof(resp.err_msg), "Could not disable data reporting (%d)",
                     resp.err);
        }
    }

    if (resp.err == 0) {
        LOG_DBG("Sending cmd...");

        for (int i = 0; i < cmd_bytes; i++) {
            resp.err = ps2_write(ps2_device, cmd[i]);
            if (resp.err) {
                snprintf(resp.err_msg, sizeof(resp.err_msg), "Could not send cmd byte %d/%d (%d)",
                         i + 1, cmd_bytes, resp.err);
                break;
            }
        }
    }

    if (resp.err == 0 && arg != NULL) {
        LOG_DBG("Sending arg...");
        resp.err = ps2_write(ps2_device, *arg);
        if (resp.err) {
            snprintf(resp.err_msg, sizeof(resp.err_msg), "Could not send arg (%d)", resp.err);
        }
    }

    if (resp.err == 0 && resp_len > 0) {
        LOG_DBG("Reading response...");
        for (int i = 0; i < resp_len; i++) {
            resp.err = ps2_read(ps2_device, &resp.resp_buffer[i]);
            if (resp.err) {
                snprintf(resp.err_msg, sizeof(resp.err_msg),
                         "Could not read response cmd byte %d/%d (%d)", i + 1, resp_len,
                         resp.err);
                break;
            }
        }
    }

    if (pause_reporting == true && prev_activity_reporting_on == true) {
        LOG_DBG("Enabling mouse activity reporting...");

        err = zmk_mouse_ps2_activity_reporting_enable();
        if (err) {
            // Don' overwrite existing error
            if (resp.err == 0) {
                resp.err = err;
                snprintf(resp.err_msg, sizeof(resp.err_msg),
                         "Could not re-enable data reporting (%d)", err);
            }
        }
    }

    return resp;
}

int zmk_mouse_ps2_activity_reporting_enable() {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    const struct device *ps2_device = config->ps2_device;

    if (data->activity_reporting_on == true) {
        return 0;
    }

    uint8_t cmd = MOUSE_PS2_CMD_ENABLE_REPORTING[0];
    int err = ps2_write(ps2_device, cmd);
    if (err) {
        LOG_ERR("Could not enable data reporting: %d", err);
        return err;
    }

    err = ps2_enable_callback(ps2_device);
    if (err) {
        LOG_ERR("Could not enable ps2 callback: %d", err);
        return err;
    }

    data->activity_reporting_on = true;

    // CRITICAL: Clear buffer AFTER enabling reporting to discard any "race condition" packets
    // that arrived while the system was still booting/connecting.
    zmk_mouse_ps2_activity_reset_packet_buffer();
    // Discard ~200ms of initial noise. If a caller (e.g. the wake path) already
    // requested a wider window, that request is preserved.
    zmk_mouse_ps2_request_wake_up_discard(20);

    return 0;
}

int zmk_mouse_ps2_activity_reporting_disable() {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    const struct device *ps2_device = config->ps2_device;

    if (data->activity_reporting_on == false) {
        return 0;
    }

    uint8_t cmd = MOUSE_PS2_CMD_DISABLE_REPORTING[0];
    int err = ps2_write(ps2_device, cmd);
    if (err) {
        LOG_ERR("Could not disable data reporting: %d", err);
        return err;
    }

    err = ps2_disable_callback(ps2_device);
    if (err) {
        LOG_ERR("Could not disable ps2 callback: %d", err);
        return err;
    }

    data->activity_reporting_on = false;

    return 0;
}

/*
 * PS/2 Command Helpers
 */

int zmk_mouse_ps2_array_get_elem_index(int elem, int *array, size_t array_size) {
    int elem_index = -1;
    for (int i = 0; i < array_size; i++) {
        if (array[i] == elem) {
            elem_index = i;
            break;
        }
    }

    return elem_index;
}

int zmk_mouse_ps2_array_get_next_elem(int elem, int *array, size_t array_size) {
    int elem_index = zmk_mouse_ps2_array_get_elem_index(elem, array, array_size);
    if (elem_index == -1) {
        return -1;
    }

    int next_index = elem_index + 1;
    if (next_index >= array_size) {
        return -1;
    }

    return array[next_index];
}

int zmk_mouse_ps2_array_get_prev_elem(int elem, int *array, size_t array_size) {
    int elem_index = zmk_mouse_ps2_array_get_elem_index(elem, array, array_size);
    if (elem_index == -1) {
        return -1;
    }

    int prev_index = elem_index - 1;
    if (prev_index < 0 || prev_index >= array_size) {
        return -1;
    }

    return array[prev_index];
}

/*
 * PS/2 Commands
 */

int zmk_mouse_ps2_reset(const struct device *ps2_device) {
    struct zmk_mouse_ps2_send_cmd_resp resp =
        zmk_mouse_ps2_send_cmd(MOUSE_PS2_CMD_RESET, sizeof(MOUSE_PS2_CMD_RESET), NULL,
                               MOUSE_PS2_CMD_RESET_RESP_LEN, false);
    if (resp.err) {
        LOG_ERR("Could not send reset cmd");
    }

    return resp.err;
}

int zmk_mouse_ps2_set_sampling_rate(uint8_t sampling_rate) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    /* ARRAY_SIZE, not sizeof: sizeof(allowed_sampling_rates) is the size in
     * bytes (7 * sizeof(int)), so the lookup below used to scan 28 integers
     * out of a 7-element array - an out-of-bounds read that could return a
     * bogus index. */
    int rate_idx = zmk_mouse_ps2_array_get_elem_index(sampling_rate, allowed_sampling_rates,
                                                      ARRAY_SIZE(allowed_sampling_rates));
    if (rate_idx == -1) {
        LOG_ERR("Requested to set illegal sampling rate: %d", sampling_rate);
        return -1;
    }

    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_SET_SAMPLING_RATE, sizeof(MOUSE_PS2_CMD_SET_SAMPLING_RATE), &sampling_rate,
        MOUSE_PS2_CMD_SET_SAMPLING_RATE_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not set sample rate to %d", sampling_rate);
        return resp.err;
    }

    data->sampling_rate = sampling_rate;

    LOG_INF("Successfully set sampling rate to %d", sampling_rate);

    return resp.err;
}

int zmk_mouse_ps2_get_device_id(uint8_t *device_id) {
    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_GET_DEVICE_ID, sizeof(MOUSE_PS2_CMD_GET_DEVICE_ID), NULL, 1, true);
    if (resp.err) {
        LOG_ERR("Could not get device id");
        return resp.err;
    }

    *device_id = resp.resp_buffer[0];

    return 0;
}

int zmk_mouse_ps2_set_packet_mode(zmk_mouse_ps2_packet_mode mode) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (mode == MOUSE_PS2_PACKET_MODE_PS2_DEFAULT) {
        // Do nothing. Mouse devices enable this by
        // default.
        return 0;
    }

    bool prev_activity_reporting_on = data->activity_reporting_on;
    zmk_mouse_ps2_activity_reporting_disable();

    // Setting a mouse mode is a bit like using a cheat code
    // in a video game.
    // You have to send a specific sequence of sampling rates.
    if (mode == MOUSE_PS2_PACKET_MODE_SCROLL) {

        zmk_mouse_ps2_set_sampling_rate(200);
        zmk_mouse_ps2_set_sampling_rate(100);
        zmk_mouse_ps2_set_sampling_rate(80);
    }

    // Scroll mouse + 5 buttons mode can be enabled with the
    // following sequence, but since I don't have a mouse to
    // test it, I am commenting it out for now.
    // else if(mode == MOUSE_PS2_PACKET_MODE_SCROLL_5_BUTTONS) {

    //     zmk_mouse_ps2_set_sampling_rate(200);
    //     zmk_mouse_ps2_set_sampling_rate(200);
    //     zmk_mouse_ps2_set_sampling_rate(80);
    // }

    uint8_t device_id;
    int err = zmk_mouse_ps2_get_device_id(&device_id);
    if (err) {
        LOG_ERR("Could not enable packet mode %d. Failed to get device id with "
                "error %d",
                mode, err);
    } else {
        if (device_id == 0x00) {
            LOG_ERR("Could not enable packet mode %d. The device does not "
                    "support it",
                    mode);

            data->packet_mode = MOUSE_PS2_PACKET_MODE_PS2_DEFAULT;
            err = 1;
        } else if (device_id == 0x03 || device_id == 0x04) {
            LOG_INF("Successfully activated packet mode %d. Mouse returned "
                    "device id: %d",
                    mode, device_id);

            data->packet_mode = MOUSE_PS2_PACKET_MODE_SCROLL;
            err = 0;
        }
        // else if(device_id == 0x04) {
        //     LOG_INF(
        //         "Successfully activated packet mode %d. Mouse returned device "
        //         "id: %d", mode, device_id
        //     );

        //     data->packet_mode = MOUSE_PS2_PACKET_MODE_SCROLL_5_BUTTONS;
        //     err = 0;
        // }
        else {
            LOG_ERR("Could not enable packet mode %d. Received an invalid "
                    "device id: %d",
                    mode, device_id);

            data->packet_mode = MOUSE_PS2_PACKET_MODE_PS2_DEFAULT;
            err = 1;
        }
    }

    // Restore sampling rate to prev value
    zmk_mouse_ps2_set_sampling_rate(data->sampling_rate);

    if (prev_activity_reporting_on == true) {
        zmk_mouse_ps2_activity_reporting_enable();
    }

    return err;
}

/*
 * Trackpoint Commands
 */

int zmk_mouse_ps2_tp_get_secondary_id(uint8_t *manufacturer_id, uint8_t *secondary_id) {
    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_GET_SECONDARY_ID, sizeof(MOUSE_PS2_CMD_TP_GET_SECONDARY_ID), NULL,
        MOUSE_PS2_CMD_TP_GET_SECONDARY_ID_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not get secondary id");
        return resp.err;
    }

    *manufacturer_id = resp.resp_buffer[0];
    *secondary_id = resp.resp_buffer[1];

    return 0;
}

int zmk_mouse_ps2_tp_get_rom_id(uint8_t *rom_id) {
    struct zmk_mouse_ps2_send_cmd_resp resp =
        zmk_mouse_ps2_send_cmd(MOUSE_PS2_CMD_TP_GET_ROM_ID, sizeof(MOUSE_PS2_CMD_TP_GET_ROM_ID),
                               NULL, MOUSE_PS2_CMD_TP_GET_ROM_ID_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not get secondary id");
        return resp.err;
    }

    *rom_id = resp.resp_buffer[0];

    return 0;
}

char *zmk_mouse_ps2_get_manufacturer_str(uint8_t manufacturer_id) {

    switch (manufacturer_id) {
    case 0x1:
        return "IBM";
    case 0x2:
        return "Alps";
    case 0x3:
        return "Elan";
    case 0x4:
        return "NXP";
    case 0x5:
        return "JYT Synaptics";
    case 0x6:
        return "Synaptics";
    }

    return "Unknown";
}

// On non-trackpoints this command is not supported and returns nothing.
//
// On trackpoints it returns the manufacturer id and firmware id.
//
// Trackpoints from IBM/Lenovo laptops up until aproximately 2016 used IBM
// trackpoints. After that they started to use other manufacturers.
//
// Page 19 of the IBM TP spec describes the features of different firmware ids.
int zmk_mouse_ps2_tp_get_device_info(bool *is_tp, uint8_t *tp_manufacturer_id,
                                     uint8_t *tp_secondary_id, uint8_t *tp_rom_id, char *device_str,
                                     int device_str_size) {

    int err = zmk_mouse_ps2_tp_get_secondary_id(tp_manufacturer_id, tp_secondary_id);
    if (err) {
        // Only TPs implement this command. So, if it fails, it means the
        // device is not a TP.

        *is_tp = false;
        *tp_manufacturer_id = 0x0;
        *tp_secondary_id = 0x0;
        *tp_rom_id = 0x0;

        snprintf(device_str, device_str_size, "Generic PS/2 Mouse");

        return 0;
    }

    *is_tp = true;

    err = zmk_mouse_ps2_tp_get_rom_id(tp_rom_id);
    if (err) {
        LOG_ERR("Could not determine TP rom id: %d", err);
        *tp_rom_id = 0x0;
        err = -1;
    }

    char *manufacturer_str = zmk_mouse_ps2_get_manufacturer_str(*tp_manufacturer_id);

    snprintf(device_str, device_str_size,
             "Trackpoint by %s (0x%02X); Secondary ID: 0x%02X; Rom Version: %02X", manufacturer_str,
             *tp_manufacturer_id, *tp_secondary_id, *tp_rom_id);

    return err;
}

int zmk_mouse_ps2_tp_get_config_byte(uint8_t *config_byte) {
    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_GET_CONFIG_BYTE, sizeof(MOUSE_PS2_CMD_TP_GET_CONFIG_BYTE), NULL,
        MOUSE_PS2_CMD_TP_GET_CONFIG_BYTE_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not read trackpoint config byte");
        return resp.err;
    }

    *config_byte = resp.resp_buffer[0];

    return 0;
}

int zmk_mouse_ps2_tp_set_config_option(int config_bit, bool enabled, char *descr) {
    uint8_t config_byte;
    int err = zmk_mouse_ps2_tp_get_config_byte(&config_byte);
    if (err) {
        return err;
    }

    bool is_enabled = MOUSE_PS2_GET_BIT(config_byte, config_bit);

    if (is_enabled == enabled) {
        LOG_DBG("Trackpoint %s was already %s... not doing anything.", descr,
                is_enabled ? "enabled" : "disabled");
        return 0;
    }

    LOG_DBG("Setting trackpoint %s: %s", descr, enabled ? "enabled" : "disabled");

    MOUSE_PS2_SET_BIT(config_byte, enabled, config_bit);

    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_SET_CONFIG_BYTE, sizeof(MOUSE_PS2_CMD_TP_SET_CONFIG_BYTE), &config_byte,
        MOUSE_PS2_CMD_TP_SET_CONFIG_BYTE_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not set trackpoint %s to %s", descr, enabled ? "enabled" : "disabled");
        return resp.err;
    }

    LOG_INF("Successfully set config option %s to %s", descr, enabled ? "enabled" : "disabled");

    return 0;
}

int zmk_mouse_ps2_tp_press_to_select_set(bool enabled) {
    int err = zmk_mouse_ps2_tp_set_config_option(MOUSE_PS2_TP_CONFIG_BIT_PRESS_TO_SELECT, enabled,
                                                 "Press To Select");

    return err;
}

int zmk_mouse_ps2_tp_invert_x_set(bool enabled) {
    int err =
        zmk_mouse_ps2_tp_set_config_option(MOUSE_PS2_TP_CONFIG_BIT_INVERT_X, enabled, "Invert X");

    return err;
}

int zmk_mouse_ps2_tp_invert_y_set(bool enabled) {
    int err =
        zmk_mouse_ps2_tp_set_config_option(MOUSE_PS2_TP_CONFIG_BIT_INVERT_Y, enabled, "Invert Y");

    return err;
}

int zmk_mouse_ps2_tp_swap_xy_set(bool enabled) {
    int err =
        zmk_mouse_ps2_tp_set_config_option(MOUSE_PS2_TP_CONFIG_BIT_SWAP_XY, enabled, "Swap XY");

    return err;
}

int zmk_mouse_ps2_tp_sensitivity_get(uint8_t *sensitivity) {
    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_GET_SENSITIVITY, sizeof(MOUSE_PS2_CMD_TP_GET_SENSITIVITY), NULL,
        MOUSE_PS2_CMD_TP_GET_SENSITIVITY_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not get trackpoint sensitivity");
        return resp.err;
    }

    // Convert uint8_t to float
    // 0x80 (128) represents 1.0
    uint8_t sensitivity_int = resp.resp_buffer[0];
    *sensitivity = sensitivity_int;

    LOG_DBG("Trackpoint sensitivity is %d", sensitivity_int);

    return 0;
}

int zmk_mouse_ps2_tp_sensitivity_set(int sensitivity) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (sensitivity < MOUSE_PS2_CMD_TP_SET_SENSITIVITY_MIN ||
        sensitivity > MOUSE_PS2_CMD_TP_SET_SENSITIVITY_MAX) {
        LOG_ERR("Invalid sensitivity value %d. Min: %d; Max: %d", sensitivity,
                MOUSE_PS2_CMD_TP_SET_SENSITIVITY_MIN, MOUSE_PS2_CMD_TP_SET_SENSITIVITY_MAX);
        return 1;
    }

    uint8_t arg = sensitivity;

    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_SET_SENSITIVITY, sizeof(MOUSE_PS2_CMD_TP_SET_SENSITIVITY), &arg,
        MOUSE_PS2_CMD_TP_SET_SENSITIVITY_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not set sensitivity to %d", sensitivity);
        return resp.err;
    }

    data->tp_sensitivity = sensitivity;

    LOG_INF("Successfully set TP sensitivity to %d", sensitivity);

    return 0;
}

/* ============================================================================
 * Async Sensitivity Adjustment Work Handler
 * ============================================================================
 * Executes on the dedicated PS/2 maintenance work queue, blocking is allowed
 * here (and kept off the system work queue that drives keyboard input).
 */
static void zmk_mouse_ps2_sensitivity_adjustment_work_handler(struct k_work *work) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    int amount;
    
    // Read and clear pending adjustment atomically
    k_mutex_lock(&sensitivity_adjustment_mutex, K_FOREVER);
    amount = pending_sensitivity_change;
    pending_sensitivity_change = 0;
    k_mutex_unlock(&sensitivity_adjustment_mutex);
    
    if (amount == 0) {
        return;  // Nothing to do
    }
    
    int new_val = data->tp_sensitivity + amount;
    
    LOG_INF("Async: Setting trackpoint sensitivity to %d (delta: %+d)", new_val, amount);
    int err = zmk_mouse_ps2_tp_sensitivity_set(new_val);
    if (err == 0) {
        zmk_mouse_ps2_settings_save();
    } else {
        LOG_ERR("Async: Failed to set sensitivity: %d", err);
    }
}

int zmk_mouse_ps2_tp_sensitivity_change(int amount) {
    k_mutex_lock(&sensitivity_adjustment_mutex, K_FOREVER);
    
    // Accumulate adjustment (supports rapid key presses)
    pending_sensitivity_change += amount;
    int total_pending = pending_sensitivity_change;  // Save for logging
    
    k_mutex_unlock(&sensitivity_adjustment_mutex);
    
    // Submit to the dedicated PS/2 maintenance queue (returns immediately).
    // This blocks on PS/2 writes (10-20ms), so it must not run on the system
    // work queue where it would compete with keyboard input processing.
    zmk_mouse_ps2_submit_work(&sensitivity_adjustment_work);
    
    LOG_DBG("Submitted sensitivity adjustment: %+d (async, total pending: %+d)", 
            amount, total_pending);
    return 0;
}

int zmk_mouse_ps2_tp_negative_inertia_get(uint8_t *neg_inertia) {
    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_GET_NEG_INERTIA, sizeof(MOUSE_PS2_CMD_TP_GET_NEG_INERTIA), NULL,
        MOUSE_PS2_CMD_TP_GET_NEG_INERTIA_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not get trackpoint negative inertia");
        return resp.err;
    }

    uint8_t neg_inertia_int = resp.resp_buffer[0];
    *neg_inertia = neg_inertia_int;

    LOG_DBG("Trackpoint negative inertia is %d", neg_inertia_int);

    return 0;
}

int zmk_mouse_ps2_tp_neg_inertia_set(int neg_inertia) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (neg_inertia < MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_MIN ||
        neg_inertia > MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_MAX) {
        LOG_ERR("Invalid negative inertia value %d. Min: %d; Max: %d", neg_inertia,
                MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_MIN, MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_MAX);
        return 1;
    }

    uint8_t arg = neg_inertia;

    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_SET_NEG_INERTIA, sizeof(MOUSE_PS2_CMD_TP_SET_NEG_INERTIA), &arg,
        MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not set negative inertia to %d", neg_inertia);
        return resp.err;
    }

    data->tp_neg_inertia = neg_inertia;

    LOG_INF("Successfully set TP negative inertia to %d", neg_inertia);

    return 0;
}

int zmk_mouse_ps2_tp_neg_inertia_change(int amount) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    int new_val = data->tp_neg_inertia + amount;

    LOG_INF("Setting negative inertia to %d", new_val);
    int err = zmk_mouse_ps2_tp_neg_inertia_set(new_val);
    if (err == 0) {

        zmk_mouse_ps2_settings_save();
    }

    return err;
}

int zmk_mouse_ps2_tp_value6_upper_plateau_speed_get(uint8_t *value6) {
    struct zmk_mouse_ps2_send_cmd_resp resp =
        zmk_mouse_ps2_send_cmd(MOUSE_PS2_CMD_TP_GET_VALUE6_UPPER_PLATEAU_SPEED,
                               sizeof(MOUSE_PS2_CMD_TP_GET_VALUE6_UPPER_PLATEAU_SPEED), NULL,
                               MOUSE_PS2_CMD_TP_GET_VALUE6_UPPER_PLATEAU_SPEED_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not get trackpoint value6 upper plateau speed");
        return resp.err;
    }

    uint8_t value6_int = resp.resp_buffer[0];
    *value6 = value6_int;

    LOG_DBG("Trackpoint value6 upper plateau speed is %d", value6_int);

    return 0;
}

int zmk_mouse_ps2_tp_value6_upper_plateau_speed_set(int value6) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (value6 < MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_MIN ||
        value6 > MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_MAX) {
        LOG_ERR("Invalid value6 upper plateau speed value %d. Min: %d; Max: %d", value6,
                MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_MIN,
                MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_MAX);
        return 1;
    }

    uint8_t arg = value6;

    struct zmk_mouse_ps2_send_cmd_resp resp =
        zmk_mouse_ps2_send_cmd(MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED,
                               sizeof(MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED), &arg,
                               MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not set value6 upper plateau speed to %d", value6);
        return resp.err;
    }

    data->tp_value6 = value6;

    LOG_INF("Successfully set TP value6 upper plateau speed to %d", value6);

    return 0;
}

int zmk_mouse_ps2_tp_value6_upper_plateau_speed_change(int amount) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    int new_val = data->tp_value6 + amount;

    LOG_INF("Setting value6 upper plateau speed to %d", new_val);
    int err = zmk_mouse_ps2_tp_value6_upper_plateau_speed_set(new_val);
    if (err == 0) {

        zmk_mouse_ps2_settings_save();
    }

    return err;
}

int zmk_mouse_ps2_tp_pts_threshold_get(uint8_t *pts_threshold) {
    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_GET_PTS_THRESHOLD, sizeof(MOUSE_PS2_CMD_TP_GET_PTS_THRESHOLD), NULL,
        MOUSE_PS2_CMD_TP_GET_PTS_THRESHOLD_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not get trackpoint press-to-select threshold");
        return resp.err;
    }

    uint8_t pts_threshold_int = resp.resp_buffer[0];
    *pts_threshold = pts_threshold_int;

    LOG_DBG("Trackpoint press-to-select threshold is %d", pts_threshold_int);

    return 0;
}

int zmk_mouse_ps2_tp_pts_threshold_set(int pts_threshold) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (pts_threshold < MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_MIN ||
        pts_threshold > MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_MAX) {
        LOG_ERR("Invalid press-to-select threshold value %d. Min: %d; Max: %d", pts_threshold,
                MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_MIN, MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_MAX);
        return 1;
    }

    uint8_t arg = pts_threshold;

    struct zmk_mouse_ps2_send_cmd_resp resp = zmk_mouse_ps2_send_cmd(
        MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD, sizeof(MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD), &arg,
        MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_RESP_LEN, true);
    if (resp.err) {
        LOG_ERR("Could not set press-to-select threshold to %d", pts_threshold);
        return resp.err;
    }

    data->tp_pts_threshold = pts_threshold;

    LOG_INF("Successfully set TP press-to-select threshold to %d", pts_threshold);

    return 0;
}

int zmk_mouse_ps2_tp_pts_threshold_change(int amount) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    int new_val = data->tp_pts_threshold + amount;

    LOG_INF("Setting press-to-select threshold to %d", new_val);
    int err = zmk_mouse_ps2_tp_pts_threshold_set(new_val);
    if (err == 0) {

        zmk_mouse_ps2_settings_save();
    }

    return err;
}

/*
 * State Saving
 */

#if IS_ENABLED(CONFIG_SETTINGS)

struct k_work_delayable zmk_mouse_ps2_save_work;

int zmk_mouse_ps2_settings_save_setting(char *setting_name, const void *value, size_t val_len) {
    char setting_path[40];
    snprintf(setting_path, sizeof(setting_path), "%s/%s", MOUSE_PS2_SETTINGS_SUBTREE, setting_name);

    LOG_DBG("Saving setting to `%s`", setting_path);
    int err = settings_save_one(setting_path, value, val_len);
    if (err) {
        LOG_ERR("Could not save setting to `%s`: %d", setting_path, err);
    }

    return err;
}

int zmk_mouse_ps2_settings_reset_setting(char *setting_name) {
    char setting_path[40];
    snprintf(setting_path, sizeof(setting_path), "%s/%s", MOUSE_PS2_SETTINGS_SUBTREE, setting_name);

    LOG_DBG("Reseting setting `%s`", setting_path);
    int err = settings_delete(setting_path);
    if (err) {
        LOG_ERR("Could not reset setting `%s`", setting_path);
    }

    return err;
}

static void zmk_mouse_ps2_settings_save_work(struct k_work *work) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    LOG_INF("Saving PS/2 Mouse Settings.");

    zmk_mouse_ps2_settings_save_setting(MOUSE_PS2_ST_TP_SENSITIVITY, &data->tp_sensitivity,
                                        sizeof(data->tp_sensitivity));
    zmk_mouse_ps2_settings_save_setting(MOUSE_PS2_ST_TP_NEG_INERTIA, &data->tp_neg_inertia,
                                        sizeof(data->tp_neg_inertia));
    zmk_mouse_ps2_settings_save_setting(MOUSE_PS2_ST_TP_VALUE6, &data->tp_value6,
                                        sizeof(data->tp_value6));
    zmk_mouse_ps2_settings_save_setting(MOUSE_PS2_ST_TP_PTS_THRESHOLD, &data->tp_pts_threshold,
                                        sizeof(data->tp_pts_threshold));
    zmk_mouse_ps2_settings_save_setting(MOUSE_PS2_ST_CURSOR_GAIN_LEVEL, &data->cursor_gain_level,
                                        sizeof(data->cursor_gain_level));
    zmk_mouse_ps2_settings_save_setting(MOUSE_PS2_ST_CURSOR_GAIN_ENABLED,
                                        &data->cursor_gain_enabled,
                                        sizeof(data->cursor_gain_enabled));
}
#endif

int zmk_mouse_ps2_settings_save() {
    LOG_DBG("");

#if IS_ENABLED(CONFIG_SETTINGS)
    int ret =
        k_work_reschedule(&zmk_mouse_ps2_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
    return MIN(ret, 0);
#else
    return 0;
#endif
}

int zmk_mouse_ps2_settings_reset() {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    LOG_INF("Deleting runtime settings...");
    zmk_mouse_ps2_settings_reset_setting(MOUSE_PS2_ST_TP_SENSITIVITY);
    zmk_mouse_ps2_settings_reset_setting(MOUSE_PS2_ST_TP_NEG_INERTIA);
    zmk_mouse_ps2_settings_reset_setting(MOUSE_PS2_ST_TP_VALUE6);
    zmk_mouse_ps2_settings_reset_setting(MOUSE_PS2_ST_TP_PTS_THRESHOLD);
    zmk_mouse_ps2_settings_reset_setting(MOUSE_PS2_ST_CURSOR_GAIN_LEVEL);
    zmk_mouse_ps2_settings_reset_setting(MOUSE_PS2_ST_CURSOR_GAIN_ENABLED);

    /* Restore the in-memory gain state too: level back to 1x and off. */
    data->cursor_gain_level = 0;
    data->cursor_gain_enabled = false;

    LOG_INF("Restoring default settings to TP..");
    zmk_mouse_ps2_tp_sensitivity_set(MOUSE_PS2_CMD_TP_SET_SENSITIVITY_DEFAULT);

    zmk_mouse_ps2_tp_neg_inertia_set(MOUSE_PS2_CMD_TP_SET_NEG_INERTIA_DEFAULT);

    zmk_mouse_ps2_tp_value6_upper_plateau_speed_set(
        MOUSE_PS2_CMD_TP_SET_VALUE6_UPPER_PLATEAU_SPEED_DEFAULT);

    zmk_mouse_ps2_tp_pts_threshold_set(MOUSE_PS2_CMD_TP_SET_PTS_THRESHOLD_DEFAULT);

    return 0;
}

int zmk_mouse_ps2_settings_log() {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    char settings_str[250];

    snprintf(settings_str, sizeof(settings_str), " \n\
&mouse_ps2_conf = { \n\
    tp-sensitivity = <%d>; \n\
    tp-neg-inertia = <%d>; \n\
    tp-val6-upper-speed = <%d>; \n\
    tp-tp-press-to-select-threshold = <%d>; \n\
}",
             data->tp_sensitivity, data->tp_neg_inertia, data->tp_value6, data->tp_pts_threshold);

    LOG_INF("Current settings... %s", settings_str);
    LOG_INF("Cursor gain: level %d (%s), %s", data->cursor_gain_level,
            cursor_gain_table[data->cursor_gain_level + MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET].label,
            data->cursor_gain_enabled ? "enabled" : "disabled");

    return 0;
}

// This function is called when settings are loaded from flash by
// `settings_load_subtree`.
// It's called once for each PS/2 mouse setting that has been stored.
static int zmk_mouse_ps2_settings_restore(const char *name, size_t len, settings_read_cb read_cb,
                                          void *cb_arg) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;

    uint8_t setting_val;

    if (len != sizeof(setting_val)) {
        LOG_ERR("Could not restore settings %s: Len mismatch", name);

        return -EINVAL;
    }

    int rc = read_cb(cb_arg, &setting_val, sizeof(setting_val));
    if (rc <= 0) {
        LOG_ERR("Could not restore setting %s: %d", name, rc);
        return -EINVAL;
    }

    if (data->is_trackpoint == false) {
        LOG_INF("Mouse device is not a trackpoint. Not restoring setting %s.", name);

        return 0;
    }

    LOG_INF("Restoring setting %s with value: %d", name, setting_val);

    if (strcmp(name, MOUSE_PS2_ST_TP_SENSITIVITY) == 0) {

        if (config->tp_sensitivity != -1) {
            LOG_WRN("Not restoring runtime settings for %s with value %d, because deviceconfig "
                    "defines the setting with value %d",
                    name, setting_val, config->tp_sensitivity);

            return 0;
        }

        return zmk_mouse_ps2_tp_sensitivity_set(setting_val);
    } else if (strcmp(name, MOUSE_PS2_ST_TP_NEG_INERTIA) == 0) {
        if (config->tp_neg_inertia != -1) {
            LOG_WRN("Not restoring runtime settings for %s with value %d, because deviceconfig "
                    "defines the setting with value %d",
                    name, setting_val, config->tp_neg_inertia);

            return 0;
        }

        return zmk_mouse_ps2_tp_neg_inertia_set(setting_val);
    } else if (strcmp(name, MOUSE_PS2_ST_TP_VALUE6) == 0) {
        if (config->tp_val6_upper_speed != -1) {
            LOG_WRN("Not restoring runtime settings for %s with value %d, because deviceconfig "
                    "defines the setting with value %d",
                    name, setting_val, config->tp_val6_upper_speed);

            return 0;
        }

        return zmk_mouse_ps2_tp_value6_upper_plateau_speed_set(setting_val);
    } else if (strcmp(name, MOUSE_PS2_ST_TP_PTS_THRESHOLD) == 0) {
        if (config->tp_press_to_select_threshold != -1) {
            LOG_WRN("Not restoring runtime settings for %s with value %d, because deviceconfig "
                    "defines the setting with value %d",
                    name, setting_val, config->tp_press_to_select_threshold);

            return 0;
        }

        return zmk_mouse_ps2_tp_pts_threshold_set(setting_val);
    } else if (strcmp(name, MOUSE_PS2_ST_CURSOR_GAIN_LEVEL) == 0) {
        int8_t level = (int8_t)setting_val;
        if (level < MOUSE_PS2_CURSOR_GAIN_LEVEL_MIN) {
            LOG_WRN("Stored cursor gain level %d out of range; clamping to %d", (int)level,
                    MOUSE_PS2_CURSOR_GAIN_LEVEL_MIN);
            level = MOUSE_PS2_CURSOR_GAIN_LEVEL_MIN;
        } else if (level > MOUSE_PS2_CURSOR_GAIN_LEVEL_MAX) {
            LOG_WRN("Stored cursor gain level %d out of range; clamping to %d", (int)level,
                    MOUSE_PS2_CURSOR_GAIN_LEVEL_MAX);
            level = MOUSE_PS2_CURSOR_GAIN_LEVEL_MAX;
        }
        data->cursor_gain_level = level;
        return 0;
    } else if (strcmp(name, MOUSE_PS2_ST_CURSOR_GAIN_ENABLED) == 0) {
        data->cursor_gain_enabled = (setting_val != 0);
        return 0;
    }

    return -EINVAL;
}

struct settings_handler zmk_mouse_ps2_settings_conf = {
    .name = MOUSE_PS2_SETTINGS_SUBTREE,
    .h_set = zmk_mouse_ps2_settings_restore,
};

int zmk_mouse_ps2_settings_init() {
#if IS_ENABLED(CONFIG_SETTINGS)
    LOG_DBG("");

    settings_subsys_init();

    int err = settings_register(&zmk_mouse_ps2_settings_conf);
    if (err) {
        LOG_ERR("Failed to register the PS/2 mouse settings handler (err %d)", err);
        return err;
    }

    k_work_init_delayable(&zmk_mouse_ps2_save_work, zmk_mouse_ps2_settings_save_work);

    // This will load the settings and then call
    // `zmk_mouse_ps2_settings_restore`, which will set the settings
    settings_load_subtree(MOUSE_PS2_SETTINGS_SUBTREE);
#endif

    return 0;
}

/*
 * Init
 */

static void zmk_mouse_ps2_init_thread(int dev_ptr, int unused);
int zmk_mouse_ps2_init_power_on_reset();
int zmk_mouse_ps2_init_wait_for_mouse(const struct device *dev);

static int zmk_mouse_ps2_init(const struct device *dev) {
    LOG_DBG("Inside zmk_mouse_ps2_init");

    /* Start the dedicated PS/2 maintenance work queue before anything can
     * submit to it. Runs at POST_KERNEL, well ahead of any activity-state
     * change or user-triggered reset. */
    k_work_queue_start(&zmk_mouse_ps2_work_queue, zmk_mouse_ps2_work_queue_stack,
                       K_THREAD_STACK_SIZEOF(zmk_mouse_ps2_work_queue_stack),
                       MOUSE_PS2_WORK_QUEUE_PRIORITY, NULL);
    k_thread_name_set(&zmk_mouse_ps2_work_queue.thread, "mouse_ps2_wq");
    zmk_mouse_ps2_work_queue_ready = true;

    LOG_DBG("Creating mouse_ps2 init thread.");
    k_thread_create(&zmk_mouse_ps2_data.thread, zmk_mouse_ps2_data.thread_stack,
                    MOUSE_PS2_THREAD_STACK_SIZE, (k_thread_entry_t)zmk_mouse_ps2_init_thread,
                    (struct device *)dev, 0, NULL, K_PRIO_COOP(MOUSE_PS2_THREAD_PRIORITY), 0,
                    K_MSEC(ZMK_MOUSE_PS2_INIT_THREAD_DELAY_MS));

    return 0;
}

/* Map a devicetree snipe-divisor value onto the nearest ladder level. */
static uint8_t zmk_mouse_ps2_snipe_divisor_to_level(int divisor) {
    int best = 0;
    int best_diff = divisor - snipe_divisor_table[0];
    if (best_diff < 0) {
        best_diff = -best_diff;
    }
    for (int i = 1; i < (int)MOUSE_PS2_SNIPE_LEVEL_COUNT; i++) {
        int diff = divisor - snipe_divisor_table[i];
        if (diff < 0) {
            diff = -diff;
        }
        if (diff < best_diff) {
            best_diff = diff;
            best = i;
        }
    }
    return (uint8_t)best;
}

static void zmk_mouse_ps2_init_thread(int dev_ptr, int unused) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    int err;

    data->dev = INT_TO_POINTER(dev_ptr);

    /* Initialise the packet timeout work BEFORE the parser can be reached.
     *
     * zmk_mouse_ps2_activity_callback() cancels and re-arms this delayable on
     * every byte, and the callback becomes reachable as soon as ps2_config()
     * below arms it - not at the point where it used to be initialised, near
     * the end of this function. Calling k_work_schedule() on a delayable whose
     * handler has never been set stores a null function pointer, so a packet
     * that arrived in that window and then timed out called NULL from the
     * system work queue. */
    k_work_init_delayable(&data->packet_buffer_timeout, zmk_mouse_ps2_activity_packet_timout);

    const struct zmk_mouse_ps2_config *config = data->dev->config;

    /* Map the devicetree snipe-divisor (default 2) onto the nearest geometric
     * ladder level, so the initial snipe speed honours the board config. */
    data->snipe_level = zmk_mouse_ps2_snipe_divisor_to_level(config->snipe_divisor);

    /* Assert VCC before doing anything else.
     *
     * Without this, startup depends on the vcc-gpios pin already happening to
     * be in a state that powers the TrackPoint, and there are two ways it is
     * not. On a true cold boot the pin is hi-Z, and on an nRF52 deep-sleep wake
     * (System OFF, which resumes by resetting the SoC and re-running init) the
     * pin was explicitly driven inactive by the deep-sleep listener on the way
     * into sleep.
     * In both cases init_wait_for_mouse() below then talks to an unpowered
     * device, burns all MOUSE_PS2_INIT_ATTEMPTS and gives up permanently — the
     * pointer stays dead for the whole session while the keys and encoder,
     * being unrelated subsystems, work fine. Asserting VCC here makes init
     * self-sufficient instead of dependent on leftover pin state.
     *
     * No-op on boards without a vcc-gpios switch. */
    zmk_mouse_ps2_vcc_set(true);

    /* Give the rail time to stabilise, then run the full reset sequence. On
     * this board the TrackPoint does NOT come up from a bare "release RST":
     * it needs RST held high (reset) and then dropped (release) — exactly what
     * init_power_on_reset() does. The single-POR experiment that replaced it
     * with a bare release left the device unable to complete its self-test. */
    k_sleep(K_MSEC(CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING_WAKE_DELAY_MS));

    zmk_mouse_ps2_init_power_on_reset();

    LOG_INF("Waiting for mouse to connect...");
    err = zmk_mouse_ps2_init_wait_for_mouse(data->dev);
    if (err) {
        LOG_ERR("Could not init a mouse in %d attempts. Giving up. "
                "Power cycle the mouse and reset zmk to try again.",
                MOUSE_PS2_INIT_ATTEMPTS);
        return;
    }

    if (config->sampling_rate != MOUSE_PS2_CMD_SET_SAMPLING_RATE_DEFAULT) {

        LOG_INF("Setting sample rate to %d...", config->sampling_rate);
        /* Assign the result: `err` still held the return value of
         * init_wait_for_mouse() (0, since we returned above otherwise), so the
         * original `if (err)` could never fire and a failed rate change was
         * silently ignored. */
        err = zmk_mouse_ps2_set_sampling_rate(config->sampling_rate);
        if (err) {
            LOG_ERR("Could not set sampling rate to %d: %d", config->sampling_rate, err);
        }
    }

    char device_descr[64] = "undetermined device";
    zmk_mouse_ps2_tp_get_device_info(&data->is_trackpoint, &data->manufacturer_id,
                                     &data->secondary_id, &data->rom_id, device_descr,
                                     sizeof(device_descr));

    LOG_INF("Connected device is a %s", device_descr);

    zmk_mouse_ps2_apply_tp_settings();

    if (config->scroll_mode) {
        LOG_INF("Enabling scroll mode.");
        zmk_mouse_ps2_set_packet_mode(MOUSE_PS2_PACKET_MODE_SCROLL);
    }

    zmk_mouse_ps2_settings_init();

    // Configure read callback
    LOG_DBG("Configuring ps2 callback...");
#if IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_ENABLE_PS2_RESEND_CALLBACK)

    err = ps2_config(config->ps2_device, &zmk_mouse_ps2_activity_callback,
                     &zmk_mouse_ps2_activity_resend_callback);

#else

    err = ps2_config(config->ps2_device, &zmk_mouse_ps2_activity_callback);

#endif /* IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_ENABLE_PS2_RESEND_CALLBACK) */

    if (err) {
        LOG_ERR("Could not configure ps2 interface: %d", err);
        return;
    }

    LOG_INF("Enabling data reporting and ps2 callback...");
    err = zmk_mouse_ps2_activity_reporting_enable();
    if (err) {
        LOG_ERR("Could not activate ps2 callback: %d", err);
    } else {
        LOG_DBG("Successfully activated ps2 callback");
    }

    return;
}

// Power-On-Reset for trackpoints (and possibly other devices).
// From the `IBM TrackPoint System Version 4.0 Engineering
// Specification`...
// "The TrackPoint logic shall execute a Power On Reset (POR) when power is
//  applied to the device. The POR shall be timed to occur 600 ms ± 20 % from
//  the time power is applied to the TrackPoint controller. Activity on the
//  clock and data lines is ignored prior to the completion of the diagnostic
//  sequence. (See RESET mode of operation.)"
int zmk_mouse_ps2_init_power_on_reset() {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;

    // Check if the optional rst-gpios setting was set
    if (config->rst_gpio.port == NULL) {
        return 0;
    }

    LOG_INF("Performing Power-On-Reset on pin P%d.%02d...", config->rst_gpio_port_num,
            config->rst_gpio.pin);

    if (data->rst_gpio.port == NULL) {
        data->rst_gpio = config->rst_gpio;

        // Overwrite any user-provided flags from the devicetree
        data->rst_gpio.dt_flags = 0;
    }

    //  Set reset pin low...
    int err = gpio_pin_configure_dt(&data->rst_gpio, (GPIO_OUTPUT_HIGH));
    if (err) {
        LOG_ERR("Failed Power-On-Reset: Failed to configure RST GPIO pin to "
                "output low (err %d)",
                err);
        return err;
    }

    // Wait 600ms
    k_sleep(MOUSE_PS2_POWER_ON_RESET_TIME);

    // Set pin high
    err = gpio_pin_set_dt(&data->rst_gpio, 0);
    if (err) {
        LOG_ERR("Failed Power-On-Reset: Failed to set RST GPIO pin to "
                "low (err %d)",
                err);
        return err;
    }

    LOG_DBG("Finished Power-On-Reset successfully...");

    // CRITICAL: Clear any accumulated data in the buffer from movement during sleep/wake
    // This prevents protocol desynchronization.
    zmk_mouse_ps2_activity_reset_packet_buffer();

    // Set discard counter to filter out initial drift/desync packets
    zmk_mouse_ps2_request_wake_up_discard(10);

    return 0;
}

int zmk_mouse_ps2_init_wait_for_mouse(const struct device *dev) {
    const struct zmk_mouse_ps2_config *config = dev->config;
    int err;

    uint8_t read_val;

    for (int i = 0; i < MOUSE_PS2_INIT_ATTEMPTS; i++) {

        LOG_INF("Trying to initialize mouse device (attempt %d / %d)", i + 1,
                MOUSE_PS2_INIT_ATTEMPTS);

        // PS/2 Devices do a self-test and send the result when they power up.

        err = ps2_read(config->ps2_device, &read_val);
        if (err == 0) {
            if (read_val != MOUSE_PS2_RESP_SELF_TEST_PASS) {
                LOG_WRN("Got invalid PS/2 self-test result: 0x%x", read_val);

                LOG_INF("Trying to reset PS2 device...");
                zmk_mouse_ps2_reset(config->ps2_device);

                continue;
            }

            LOG_INF("PS/2 Device passed self-test: 0x%x", read_val);

            // Read device id
            LOG_INF("Reading PS/2 device id...");
            err = ps2_read(config->ps2_device, &read_val);
            if (err) {
                LOG_WRN("Could not read PS/2 device id: %d", err);
            } else {
                if (read_val == 0) {
                    LOG_INF("Connected PS/2 device is a mouse...");
                    return 0;
                } else {
                    LOG_WRN("PS/2 device is not a mouse: 0x%x", read_val);
                    return 1;
                }
            }
        } else {
            LOG_WRN("Could not read PS/2 device self-test result: %d. ", err);
        }

        // But when a zmk device is reset, it doesn't cut the power to external
        // devices. So the device acts as if it was never disconnected.
        // So we try sending the reset command.
        if (i % 2 == 0) {
            LOG_INF("Trying to reset PS2 device...");
            zmk_mouse_ps2_reset(config->ps2_device);
            continue;
        }

        k_sleep(K_SECONDS(5));
    }

    return 1;
}

/*
 * ------------------------------------------------------------------
 * Idle / Active Power Control and VCC power-cycling
 * ------------------------------------------------------------------
 *
 * Two independent users share the primitives below:
 *
 *   1. Optional idle handling. Only compiled when the user picks
 *      CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_SUSPEND or the legacy
 *      CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING. With the default
 *      (ZMK_INPUT_MOUSE_PS2_IDLE_OFF) the glue module is not even built,
 *      so nothing here is reachable from an activity-state change.
 *
 *   2. MS_TP_RESET, which always wants a real power cycle regardless of
 *      the idle configuration. That is why suspend/resume and
 *      power_down/power_up are compiled unconditionally.
 *
 * The sequence was designed to survive the following failure modes
 * observed on nice!nano v2 + TrackPoint:
 *
 *   1. Cutting VCC alone re-starts TP internal state (reporting=off,
 *      config lost). The host must re-run POR, re-enable reporting,
 *      and re-apply all TP tunables (sensitivity, inertia, ...).
 *   2. The PS/2 self-test bytes (0xAA 0x00) emitted after VCC is
 *      restored will otherwise poison the mouse packet parser.
 *   3. While VCC is cut, the MCU's SCL/SDA GPIOs would back-power the
 *      TP through its ESD diodes (parasitic 1.5-2V), preventing a
 *      real power-off. So before cutting VCC we switch the UART
 *      pinctrl to a low-power state and drive SCL as a low output.
 */

/*
 * Re-applies every TrackPoint tunable that lives in volatile RAM on
 * the TP side.
 *
 * When from_wake=false (init path): uses DTS config values. The settings
 * subsystem will later override via zmk_mouse_ps2_settings_restore().
 *
 * When from_wake=true (wake path): uses data->tp_* live RAM values which
 * already reflect any runtime &mms adjustments the user made.
 */
static void zmk_mouse_ps2_apply_tp_settings_impl(bool from_wake) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;

    if (!data->is_trackpoint) {
        return;
    }

    if (config->tp_press_to_select) {
        LOG_INF("Enabling TP press to select...");
        zmk_mouse_ps2_tp_press_to_select_set(true);
    }

    if (from_wake) {
        /* Wake path: push the live RAM-cached values back into the TP. */
        LOG_INF("Wake: restoring TP sensitivity=%u inertia=%u value6=%u pts=%u",
                data->tp_sensitivity, data->tp_neg_inertia, data->tp_value6,
                data->tp_pts_threshold);
        zmk_mouse_ps2_tp_sensitivity_set(data->tp_sensitivity);
        zmk_mouse_ps2_tp_neg_inertia_set(data->tp_neg_inertia);
        zmk_mouse_ps2_tp_value6_upper_plateau_speed_set(data->tp_value6);
        zmk_mouse_ps2_tp_pts_threshold_set(data->tp_pts_threshold);
    } else {
        /* Init path: use DTS values (settings_restore will override later). */
        if (config->tp_press_to_select_threshold != -1) {
            zmk_mouse_ps2_tp_pts_threshold_set(config->tp_press_to_select_threshold);
        }
        if (config->tp_sensitivity != -1) {
            LOG_INF("Setting TP sensitivity to %d...", config->tp_sensitivity);
            zmk_mouse_ps2_tp_sensitivity_set(config->tp_sensitivity);
        }
        if (config->tp_neg_inertia != -1) {
            LOG_INF("Setting TP inertia to %d...", config->tp_neg_inertia);
            zmk_mouse_ps2_tp_neg_inertia_set(config->tp_neg_inertia);
        }
        if (config->tp_val6_upper_speed != -1) {
            LOG_INF("Setting TP value 6 to %d...", config->tp_val6_upper_speed);
            zmk_mouse_ps2_tp_value6_upper_plateau_speed_set(config->tp_val6_upper_speed);
        }
    }

    if (config->tp_x_invert) {
        zmk_mouse_ps2_tp_invert_x_set(true);
    }
    if (config->tp_y_invert) {
        zmk_mouse_ps2_tp_invert_y_set(true);
    }
    if (config->tp_xy_swap) {
        zmk_mouse_ps2_tp_swap_xy_set(true);
    }
}

/* Init path wrapper */
void zmk_mouse_ps2_apply_tp_settings(void) {
    zmk_mouse_ps2_apply_tp_settings_impl(false);
}

/*
 * Drives a GPIO-connected power switch to the "off" state. Uses the
 * devicetree flags (e.g. GPIO_ACTIVE_HIGH on nice!nano v2's P0.13)
 * so a raw value of 0 here translates to "inactive" on the pin.
 *
 * Deliberately outside CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING: whether a
 * vcc-gpios switch exists is a board property, independent of whether we idle
 * the device. The init path needs to assert VCC regardless, so keeping this
 * behind the idle-power-saving guard would leave startup unable to power the
 * TrackPoint on boards that have the switch.
 */
static void zmk_mouse_ps2_vcc_set(bool powered) {
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;

    if (config->vcc_gpio.port == NULL) {
        return;
    }

    /* Re-configure as output every time: on cold boot the pin is hi-Z.
     * gpio_pin_set_dt respects the ACTIVE_HIGH/ACTIVE_LOW flag.
     */
    int err = gpio_pin_configure_dt(&config->vcc_gpio,
                                    powered ? GPIO_OUTPUT_ACTIVE : GPIO_OUTPUT_INACTIVE);
    if (err) {
        LOG_ERR("Failed to configure VCC GPIO (%d)", err);
        return;
    }
    LOG_INF("TrackPoint VCC -> %s (P%d.%02d)", powered ? "ON" : "OFF",
            config->vcc_gpio_port_num, config->vcc_gpio.pin);
}

/*
 * Parks the SCL / SDA pins in a configuration that does not back-power
 * the (now-unpowered) TrackPoint via its ESD clamp diodes.
 *
 * - SDA belongs to the UART peripheral, so we switch the UART pinctrl
 *   to its "sleep" state. The user's DTS must define uart0_ps2_sleep
 *   with low-power-enable (the example config already does).
 * - SCL is an ordinary GPIO owned by the PS/2 driver. Driving it as
 *   an output-low is the safest: the line is clamped to GND, which
 *   is below TP's VCC-when-off (0 V) and no current flows through
 *   the diode either direction.
 * - We also suspend the UART device so the peripheral HFCLK request
 *   is released.
 */
static void zmk_mouse_ps2_transport_suspend(void) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    const struct device *ps2_dev = config->ps2_device;
    int err;

    /* Idempotent: a user reset can arrive while idle handling already parked
     * the bus. Re-running the sequence would push 0xF5 at a device whose RX
     * path is about to be reconnected anyway and just burn the write timeout,
     * so leave the pins alone and let the caller carry on with its own work. */
    if (data->transport_parked) {
        return;
    }

    /* 1. Stop the TP from reporting (no-op if already disabled, but also
     *    calls ps2_disable_callback which clears the queue). */
    zmk_mouse_ps2_activity_reporting_disable();

    /* 1b. Detach the parser unconditionally. If activity_reporting_on had
     *     drifted out of sync with the device (e.g. an earlier 0xF4 was lost),
     *     step 1 returned early and left the callback armed - and parked pins
     *     plus an armed parser means the next stray edge is parsed as a
     *     packet. Errors are ignored: "already disabled" is the common case. */
    (void)ps2_disable_callback(ps2_dev);

    /* 2. Reach into the PS/2 UART driver's config to get the underlying
     *    UART device + SCL GPIO. We resolve these via the phandle chain
     *    from our own DT node:
     *        mouse_ps2 --ps2-device--> uart_ps2 --parent(bus)--> uart0
     *
     *    NOTE: we do NOT call pinctrl_apply_state() here. That would
     *    require PINCTRL_DT_DEV_CONFIG_GET on uart0, but Zephyr's
     *    PINCTRL_DT_DEFINE() makes that symbol file-static inside
     *    ps2_uart.c, so we can't reference it from a different TU.
     *    Instead we rely on pm_device_action_run(SUSPEND), which the
     *    nRF UARTE driver implements to switch pinctrl to SLEEP state
     *    (and release the HFCLK request) on its own.
     */
#define MOUSE_PS2_NODE       DT_DRV_INST(0)
#define MOUSE_PS2_PS2_NODE   DT_PHANDLE(MOUSE_PS2_NODE, ps2_device)
#define MOUSE_PS2_UART_NODE  DT_PARENT(MOUSE_PS2_PS2_NODE)

#if DT_NODE_EXISTS(MOUSE_PS2_UART_NODE) && DT_NODE_HAS_STATUS(MOUSE_PS2_UART_NODE, okay)
    const struct device *uart_dev = DEVICE_DT_GET(MOUSE_PS2_UART_NODE);
    const struct gpio_dt_spec scl_gpio =
        GPIO_DT_SPEC_GET(MOUSE_PS2_PS2_NODE, scl_gpios);
#else
    const struct device *uart_dev = NULL;
    const struct gpio_dt_spec scl_gpio = { .port = NULL, .pin = 0, .dt_flags = 0 };
#endif

    (void)ps2_dev;

    /* 3. Disable UART RX IRQ and suspend the UART peripheral.
     *    pm_device SUSPEND on nRF UARTE also applies PINCTRL_STATE_SLEEP
     *    to the SDA pin (low-power-enable), so we don't need to do it
     *    manually. */
    if (uart_dev != NULL) {
        uart_irq_rx_disable(uart_dev);
#if IS_ENABLED(CONFIG_PM_DEVICE)
        err = pm_device_action_run(uart_dev, PM_DEVICE_ACTION_SUSPEND);
        if (err && err != -EALREADY) {
            LOG_WRN("UART suspend returned %d", err);
        }
#endif
    }

    /* 4. Drive SCL low so it cannot back-feed the TP via ESD diodes.
     *    SCL is an ordinary GPIO owned by the ps2_uart driver, not the
     *    UART peripheral, so pm_device doesn't touch it.
     *
     *    NOTE: Use GPIO_OUTPUT_INACTIVE (push-pull drive to GND), NOT
     *    GPIO_INPUT | GPIO_PULL_DOWN. On nRF52 the internal pull-down
     *    is a ~13kΩ resistor; any residual voltage from TP ESD clamps
     *    or PCB parasitics will leak current through it (~30µA measured).
     *    Push-pull output low is a hard connection to GND with no
     *    leakage path. */
    if (scl_gpio.port != NULL) {
        err = gpio_pin_configure_dt(&scl_gpio, GPIO_OUTPUT_INACTIVE);
        if (err) {
            LOG_WRN("SCL low returned %d", err);
        }
    }

    data->transport_parked = true;
}

/*
 * Reverses transport_suspend(): re-applies default pinctrl, resumes the
 * UART peripheral, re-enables RX IRQ. After this the PS/2 driver is
 * ready to talk, but we still need to re-run POR + re-init TP.
 */
static void zmk_mouse_ps2_transport_resume(void) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    int err;

    /* Paired with the guard in transport_suspend(): resuming a bus that was
     * never parked would re-run pinctrl/power-domain actions on a live UART. */
    if (!data->transport_parked) {
        return;
    }

#if DT_NODE_EXISTS(MOUSE_PS2_UART_NODE) && DT_NODE_HAS_STATUS(MOUSE_PS2_UART_NODE, okay)
    const struct device *uart_dev = DEVICE_DT_GET(MOUSE_PS2_UART_NODE);
    const struct gpio_dt_spec scl_gpio =
        GPIO_DT_SPEC_GET(MOUSE_PS2_PS2_NODE, scl_gpios);
#else
    const struct device *uart_dev = NULL;
    const struct gpio_dt_spec scl_gpio = { .port = NULL, .pin = 0, .dt_flags = 0 };
#endif

    /* SCL as input so the ps2_uart driver can take it over again. */
    if (scl_gpio.port != NULL) {
        err = gpio_pin_configure_dt(&scl_gpio, GPIO_INPUT);
        if (err) {
            LOG_WRN("SCL input returned %d", err);
        }
    }

    /* pm_device RESUME on nRF UARTE also re-applies PINCTRL_STATE_DEFAULT
     * (SDA becomes UART_RX again), so again we don't need a manual
     * pinctrl_apply_state() call here. */
#if IS_ENABLED(CONFIG_PM_DEVICE)
    if (uart_dev != NULL) {
        err = pm_device_action_run(uart_dev, PM_DEVICE_ACTION_RESUME);
        if (err && err != -EALREADY) {
            LOG_WRN("UART resume returned %d", err);
        }
    }
#endif

    if (uart_dev != NULL) {
        uart_irq_rx_enable(uart_dev);
    }

    data->transport_parked = false;
}

int zmk_mouse_ps2_power_down(void) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    LOG_INF("TrackPoint power-down: entering idle");

    zmk_mouse_ps2_transport_suspend();

    /* Reset parser state so any leftover bytes from before suspend
     * (or the self-test bytes we'll get on resume) do not poison
     * the next packet stream. */
    zmk_mouse_ps2_activity_reset_packet_buffer();
    data->activity_reporting_on = false;

    /* Clear the discard window here, at the one point in the cycle where no
     * packets can arrive. zmk_mouse_ps2_request_wake_up_discard() only raises
     * the counter, so without this a leftover count from the previous cycle
     * would be the floor for the next one. */
    data->wake_up_packets_to_discard = 0;

    /* Finally cut VCC. Do this AFTER the pins are parked low, to
     * avoid the back-powering scenario described above. */
    zmk_mouse_ps2_vcc_set(false);

    return 0;
}

int zmk_mouse_ps2_power_up(void) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    int err;

    LOG_INF("TrackPoint power-up: leaving idle");

    /* 1. Restore power, then bring the transport back so the self-test bytes
     *    that follow VCC have somewhere to land. */
    zmk_mouse_ps2_vcc_set(true);
    zmk_mouse_ps2_transport_resume();

    if (config->vcc_gpio.port != NULL) {
        /* 2a. Run the RST pulse. On this board the TrackPoint does NOT come up
         *     from a bare VCC power-on: it needs RST held high (reset) and then
         *     dropped (release) before it runs its diagnostic and emits 0xAA.
         *     This is the same pulse the init path uses. */
        zmk_mouse_ps2_init_power_on_reset();

        /* 3a. Consume the self-test bytes. Deliberately NOT
         *     init_wait_for_mouse(): that one answers an unexpected byte with
         *     0xFF, which would reset a device that may still be mid-interview. */
        err = zmk_mouse_ps2_power_cycle_handshake(data->dev);
    } else {
        /* 2b. No switchable rail, so power was never actually removed and the
         *     device never restarted on its own: the RST line is the only way
         *     back. Keep the more persistent handshake here, since an RST that
         *     did not take is worth one retry. */
        zmk_mouse_ps2_init_power_on_reset();
        k_sleep(K_MSEC(CONFIG_ZMK_INPUT_MOUSE_PS2_POST_POR_SETTLE_MS));
        err = zmk_mouse_ps2_init_wait_for_mouse(data->dev);
    }

    if (err) {
        LOG_ERR("TrackPoint did not respond after wake; reporting left off");
        data->activity_reporting_on = false;
        return -EIO;
    }

    /* 4. Let the TP settle after POR. The Z-force sensor needs a brief
     *    period with no mechanical disturbance to establish a stable
     *    baseline. Reporting is still off at this point, so the TrackPoint's
     *    internal drift correction converges without anything reaching the
     *    host. That makes this the one place where drift can be removed rather
     *    than filtered — but every millisecond here is added wake latency, so
     *    the default stays short and the deadzone does the bulk of the work.
     *    See ZMK_INPUT_MOUSE_PS2_POST_POR_SETTLE_MS. */
    k_sleep(K_MSEC(CONFIG_ZMK_INPUT_MOUSE_PS2_POST_POR_SETTLE_MS));

    /* 5. Hard-reset the parser state and open the drift-suppression window.
     *    ⚠️ CRITICAL: This MUST be done BEFORE releasing any mouse buttons
     *    (step 6), because input_report_key() may trigger internal processing
     *    that reads wake_up_packets_to_discard or packet_buffer.
     *
     *    The discard count is deliberately small now. It exists to swallow
     *    genuine garbage in the first few packets after POR, which is a
     *    short-lived, byte-level problem. Recalibration drift is a much longer
     *    one (~1-2s), and the wide discard window that used to try to cover it
     *    was both too short to actually do so and long enough to eat the first
     *    movement the user intended. The magnitude deadzone opened below is
     *    what handles drift; it lets a deliberate push through immediately
     *    while still holding back the small residual deltas. */
    zmk_mouse_ps2_activity_reset_packet_buffer();
    zmk_mouse_ps2_activity_reset_prev_packet();
    zmk_mouse_ps2_request_wake_up_discard(10);
    zmk_mouse_ps2_start_wake_deadzone();

    /* 6. Release any mouse buttons that may be stuck in the pressed
     *    state. This prevents drift caused by the parser thinking a
     *    button is still held (e.g., from garbage bytes before sleep
     *    or interrupted packet sequences).
     *    ⚠️ This is done AFTER parser reset (step 5) to ensure
     *    wake_up_packets_to_discard is already set. */
    zmk_mouse_ps2_release_all_buttons();

    /* 7. Reapply user configuration that lives in TP RAM. */
    zmk_mouse_ps2_apply_tp_settings_impl(true);

    /* 8. Turn reporting back on. */
    err = zmk_mouse_ps2_activity_reporting_enable();
    if (err) {
        LOG_ERR("Could not re-enable reporting after wake: %d", err);
        return err;
    }

    return 0;
}

/*
 * ------------------------------------------------------------------
 * Idle handling entry points (called by the idle-PM glue module)
 * ------------------------------------------------------------------
 *
 * Kept in one place so the glue module never has to know which idle mode the
 * user picked. With ZMK_INPUT_MOUSE_PS2_IDLE_OFF neither branch compiles a
 * body that touches the hardware, and the glue module is not built at all.
 */
int zmk_mouse_ps2_idle_enter(void) {
#if IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_SUSPEND)
    return zmk_mouse_ps2_suspend_transport();
#elif IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING)
    return zmk_mouse_ps2_power_down();
#else
    return 0;
#endif
}

int zmk_mouse_ps2_idle_exit(void) {
#if IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_SUSPEND)
    return zmk_mouse_ps2_resume_transport();
#elif IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_IDLE_POWER_SAVING)
    return zmk_mouse_ps2_power_up();
#else
    return 0;
#endif
}

/*
 * Transport-only suspend: stops reporting and parks SCL/SDA, but leaves the
 * VCC rail up. The TrackPoint keeps its settings and its strain-gauge zero
 * baseline in RAM, so coming back needs nothing more than 0xF4.
 *
 * This is the drift-free idle mode: no power-on reset means no recalibration,
 * which is the whole point - drift after wake is caused by calibrating with
 * the stick under load, not by the device having been idle.
 */
int zmk_mouse_ps2_suspend_transport(void) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    if (data->transport_parked) {
        return 0;
    }

    LOG_INF("TrackPoint idle: stopping reporting (VCC retained)");

    zmk_mouse_ps2_transport_suspend();

    /* Nothing can arrive on a parked bus, so this is the one safe moment to
     * hard-reset parser state. The discard floor is cleared here for the same
     * reason it is cleared in power_down(). */
    zmk_mouse_ps2_activity_reset_packet_buffer();
    data->activity_reporting_on = false;
    data->wake_up_packets_to_discard = 0;

    return 0;
}

int zmk_mouse_ps2_resume_transport(void) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    int err;

    if (!data->transport_parked) {
        return 0;
    }

    LOG_INF("TrackPoint idle: resuming reporting (no POR)");

    zmk_mouse_ps2_transport_resume();

    /* Deliberately no start_wake_deadzone() here. No POR happened, so there is
     * no recalibration offset to mask; the only stale data is whatever the
     * device buffered while the bus was parked, which the discard counter
     * covers. Opening the 1.5s deadzone on every idle wake would eat the first
     * deliberate movement instead. */
    zmk_mouse_ps2_activity_reset_packet_buffer();
    zmk_mouse_ps2_activity_reset_prev_packet();
    zmk_mouse_ps2_request_wake_up_discard(5);

    /* Retry a few times before declaring failure.
     *
     * A single lost 0xF4 leaves the device silent while the bus and the keys
     * keep working, and the idle glue has no state change left to react to
     * while the board stays active - so the pointer would stay dead. Each
     * attempt is cheap and activity_reporting_enable() is idempotent. */
    for (int attempt = 0; attempt < 3; attempt++) {
        err = zmk_mouse_ps2_activity_reporting_enable();
        if (err == 0) {
            /* enable() raises the discard window to its generic 20-packet
             * default. That is right for a power-on, where the device really
             * does dribble garbage, but here it would swallow ~200ms of the
             * first movement after an otherwise instant resume - exactly the
             * "pointer feels dead for a moment after it wakes" complaint this
             * mode exists to avoid. Only the packets the device buffered while
             * F5 was in effect need dropping. */
            data->wake_up_packets_to_discard = 5;
            return 0;
        }

        LOG_WRN("Could not re-enable reporting after idle (attempt %d): %d", attempt + 1, err);
        k_sleep(K_MSEC(50));
    }

    /* Leave the flag false so the next enable attempt really talks to the
     * device instead of short-circuiting on a stale "already on". */
    data->activity_reporting_on = false;
    LOG_ERR("Could not re-enable reporting after idle: %d", err);

    return err;
}

/* ============================================================================
 * VCC power-cycle and full device reset (MS_TP_RESET)
 *
 * Callable from any context: the key behavior only submits the work item, the
 * sequence itself runs on the driver's dedicated PS/2 maintenance queue, so it
 * never blocks keyboard input.
 *
 * This is a real power cycle, not a software reset: VCC is cut long enough for
 * the rail to reach 0V, which is the only thing that clears a TrackPoint's
 * latched Z-force baseline. An RST pulse alone cannot - several TP modules do
 * not even expose a functional reset line - which is why the old RST-only path
 * "worked sometimes" and needed a physical unplug the rest of the time.
 * ============================================================================ */

/*
 * Consumes the self-test bytes the TrackPoint emits after a power-on.
 *
 * Deliberately stricter than zmk_mouse_ps2_init_wait_for_mouse(): that one
 * answers an unexpected byte with 0xFF, which on a device that is still
 * mid-interview starts a second reset on top of the first and leaves the byte
 * stream misaligned. Here an unexpected byte is only discarded, and the
 * attempts are bounded so a genuinely dead device fails in a few seconds
 * instead of blocking the maintenance queue for the better part of a minute.
 */
static int zmk_mouse_ps2_power_cycle_handshake(const struct device *dev) {
    const struct zmk_mouse_ps2_config *config = dev->config;
    uint8_t read_val;
    bool got_self_test = false;

    /* 3 timeouts (~2s each) and at most 8 stale bytes. */
    for (int timeouts = 0, stale = 0; timeouts < 3 && stale < 8;) {
        if (ps2_read(config->ps2_device, &read_val)) {
            timeouts++;
            continue;
        }
        if (read_val == MOUSE_PS2_RESP_SELF_TEST_PASS) {
            got_self_test = true;
            break;
        }
        /* Either a leftover byte from before the rail collapsed, or the 0x00
         * that trails 0xAA. Both are noise here - never answer them. */
        LOG_DBG("Power-cycle: discarding 0x%02x while awaiting self-test", read_val);
        stale++;
    }

    if (!got_self_test) {
        LOG_ERR("Power-cycle: no PS/2 self-test byte after POR");
        return -EIO;
    }

    LOG_INF("Power-cycle: device passed self-test");

    /* Device id follows. A TrackPoint answers 0x00, a wheel mouse 0x03/0x04.
     * Anything unexpected is logged but not fatal: the point of a user reset is
     * to get a working pointer back, not to re-run device identification. */
    if (ps2_read(config->ps2_device, &read_val) == 0) {
        LOG_INF("Power-cycle: device id 0x%02x", read_val);
    } else {
        LOG_WRN("Power-cycle: no device id after self-test");
    }

    return 0;
}

/*
 * The one place that brings the device back from a power-on. Shared by
 * MS_TP_RESET and, when the legacy idle mode is selected, by idle wake.
 * Leaves reporting enabled on success and off on failure, and never leaves its
 * own bookkeeping claiming reporting is on when it is not.
 */
static int zmk_mouse_ps2_power_cycle(const char *reason) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;
    int err;

    LOG_INF("TrackPoint power-cycle (%s)", reason);

    /* Release held buttons before the device disappears: otherwise the host
     * stays in a drag/select state and we can no longer send the release. */
    zmk_mouse_ps2_release_all_buttons();

    if (config->vcc_gpio.port == NULL) {
        /* No switchable rail on this board. Fall back to the RST-only reset:
         * it restarts the device logic, but cannot clear a latched analog
         * baseline, so drift may survive. Better than doing nothing. */
        LOG_WRN("No vcc-gpios on this board; falling back to RST-only reset");

        /* The request can arrive while idle handling has the bus parked; no-op
         * when it is already live. */
        zmk_mouse_ps2_transport_resume();

        zmk_mouse_ps2_activity_reporting_disable();
        zmk_mouse_ps2_init_power_on_reset();
        k_sleep(K_MSEC(CONFIG_ZMK_INPUT_MOUSE_PS2_POST_POR_SETTLE_MS));

        /* Use the strict handshake rather than init_wait_for_mouse(): the
         * latter answers any unexpected byte with 0xFF, which starts a second
         * reset on top of the one we just issued and can leave the byte stream
         * misaligned (pointer dead). It also sleeps 5s between some attempts,
         * which would block this maintenance queue - and every following reset
         * press - for up to ~45s. */
        err = zmk_mouse_ps2_power_cycle_handshake(data->dev);
        if (err) {
            LOG_ERR("RST-only reset: device did not respond; reporting left off");
            data->activity_reporting_on = false;
            return -EIO;
        }
    } else {
        /* 1. Stop reporting and park SDA/SCL BEFORE removing power. Otherwise
         *    the TrackPoint keeps clocking bytes into a live UART while its
         *    rail collapses, and the MCU pins can back-feed it through the ESD
         *    clamps - both prevent a real power-off. */
        zmk_mouse_ps2_transport_suspend();
        data->activity_reporting_on = false;
        data->wake_up_packets_to_discard = 0;

        /* 2. Cut VCC and hold it down long enough for the rail to actually
         *    reach 0V. This is the step the old software-only path lacked: a
         *    reset that never drops the supply cannot clear the Z-force zero
         *    baseline, which is what shows up as constant one-way drift. */
        zmk_mouse_ps2_vcc_set(false);
        k_sleep(K_MSEC(CONFIG_ZMK_INPUT_MOUSE_PS2_VCC_OFF_DISCHARGE_MS));

        /* 3. Restore power, then bring the transport back so the self-test
         *    bytes that follow VCC have somewhere to land. */
        zmk_mouse_ps2_vcc_set(true);
        zmk_mouse_ps2_transport_resume();

        /* 4. Run the RST pulse. On this board the TrackPoint does NOT come up
         *    from a bare VCC power-on: it needs RST held high (reset) and then
         *    dropped (release) before it runs its diagnostic and emits 0xAA.
         *    This is the same pulse the init path and the no-vcc fallback use;
         *    its internal 600ms hold also gives the rail time to stabilise. */
        zmk_mouse_ps2_init_power_on_reset();

        err = zmk_mouse_ps2_power_cycle_handshake(data->dev);
        if (err) {
            LOG_ERR("TrackPoint did not come back after the power-cycle; "
                    "reporting left off so the next &mms retries from a clean state");
            data->activity_reporting_on = false;
            return err;
        }
    }

    /* 4b. Re-identify the device. A power-cycle restarts the TrackPoint, but the
     *     driver's is_trackpoint flag still reflects the pre-cycle state. Without
     *     this, apply_tp_settings_impl() short-circuits on the stale
     *     !is_trackpoint and none of the TP tunables are restored. Must run now,
     *     while the callback is still off, so its ps2_read() responses land in
     *     the read queue (see the parser re-attach in step 8b below). */
    {
        char device_descr[64] = "undetermined device";
        zmk_mouse_ps2_tp_get_device_info(&data->is_trackpoint, &data->manufacturer_id,
                                         &data->secondary_id, &data->rom_id, device_descr,
                                         sizeof(device_descr));
        LOG_INF("Power-cycle: connected device is a %s", device_descr);
    }

    /* 5. Let internal drift correction converge while nothing reaches the
     *    host. Every millisecond here is wake latency, hence the short
     *    default; ZMK_INPUT_MOUSE_PS2_WAKE_DEADZONE_MS covers the rest. */
    k_sleep(K_MSEC(CONFIG_ZMK_INPUT_MOUSE_PS2_POST_POR_SETTLE_MS));

    /* 6. Reset parser state and open the drift window BEFORE any input is
     *    reported, so the first packet cannot be interpreted against stale
     *    buffer contents. */
    zmk_mouse_ps2_activity_reset_packet_buffer();
    zmk_mouse_ps2_activity_reset_prev_packet();
    zmk_mouse_ps2_request_wake_up_discard(10);
    zmk_mouse_ps2_start_wake_deadzone();

    /* 7. Settings live in TP RAM and were just lost with the rail. Push the
     *    live runtime values (not the DTS defaults) back, so a user who tuned
     *    sensitivity with &mms keeps that tuning across a reset. */
    zmk_mouse_ps2_apply_tp_settings_impl(true);

    /* 8. Replay the scroll packet-mode handshake if the board asked for it.
     *    It is a sampling-rate sequence, not a setting, so it does not survive
     *    the power cycle and must run before reporting is re-enabled. */
    if (config->scroll_mode) {
        zmk_mouse_ps2_set_packet_mode(MOUSE_PS2_PACKET_MODE_SCROLL);
    }

    /* 8b. Re-attach the parser. The MCU-side receive path is the half a plain
     *     VCC power-cycle does NOT rebuild: the callback is still disabled from
     *     transport_suspend(), so re-enabled reporting would have nothing to
     *     deliver bytes to — the exact "TP dead until unplug" state this whole
     *     path exists to avoid. Must come AFTER steps 4b/7/8 (their ps2_read
     *     responses need the callback off) and BEFORE step 9 (which only calls
     *     ps2_enable_callback and would arm a callback that was never set). */
#if IS_ENABLED(CONFIG_ZMK_INPUT_MOUSE_PS2_ENABLE_PS2_RESEND_CALLBACK)
    err = ps2_config(config->ps2_device, &zmk_mouse_ps2_activity_callback,
                     &zmk_mouse_ps2_activity_resend_callback);
#else
    err = ps2_config(config->ps2_device, &zmk_mouse_ps2_activity_callback);
#endif
    if (err) {
        LOG_ERR("Power-cycle: could not re-attach parser (%d); reporting left off", err);
        data->activity_reporting_on = false;
        return err;
    }

    /* 9. Turn reporting back on. */
    err = zmk_mouse_ps2_activity_reporting_enable();
    if (err) {
        LOG_ERR("Could not re-enable reporting after power-cycle: %d", err);
        return err;
    }

    LOG_INF("TrackPoint power-cycle complete");
    return 0;
}

/* ============================================================================
 * Full device reset (MS_TP_RESET) - user-facing entry point
 *
 * A thin wrapper around zmk_mouse_ps2_power_cycle(): identical behaviour on
 * every board and in every idle configuration, and it is a genuine VCC
 * power-cycle whenever the devicetree exposes vcc-gpios. The previous version
 * silently degraded to an RST-only pulse unless the optional idle power-saving
 * feature happened to be compiled in, which is why the same key reported
 * "sometimes fixes it, sometimes needs an unplug".
 * ============================================================================ */
static void zmk_mouse_ps2_reset_device_work_cb(struct k_work *work);
static K_WORK_DEFINE(zmk_mouse_ps2_reset_device_work, zmk_mouse_ps2_reset_device_work_cb);

static void zmk_mouse_ps2_reset_device_work_cb(struct k_work *work) {
    ARG_UNUSED(work);

    LOG_INF("TrackPoint full reset triggered by user");

    /* Report the real outcome: the previous version logged "complete"
     * unconditionally, so a power cycle that never got a self-test byte back
     * (pointer still dead) looked like a success in the log. */
    int err = zmk_mouse_ps2_power_cycle("user reset");
    if (err) {
        LOG_ERR("TrackPoint full reset failed: %d; press again to retry", err);
    } else {
        LOG_INF("TrackPoint full reset complete");
    }
}

int zmk_mouse_ps2_reset_device(void) {
    /* The whole sequence blocks for roughly 1.2s (VCC-off hold + power-on
     * settle + post-POR settle, plus the PS/2 traffic in between). Route it to
     * the driver's dedicated maintenance queue so it never stalls keyboard
     * input, and so a second press simply queues behind the first. */
    zmk_mouse_ps2_submit_work(&zmk_mouse_ps2_reset_device_work);
    return 0;
}

/* ============================================================================
 * Snipe / scroll speed (runtime behavior commands, ported from 0.1)
 * ============================================================================ */
int zmk_mouse_ps2_snipe_speed_adjust(int delta) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    int new_level = data->snipe_level + delta;
    if (new_level < 0) {
        new_level = 0;
        LOG_WRN("Snipe speed reached maximum (level 0)");
    } else if (new_level >= MOUSE_PS2_SNIPE_LEVEL_COUNT) {
        new_level = MOUSE_PS2_SNIPE_LEVEL_COUNT - 1;
        LOG_WRN("Snipe speed reached minimum (level %d)", new_level);
    }

    if (new_level != data->snipe_level) {
        data->snipe_level = new_level;
        /* Changing level changes the divisor, so residue accumulated under the
         * old divisor would map to a wrong magnitude. Drop it to avoid a
         * one-off jump right after the level change. */
        data->snipe_residue_x = 0;
        data->snipe_residue_y = 0;
    }

    LOG_INF("Snipe speed level: %d/%d (divisor %d)", data->snipe_level,
            MOUSE_PS2_SNIPE_LEVEL_COUNT - 1, snipe_divisor_table[data->snipe_level]);
    return 0;
}

int zmk_mouse_ps2_scroll_speed_adjust(int amount) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    int16_t new_adjustment = data->scroll_speed_adjustment + amount;

    /* Limit range to -50 to +50 */
    if (new_adjustment < -50) {
        new_adjustment = -50;
        LOG_WRN("Scroll speed adjustment reached minimum (-50)");
    } else if (new_adjustment > 50) {
        new_adjustment = 50;
        LOG_WRN("Scroll speed adjustment reached maximum (+50)");
    }

    data->scroll_speed_adjustment = new_adjustment;

    LOG_INF("Scroll speed adjustment: %+d (positive = slower, negative = faster)",
            new_adjustment);

    return 0;
}

int zmk_mouse_ps2_cursor_gain_adjust(int delta) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    int new_level = data->cursor_gain_level + delta;
    if (new_level < MOUSE_PS2_CURSOR_GAIN_LEVEL_MIN) {
        new_level = MOUSE_PS2_CURSOR_GAIN_LEVEL_MIN;
        LOG_WRN("Cursor gain reached minimum (%s)",
                cursor_gain_table[new_level + MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET].label);
    } else if (new_level > MOUSE_PS2_CURSOR_GAIN_LEVEL_MAX) {
        new_level = MOUSE_PS2_CURSOR_GAIN_LEVEL_MAX;
        LOG_WRN("Cursor gain reached maximum (%s)",
                cursor_gain_table[new_level + MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET].label);
    }

    if (new_level != data->cursor_gain_level) {
        data->cursor_gain_level = new_level;
        zmk_mouse_ps2_settings_save();
    }

    LOG_INF("Cursor gain level: %d (%s, %s)", data->cursor_gain_level,
            cursor_gain_table[data->cursor_gain_level + MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET].label,
            data->cursor_gain_enabled ? "on" : "off");
    return 0;
}

int zmk_mouse_ps2_cursor_gain_set_enabled(bool enabled) {
    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;

    data->cursor_gain_enabled = enabled;
    zmk_mouse_ps2_settings_save();

    LOG_INF("Cursor gain %s (%s)", enabled ? "ON" : "OFF",
            cursor_gain_table[data->cursor_gain_level + MOUSE_PS2_CURSOR_GAIN_LEVEL_OFFSET].label);
    return 0;
}

/* ============================================================================
 * Position-state listener: zero-latency scroll/snipe key tracking (0.1 parity)
 *
 * Subscribes to ZMK's position_state_changed events so mode keys update the
 * driver state immediately on press/release, before the layer system reacts.
 * ============================================================================ */
static int zmk_mouse_ps2_mode_key_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (!ev) {
        return ZMK_EV_EVENT_BUBBLE; /* Not our event, continue propagation */
    }

    struct zmk_mouse_ps2_data *data = &zmk_mouse_ps2_data;
    const struct zmk_mouse_ps2_config *config = &zmk_mouse_ps2_config;

    /* Scroll mode key detection */
    if (config->scroll_mode_key_position >= 0 &&
        ev->position == config->scroll_mode_key_position) {
        bool old_state = data->scroll_mode_key_pressed;
        data->scroll_mode_key_pressed = ev->state;

        if (old_state != ev->state) {
            LOG_INF("Scroll mode key %s (position %d)", ev->state ? "PRESSED" : "RELEASED",
                    ev->position);
        }
    }

    /* Snipe mode key detection */
    if (config->snipe_mode_key_position >= 0 &&
        ev->position == config->snipe_mode_key_position) {
        bool old_state = data->snipe_mode_key_pressed;
        data->snipe_mode_key_pressed = ev->state;

        if (old_state != ev->state) {
            LOG_INF("Snipe mode key %s (position %d)", ev->state ? "PRESSED" : "RELEASED",
                    ev->position);
        }
    }

    return ZMK_EV_EVENT_BUBBLE; /* Continue event propagation (don't block) */
}

ZMK_LISTENER(zmk_mouse_ps2_mode_key_listener, zmk_mouse_ps2_mode_key_listener);
ZMK_SUBSCRIPTION(zmk_mouse_ps2_mode_key_listener, zmk_position_state_changed);

/* ============================================================================
 * Deep-sleep power-off listener (replaces the deleted ext-power node)
 * ============================================================================
 * With the zmk,ext-power-generic node removed, this is the only thing that cuts
 * the TrackPoint's VCC rail when the board enters deep sleep (System OFF). It
 * does exactly what ext-power's PM suspend callback used to do — drive P0.10
 * inactive — but is driven straight off ZMK's activity state machine, so it
 * needs no external power node and no idle-mode option to be selected.
 *
 * Only SLEEP is handled, deliberately NOT IDLE: IDLE must keep the rail up
 * (the idle power-saving option is off specifically to avoid the recalibration
 * drift that comes with cycling power). The event is raised synchronously and
 * sys_poweroff() follows immediately, so the pin is driven low inline here —
 * no work queue, no 0xF5, no parking, no sleep: none of it would complete
 * before the SoC powers down, and parking is pointless when every pin goes
 * hi-Z a moment later anyway. On wake the SoC resets and the init thread runs
 * the single-POR power-up path from scratch.
 */
#if IS_ENABLED(CONFIG_ZMK_SLEEP)
static int zmk_mouse_ps2_sleep_listener(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (ev->state == ZMK_ACTIVITY_SLEEP) {
        zmk_mouse_ps2_vcc_set(false);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(mouse_ps2_sleep, zmk_mouse_ps2_sleep_listener);
ZMK_SUBSCRIPTION(mouse_ps2_sleep, zmk_activity_state_changed);
#endif /* IS_ENABLED(CONFIG_ZMK_SLEEP) */

// Depends on the UART and PS2 init priorities, which are 55 and 45 by default
#define ZMK_MOUSE_PS2_INIT_PRIORITY 90

DEVICE_DT_INST_DEFINE(0, &zmk_mouse_ps2_init, NULL, &zmk_mouse_ps2_data, &zmk_mouse_ps2_config,
                      POST_KERNEL, ZMK_MOUSE_PS2_INIT_PRIORITY, NULL);
