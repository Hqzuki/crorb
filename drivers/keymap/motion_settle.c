/* SPDX-License-Identifier: MIT
 * Motion settle: a gesture layer (WINDOW, GESTURE) that is switched on while
 * the ball is still rolling does not turn that roll into a gesture.
 *
 * Two kinds of instance share one clock of "last ball motion":
 *   - stamp (gate absent): placed in the base chain; only records the time.
 *   - gate: placed first in a layer's chain. If one of its layers became
 *     active while the ball had moved within quiet-ms, ball motion on that
 *     layer is dropped until the ball has been still for quiet-ms; then the
 *     gesture works as usual. Releasing the layer clears the block.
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

struct motion_settle_data {
    bool blocked;
    bool was_active;
};

static int64_t ms_last_motion = -100000;

static int motion_settle_handle(const struct device *dev, struct input_event *event,
                                uint32_t param1, uint32_t param2,
                                struct zmk_input_processor_state *state) {
    ARG_UNUSED(param1); ARG_UNUSED(param2); ARG_UNUSED(state);
    const struct motion_settle_config *cfg = dev->config;
    struct motion_settle_data *data = dev->data;

    if (event->type != INPUT_EV_REL ||
        (event->code != INPUT_REL_X && event->code != INPUT_REL_Y)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    int64_t now = k_uptime_get();
    int64_t gap = now - ms_last_motion;
    if (event->value != 0) {
        ms_last_motion = now;
    }
    if (!cfg->gate || !data->blocked) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    if (gap >= cfg->quiet_ms) {
        /* The ball rested: this is a new, intended stroke. */
        data->blocked = false;
        return ZMK_INPUT_PROC_CONTINUE;
    }
    event->value = 0;
    return ZMK_INPUT_PROC_STOP;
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
    static struct motion_settle_data ms_data_##n;                                                \
    DEVICE_DT_INST_DEFINE(n, NULL, NULL, &ms_data_##n, &ms_config_##n, POST_KERNEL,              \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &motion_settle_api);

DT_INST_FOREACH_STATUS_OKAY(MS_INST)

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
#define MS_DEV_REF(n) DEVICE_DT_INST_GET(n),
static const struct device *const ms_devs[] = {DT_INST_FOREACH_STATUS_OKAY(MS_DEV_REF)};

static int motion_settle_listener(const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    int64_t now = k_uptime_get();
    for (size_t i = 0; i < ARRAY_SIZE(ms_devs); i++) {
        const struct motion_settle_config *cfg = ms_devs[i]->config;
        struct motion_settle_data *data = ms_devs[i]->data;
        if (!cfg->gate) {
            continue;
        }
        bool active = false;
        for (size_t j = 0; j < cfg->num_layers; j++) {
            if (zmk_keymap_layer_active(cfg->layers[j])) {
                active = true;
                break;
            }
        }
        if (active && !data->was_active) {
            /* Switched on: block if the ball is still rolling. */
            data->blocked = (now - ms_last_motion) < cfg->quiet_ms;
        } else if (!active) {
            data->blocked = false;
        }
        data->was_active = active;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(motion_settle, motion_settle_listener);
ZMK_SUBSCRIPTION(motion_settle, zmk_layer_state_changed);
#endif
