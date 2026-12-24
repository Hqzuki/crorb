/* SPDX-License-Identifier: MIT
 * Backlog drop: no cursor jump after a Bluetooth stall (user 2026-12-24: "now
 * and then the cursor leaps, as if what had piled up is sent at once").
 *
 * ZMK queues up to 20 mouse reports (~300 ms of rolling) for the host. When
 * the radio stalls they pile up and then all go out together. While
 * max-queued reports are already waiting, new cursor reports are dropped, so
 * the cursor pauses and carries on from there instead of leaping.
 *
 * Whole reports only (X and Y up to the sync event), so no axis is left over
 * for the next one. ZMK_INPUT_PROC_STOP works in the base chain only: ZMK
 * ignores it in layer overrides. Clicks and keys are not touched. On USB the
 * queue is always empty, so nothing is ever dropped.
 */
#define DT_DRV_COMPAT custom_input_processor_backlog_drop

#include <zephyr/kernel.h>
#include <zephyr/input/input.h>
#include <drivers/input_processor.h>

struct backlog_drop_config {
    uint8_t max_queued;
};

struct backlog_drop_data {
    bool in_report;
    bool dropping;
};

#if IS_ENABLED(CONFIG_ZMK_BLE)
extern struct k_msgq zmk_hog_mouse_msgq; /* ZMK app/src/hog.c */
static uint32_t queued(void) { return k_msgq_num_used_get(&zmk_hog_mouse_msgq); }
#else
static uint32_t queued(void) { return 0; }
#endif

static int backlog_drop_handle(const struct device *dev, struct input_event *event,
                               uint32_t param1, uint32_t param2,
                               struct zmk_input_processor_state *state) {
    ARG_UNUSED(param1); ARG_UNUSED(param2); ARG_UNUSED(state);
    const struct backlog_drop_config *cfg = dev->config;
    struct backlog_drop_data *data = dev->data;

    if (event->type != INPUT_EV_REL ||
        (event->code != INPUT_REL_X && event->code != INPUT_REL_Y)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    if (!data->in_report) {
        data->dropping = queued() >= cfg->max_queued;
    }
    data->in_report = !event->sync;
    return data->dropping ? ZMK_INPUT_PROC_STOP : ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api backlog_drop_api = {
    .handle_event = backlog_drop_handle,
};

#define BD_INST(n)                                                                               \
    static const struct backlog_drop_config bd_config_##n = {                                    \
        .max_queued = DT_INST_PROP(n, max_queued),                                               \
    };                                                                                           \
    static struct backlog_drop_data bd_data_##n;                                                 \
    DEVICE_DT_INST_DEFINE(n, NULL, NULL, &bd_data_##n, &bd_config_##n, POST_KERNEL,              \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &backlog_drop_api);

DT_INST_FOREACH_STATUS_OKAY(BD_INST)
