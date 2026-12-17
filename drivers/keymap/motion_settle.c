/* SPDX-License-Identifier: MIT
 * Motion settle: while the ball is rolling, the WINDOW / GESTURE layer keys
 * do not switch their layer, so the roll stays a cursor move (user
 * 2026-12-17: "while the ball moves no other layer is needed").
 *
 * Every instance records the time of the last ball motion (a stamp is placed
 * first in every listener chain). A gate instance lists the layers it
 * guards: if one of them is switched on within quiet-ms of ball motion, it
 * is switched straight back off. A tap of a layer-tap key still sends its
 * key; holding it while the ball rolls simply does nothing.
 */
#define DT_DRV_COMPAT custom_input_processor_motion_settle

#include <zephyr/kernel.h>
#include <zephyr/input/input.h>
#include <drivers/input_processor.h>
#include <zmk/keymap.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>

struct motion_settle_config {
    bool gate;
    uint16_t quiet_ms;
    const uint8_t *layers;
    size_t num_layers;
};

static int64_t ms_last_motion = -100000;

static int motion_settle_handle(const struct device *dev, struct input_event *event,
                                uint32_t param1, uint32_t param2,
                                struct zmk_input_processor_state *state) {
    ARG_UNUSED(dev); ARG_UNUSED(param1); ARG_UNUSED(param2); ARG_UNUSED(state);

    if (event->type == INPUT_EV_REL &&
        (event->code == INPUT_REL_X || event->code == INPUT_REL_Y) && event->value != 0) {
        ms_last_motion = k_uptime_get();
    }
    return ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api motion_settle_api = {
    .handle_event = motion_settle_handle,
};

#define MS_INST(n)                                                                               \
    static const uint8_t ms_layers_##n[] = DT_INST_PROP_OR(n, layers, {});                       \
    static const struct motion_settle_config ms_config_##n = {                                   \
        .gate = DT_INST_PROP(n, gate),                                                           \
        .quiet_ms = DT_INST_PROP(n, quiet_ms),                                                   \
        .layers = ms_layers_##n,                                                                 \
        .num_layers = DT_INST_PROP_LEN_OR(n, layers, 0),                                         \
    };                                                                                           \
    DEVICE_DT_INST_DEFINE(n, NULL, NULL, NULL, &ms_config_##n, POST_KERNEL,                      \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &motion_settle_api);

DT_INST_FOREACH_STATUS_OKAY(MS_INST)

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
#define MS_DEV_REF(n) DEVICE_DT_INST_GET(n),
static const struct device *const ms_devs[] = {DT_INST_FOREACH_STATUS_OKAY(MS_DEV_REF)};

static int motion_settle_listener(const zmk_event_t *eh) {
    const struct zmk_layer_state_changed *ev = as_zmk_layer_state_changed(eh);
    if (ev == NULL || !ev->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    int64_t idle = k_uptime_get() - ms_last_motion;
    for (size_t i = 0; i < ARRAY_SIZE(ms_devs); i++) {
        const struct motion_settle_config *cfg = ms_devs[i]->config;
        if (!cfg->gate || idle >= cfg->quiet_ms) {
            continue;
        }
        for (size_t j = 0; j < cfg->num_layers; j++) {
            if (cfg->layers[j] == ev->layer) {
                /* Ball still rolling: keep the cursor, undo the layer. */
                zmk_keymap_layer_deactivate(ev->layer, false);
                return ZMK_EV_EVENT_BUBBLE;
            }
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(motion_settle, motion_settle_listener);
ZMK_SUBSCRIPTION(motion_settle, zmk_layer_state_changed);
#endif
