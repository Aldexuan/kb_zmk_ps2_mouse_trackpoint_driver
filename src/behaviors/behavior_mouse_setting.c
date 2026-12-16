#define DT_DRV_COMPAT zmk_behavior_mouse_setting

#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/mouse_settings.h>
#include <zmk/input_mouse_ps2.h>

#define INCREMENT_TP_SENSITIVITY 10
#define INCREMENT_TP_NEG_INERTIA 1
#define INCREMENT_TP_VALUE6 5
#define INCREMENT_TP_PTS_THRESHOLD 1
#define INCREMENT_SCROLL_SPEED 5

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

/* Parameter metadata for &mms (displayed by the ZMK Studio keymap editor). */
static const struct behavior_parameter_value_metadata mms_param_values[] = {
    /* Device control */
    {.display_name = "Log", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = MS_LOG},
    {.display_name = "Settings Reset",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_RESET},
    /* Sensitivity */
    {.display_name = "Sens+",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_SENSITIVITY_INCR},
    {.display_name = "Sens-",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_SENSITIVITY_DECR},
    /* Negative inertia */
    {.display_name = "NegInertia+",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_NEG_INERTIA_INCR},
    {.display_name = "NegInertia-",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_NEG_INERTIA_DECR},
    /* Value6 upper plateau speed */
    {.display_name = "MaxSpeed+",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_VALUE6_INCR},
    {.display_name = "MaxSpeed-",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_VALUE6_DECR},
    /* Press-to-select threshold */
    {.display_name = "PTSThresh+",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_PTS_THRESHOLD_INCR},
    {.display_name = "PTSThresh-",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_TP_PTS_THRESHOLD_DECR},
    /* Device reset */
    {.display_name = "TPReset", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = MS_TP_RESET},
    /* Snipe speed */
    {.display_name = "SnipeSpeed+",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_SNIPE_SPEED_INCR},
    {.display_name = "SnipeSpeed-",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_SNIPE_SPEED_DECR},
    /* Cursor speed gain */
    {.display_name = "Gain+",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_CURSOR_GAIN_INCR},
    {.display_name = "Gain-",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_CURSOR_GAIN_DECR},
    {.display_name = "GainOn",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_CURSOR_GAIN_ON},
    {.display_name = "GainOff",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_CURSOR_GAIN_OFF},
    /* Scroll speed */
    {.display_name = "ScrollSpeed+",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_SCROLL_SPEED_INCR},
    {.display_name = "ScrollSpeed-",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = MS_SCROLL_SPEED_DECR},
};

static const struct behavior_parameter_metadata_set mms_param_set[] = {
    {
        .param1_values = mms_param_values,
        .param1_values_len = ARRAY_SIZE(mms_param_values),
    }
};

static const struct behavior_parameter_metadata mms_metadata = {
    .sets = mms_param_set,
    .sets_len = ARRAY_SIZE(mms_param_set),
};

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    switch (binding->param1) {

    case MS_LOG:
        return zmk_mouse_ps2_settings_log();
    case MS_RESET:
        return zmk_mouse_ps2_settings_reset();
    case MS_TP_SENSITIVITY_INCR:
        return zmk_mouse_ps2_tp_sensitivity_change(INCREMENT_TP_SENSITIVITY);
    case MS_TP_SENSITIVITY_DECR:
        return zmk_mouse_ps2_tp_sensitivity_change(-INCREMENT_TP_SENSITIVITY);

    case MS_TP_NEG_INERTIA_INCR:
        return zmk_mouse_ps2_tp_neg_inertia_change(INCREMENT_TP_NEG_INERTIA);
    case MS_TP_NEG_INERTIA_DECR:
        return zmk_mouse_ps2_tp_neg_inertia_change(-INCREMENT_TP_NEG_INERTIA);

    case MS_TP_VALUE6_INCR:
        return zmk_mouse_ps2_tp_value6_upper_plateau_speed_change(INCREMENT_TP_VALUE6);
    case MS_TP_VALUE6_DECR:
        return zmk_mouse_ps2_tp_value6_upper_plateau_speed_change(-INCREMENT_TP_VALUE6);

    case MS_TP_PTS_THRESHOLD_INCR:
        return zmk_mouse_ps2_tp_pts_threshold_change(INCREMENT_TP_PTS_THRESHOLD);
    case MS_TP_PTS_THRESHOLD_DECR:
        return zmk_mouse_ps2_tp_pts_threshold_change(-INCREMENT_TP_PTS_THRESHOLD);

    case MS_TP_RESET:
        return zmk_mouse_ps2_reset_device();

    case MS_SNIPE_SPEED_INCR:
        return zmk_mouse_ps2_snipe_speed_adjust(-1); // lower level = faster
    case MS_SNIPE_SPEED_DECR:
        return zmk_mouse_ps2_snipe_speed_adjust(+1); // higher level = slower

    case MS_CURSOR_GAIN_INCR:
        return zmk_mouse_ps2_cursor_gain_adjust(+1); // higher multiplier = faster
    case MS_CURSOR_GAIN_DECR:
        return zmk_mouse_ps2_cursor_gain_adjust(-1); // lower multiplier = slower
    case MS_CURSOR_GAIN_ON:
        return zmk_mouse_ps2_cursor_gain_set_enabled(true);
    case MS_CURSOR_GAIN_OFF:
        return zmk_mouse_ps2_cursor_gain_set_enabled(false);

    case MS_SCROLL_SPEED_INCR:
        return zmk_mouse_ps2_scroll_speed_adjust(-INCREMENT_SCROLL_SPEED); // Negative = faster
    case MS_SCROLL_SPEED_DECR:
        return zmk_mouse_ps2_scroll_speed_adjust(INCREMENT_SCROLL_SPEED); // Positive = slower
    }

    return -ENOTSUP;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

// Initialization Function
static int zmk_behavior_mouse_setting_init(const struct device *dev) { return 0; };

static const struct behavior_driver_api zmk_behavior_mouse_setting_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &mms_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

BEHAVIOR_DT_INST_DEFINE(0, zmk_behavior_mouse_setting_init, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &zmk_behavior_mouse_setting_driver_api);
