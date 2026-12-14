/* SPDX-License-Identifier: MIT
 * NUM IME: numbers and symbols on NUM always go out half-width, even when
 * the host IME is in Japanese (user 2026-12-14).
 *
 * &ime_kp is &kp for the NUM layer. Before the first of them in one NUM
 * hold it taps LANG2 (Mac 英数 / IME off). When NUM is released it taps
 * LANG1 back, but only if the IME was Japanese before: the keyboard cannot
 * read the IME, so it goes by the last LANG1/LANG2 it sent itself. Until
 * one has been sent (just after boot) it still taps LANG2 but does not
 * switch back afterwards.
 *
 * Both taps are written straight to the HID report, not raised as keycode
 * events, so &aml_gate (which ends AML on LANG1/LANG2) and this file's own
 * tracking do not see them. Holding NUM and letting go without a NUM key
 * (a tap of its LANG1) sends nothing extra.
 */
#define DT_DRV_COMPAT custom_behavior_ime_kp

#include <zephyr/kernel.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/hid.h>
#include <zmk/endpoints.h>
#include <zmk/keymap.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/keys.h>

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

struct ime_kp_config {
    const char *kp;
    uint8_t layer;
};

/* Last IME state the keyboard set: -1 unknown, 0 English, 1 Japanese. */
static int8_t ime_jp = -1;
static bool switched; /* LANG2 sent during this NUM hold */
static bool restore;  /* send LANG1 when NUM is released */

static void ime_tap(uint32_t usage) {
    zmk_hid_press(usage);
    zmk_endpoint_send_report(HID_USAGE_KEY);
    zmk_hid_release(usage);
    zmk_endpoint_send_report(HID_USAGE_KEY);
}

static int ime_kp_invoke(struct zmk_behavior_binding *binding,
                         struct zmk_behavior_binding_event event, bool pressed) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct ime_kp_config *cfg = dev->config;
    if (pressed && !switched && ime_jp != 0) {
        ime_tap(LANG2);
        switched = true;
        restore = ime_jp == 1;
    }
    struct zmk_behavior_binding inner = {.behavior_dev = cfg->kp, .param1 = binding->param1};
    return zmk_behavior_invoke_binding(&inner, event, pressed);
}

static int ime_kp_pressed(struct zmk_behavior_binding *binding,
                          struct zmk_behavior_binding_event event) {
    return ime_kp_invoke(binding, event, true);
}

static int ime_kp_released(struct zmk_behavior_binding *binding,
                           struct zmk_behavior_binding_event event) {
    return ime_kp_invoke(binding, event, false);
}

static const struct behavior_driver_api ime_kp_api = {
    .binding_pressed = ime_kp_pressed,
    .binding_released = ime_kp_released,
};

#define IME_KP_INST(n)                                                                           \
    static const struct ime_kp_config ime_kp_config_##n = {                                      \
        .kp = DEVICE_DT_NAME(DT_INST_PHANDLE(n, kp)),                                            \
        .layer = DT_INST_PROP(n, layer),                                                         \
    };                                                                                           \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &ime_kp_config_##n, POST_KERNEL,                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &ime_kp_api);

DT_INST_FOREACH_STATUS_OKAY(IME_KP_INST)

static int num_ime_listener(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *kc = as_zmk_keycode_state_changed(eh);
    if (kc != NULL) {
        if (kc->state && kc->usage_page == HID_USAGE_KEY) {
            if (kc->keycode == HID_USAGE_KEY_KEYBOARD_LANG1) {
                ime_jp = 1;
                restore = false; /* chosen by hand: nothing to put back */
            } else if (kc->keycode == HID_USAGE_KEY_KEYBOARD_LANG2) {
                ime_jp = 0;
                restore = false;
            }
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (as_zmk_layer_state_changed(eh) != NULL && switched) {
        const struct ime_kp_config *cfg = DEVICE_DT_INST_GET(0)->config;
        if (!zmk_keymap_layer_active(cfg->layer)) {
            if (restore) {
                ime_tap(LANG1);
            } else if (ime_jp < 0) {
                ime_jp = 0; /* the LANG2 above left it in English */
            }
            switched = false;
            restore = false;
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(num_ime, num_ime_listener);
ZMK_SUBSCRIPTION(num_ime, zmk_keycode_state_changed);
ZMK_SUBSCRIPTION(num_ime, zmk_layer_state_changed);

#endif
