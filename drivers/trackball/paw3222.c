/* SPDX-License-Identifier: Apache-2.0
 * PAW3222 register protocol based on the Google LLC / sekigon-gonnoc work.
 * Cornix ZMK GPIO integration.
 * SDIO MUST be released while the sensor responds; SPIM with MOSI and MISO
 * on the same pin does not provide that guarantee.
 */
#define DT_DRV_COMPAT crorb_paw3222_gpio
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <string.h>
LOG_MODULE_REGISTER(cornix_paw, CONFIG_ZMK_LOG_LEVEL);

/* PAW3222 automatic Sleep1/2/3 downshift (register layout as in Nordic's
 * PAW3212 driver, which shares the map): Sleep1/2 enable = OPERATION_MODE
 * (0x05) bits 4/3, Sleep3 enable = CONFIGURATION (0x06) bit 5 (off by default).
 * They were kept OFF while awake (e0b7482) because the first small movement
 * after a pause felt late, but that was before the split-lag fixes. Trial: all
 * three ON while awake too. If the lag returns, lower PAW3222_AWAKE_STAGES
 * (0 = full frame rate while awake). */
#define PAW3222_OP_SLEEP12   (BIT(4) | BIT(3))
#define PAW3222_CFG_SLEEP3   BIT(5)
#define PAW3222_CFG_RESET    BIT(7)
#define PAW3222_AWAKE_STAGES 1 /* Sleep1 only while awake (user, 2026-12-02): Sleep2 saved ~nothing; suspend still uses 3 */
/* Enter times (SLEEPn register bits 0-3, ETM): Sleep2/3 step 20.48 s,
 * value n = (n + 1) steps, counted from when motion stops: Sleep2 after
 * ~20 s, Sleep3 after ~41 s. Only used in suspend (AWAKE_STAGES = 1).
 * Sample-rate bits 4-7: Sleep2 set below, Sleep3 stays at the default. */
#define PAW3222_SLEEP2_ETM 0
#define PAW3222_SLEEP3_ETM 1
/* Sleep2 sample interval (bits 4-7): 64 ms + n * 64 ms. 0 = 64 ms, the
 * shortest, so waking from Sleep2 is quick (the default felt slow). */
#define PAW3222_SLEEP2_FREQ 0

/* Candidate GPIOs and the detected signal-role mapping, kept in RAM only. */
struct paw_config {
    struct gpio_dt_spec candidates[4];
    struct gpio_dt_spec sck, sdio, motion, auxiliary;
    bool probing;
};
struct paw_dev_config {
    const struct paw_config *pins;
    uint16_t cpi, interval;
    uint8_t deadzone;
    uint8_t divisor;
};
struct paw_data {
    const struct device *dev;
    struct gpio_callback irq;
    struct k_work_delayable work;
    struct k_work_q queue;
    const struct paw_config *port; /* connector with a responding sensor */
    struct paw_config active_port;
    atomic_t suspended;
    uint8_t misses;
    int16_t pending_x, pending_y;
    int16_t rem_x, rem_y; /* output-divisor remainders */
};
/* Probe every signal-pin permutation on boot; no mapping is written to flash. */
K_THREAD_STACK_DEFINE(paw_stack, 1536);

#include "paw3222_wire.h"

/* Both helpers expect write protection to be off (0x09 = 0x5a). */
/* freq < 0 keeps the sensor's default sample interval. */
static int write_sleep_reg(const struct paw_config *c, uint8_t reg, int freq, uint8_t etm) {
    int v = read_reg(c, reg);
    if (v < 0) { return v; }
    uint8_t hi = freq < 0 ? (v & 0xf0) : (uint8_t)((freq & 0x0f) << 4);
    return write_reg(c, reg, hi | (etm & 0x0f));
}
/* Enable the first `stages` downshift stages (0-3). */
static int write_sleep_stages(const struct paw_config *c, int stages) {
    int op = read_reg(c, 0x05);
    if (op < 0) { return op; }
    uint8_t want = (stages >= 1 ? BIT(4) : 0) | (stages >= 2 ? BIT(3) : 0);
    int rc = write_reg(c, 0x05, (op & ~PAW3222_OP_SLEEP12) | want);
    if (rc < 0) { return rc; }
    int cfg = read_reg(c, 0x06);
    if (cfg < 0) { return cfg; }
    cfg &= ~(PAW3222_CFG_SLEEP3 | PAW3222_CFG_RESET);
    return write_reg(c, 0x06, cfg | (stages >= 3 ? PAW3222_CFG_SLEEP3 : 0));
}
static bool configure(const struct paw_config *c, uint16_t cpi) {
    if (read_reg(c, 0x00) != 0x30) { return false; }
    int cfg = read_reg(c, 0x06);
    if (cfg < 0 || write_reg(c, 0x06, cfg | 0x80) < 0) { return false; }
    k_sleep(K_MSEC(2));
    if (write_reg(c, 0x09, 0x5a) < 0) { return false; }
    bool ok = write_sleep_reg(c, 0x0b, PAW3222_SLEEP2_FREQ, PAW3222_SLEEP2_ETM) >= 0 &&
              write_sleep_reg(c, 0x0c, -1, PAW3222_SLEEP3_ETM) >= 0 &&
              write_sleep_stages(c, PAW3222_AWAKE_STAGES) >= 0 &&
              write_reg(c, 0x0d, cpi / 38) >= 0 && write_reg(c, 0x0e, cpi / 38) >= 0;
    int lock = write_reg(c, 0x09, 0);
    if (!ok || lock < 0) { return false; }
    if (read_reg(c, 0x02) < 0 || read_reg(c, 0x03) < 0 ||
        read_reg(c, 0x04) < 0 || read_reg(c, 0x12) < 0) { return false; }
    return read_reg(c, 0x00) == 0x30;
}
/* Switch the sensor's automatic sleep downshift stages. */
static int set_sleep_modes(const struct paw_config *c, int stages) {
    if (write_reg(c, 0x09, 0x5a) < 0) { return -EIO; }
    int rc = write_sleep_stages(c, stages);
    int lock = write_reg(c, 0x09, 0);
    return rc < 0 ? rc : lock;
}
static void release_candidates(const struct paw_config *base) {
    for (int i = 0; i < ARRAY_SIZE(base->candidates); i++) {
        gpio_pin_configure_dt(&base->candidates[i], GPIO_INPUT);
    }
}
static void make_role(struct gpio_dt_spec *dst, const struct gpio_dt_spec *src,
                      bool active_low, bool pull_up) {
    *dst = *src;
    dst->dt_flags &= ~(GPIO_ACTIVE_LOW | GPIO_PULL_UP);
    if (active_low) { dst->dt_flags |= GPIO_ACTIVE_LOW; }
    if (pull_up) { dst->dt_flags |= GPIO_PULL_UP; }
}
static bool identify_permutation(struct paw_config *candidate) {
    /* Open-drain outputs reduce contention if a candidate is the MOTION output. */
    if (gpio_pin_configure_dt(&candidate->sck,
                              GPIO_OUTPUT | GPIO_OPEN_DRAIN | GPIO_PULL_UP) < 0 ||
        gpio_pin_set_dt(&candidate->sck, 1) < 0 ||
        gpio_pin_configure_dt(&candidate->sdio, GPIO_INPUT | GPIO_PULL_UP) < 0 ||
        gpio_pin_configure_dt(&candidate->auxiliary,
                              GPIO_OUTPUT | GPIO_OPEN_DRAIN | GPIO_PULL_UP) < 0 ||
        gpio_pin_set_dt(&candidate->auxiliary, 0) < 0 ||
        gpio_pin_configure_dt(&candidate->motion, GPIO_INPUT | GPIO_PULL_UP) < 0) {
        return false;
    }
    int id1a = read_reg(candidate, 0x00);
    int id1b = read_reg(candidate, 0x00);
    int id2a = read_reg(candidate, 0x01);
    int id2b = read_reg(candidate, 0x01);
    if (id1a != 0x30 || id1a != id1b || id2a < 0 || id2a == 0x00 ||
        id2a == 0xff || id2a != id2b) {
        return false;
    }
    LOG_INF("PAW3222 candidate product IDs: 0x%02x / 0x%02x", id1a, id2a);
    return true;
}
static bool activate_detected_pins(struct paw_config *c) {
    /* Set inactive/high output values atomically when leaving open-drain probe mode. */
    c->probing = false;
    return gpio_pin_configure_dt(&c->sck, GPIO_OUTPUT_ACTIVE) == 0 &&
           gpio_pin_configure_dt(&c->sdio, GPIO_INPUT | GPIO_PULL_UP) == 0 &&
           gpio_pin_configure_dt(&c->auxiliary, GPIO_OUTPUT_INACTIVE) == 0 &&
           gpio_pin_configure_dt(&c->motion, GPIO_INPUT | GPIO_PULL_UP) == 0;
}
static bool discover(struct paw_data *d, const struct paw_config *base, uint16_t cpi) {
    /* Prefer the standard LisM map (D10/D9/D8/D7), then try every other map. */
    static const int probe_order[] = {3, 2, 1, 0};
    static const uint8_t dnum[] = {7, 8, 9, 10};
    for (int si = 0; si < 4; si++) {
        int sck = probe_order[si];
        for (int di = 0; di < 4; di++) {
            int sdio = probe_order[di];
            if (sdio == sck) { continue; }
            for (int ci = 0; ci < 4; ci++) {
                int ncs = probe_order[ci];
                if (ncs == sck || ncs == sdio) { continue; }
                int motion = 6 - sck - sdio - ncs;
                struct paw_config candidate = {0};
                memcpy(candidate.candidates, base->candidates, sizeof(candidate.candidates));
                candidate.probing = true;
                make_role(&candidate.sck, &base->candidates[sck], false, true);
                make_role(&candidate.sdio, &base->candidates[sdio], false, true);
                make_role(&candidate.auxiliary, &base->candidates[ncs], true, true);
                make_role(&candidate.motion, &base->candidates[motion], true, true);
                if (identify_permutation(&candidate) && activate_detected_pins(&candidate) &&
                    configure(&candidate, cpi)) {
                    d->active_port = candidate;
                    d->port = &d->active_port;
                    LOG_INF("PAW3222 map: SCK D%u, SDIO D%u, CS D%u, MOTION D%u",
                            dnum[sck], dnum[sdio], dnum[ncs], dnum[motion]);
                    return true;
                }
                release_candidates(base);
                k_busy_wait(50);
            }
        }
    }
    release_candidates(base);
    return false;
}
static void schedule(struct paw_data *d, k_timeout_t delay) {
    if (!atomic_get(&d->suspended)) {
        k_work_reschedule_for_queue(&d->queue, &d->work, delay);
    }
}
static void irq_handler(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    ARG_UNUSED(port); ARG_UNUSED(pins);
    struct paw_data *d = CONTAINER_OF(cb, struct paw_data, irq);
    /* Never disarm the level-sensitive wake signal while entering System OFF. */
    if (atomic_get(&d->suspended)) { return; }
    const struct paw_config *c = d->port;
    if (c) { gpio_pin_interrupt_configure_dt(&c->motion, GPIO_INT_DISABLE); }
    schedule(d, K_NO_WAIT);
}
static bool attach(struct paw_data *d, const struct paw_config *c) {
    gpio_init_callback(&d->irq, irq_handler, BIT(c->motion.pin));
    if (gpio_add_callback(c->motion.port, &d->irq) < 0) { return false; }
    d->pending_x = 0;
    d->pending_y = 0;
    d->port = c;
    return true;
}
static void detach(struct paw_data *d) {
    const struct paw_config *c = d->port;
    gpio_pin_interrupt_configure_dt(&c->motion, GPIO_INT_DISABLE);
    d->port = NULL;
    d->pending_x = 0;
    d->pending_y = 0;
    gpio_remove_callback(c->motion.port, &d->irq);
}
/* Accumulate tiny deltas inside a per-axis deadzone. Opposing sensor jitter
 * cancels out; intentional slow movement is emitted once it leaves the zone. */
static int delta_magnitude(int value) {
    return value < 0 ? -value : value;
}

static bool filter_micro_vibration(struct paw_data *d, int x, int y, uint8_t deadzone,
                                   int *out_x, int *out_y) {
    d->pending_x += x;
    d->pending_y += y;
    if (delta_magnitude(d->pending_x) <= deadzone &&
        delta_magnitude(d->pending_y) <= deadzone) {
        return false;
    }
    *out_x = d->pending_x;
    *out_y = d->pending_y;
    d->pending_x = 0;
    d->pending_y = 0;
    return true;
}

/* Motion waiting for the split link: when the radio stalls, up to 32 events
 * (~240 ms of rolling) pile up in ZMK's queue and then reach the cursor in one
 * jump (user 2026-12-24). From TB_MAX_QUEUED on, new samples are read and thrown
 * away. Normally the queue is empty, so slow or fine motion is not affected. */
#if IS_ENABLED(CONFIG_CRORB_TB)
#define TB_MAX_QUEUED 6 /* events; one report = X + Y = 2 */
extern struct k_msgq input_event_msgq; /* ZMK app/src/split/bluetooth/service.c */
static bool link_backed_up(void) {
    return k_msgq_num_used_get(&input_event_msgq) >= TB_MAX_QUEUED;
}
#else
static bool link_backed_up(void) { return false; }
#endif

static void sample_work(struct k_work *work) {
    struct paw_data *d = CONTAINER_OF(k_work_delayable_from_work(work), struct paw_data, work);
    const struct paw_dev_config *cfg = d->dev->config;
    if (atomic_get(&d->suspended)) { return; }
    if (!d->port) {
        const struct paw_config *base = cfg->pins;
        if (!discover(d, base, cfg->cpi) || !attach(d, &d->active_port)) {
            d->port = NULL;
            if (++d->misses >= CONFIG_CRORB_PAW3222_PROBE_ATTEMPTS) {
                LOG_WRN("PAW3222 signal map not found after %u scans; polling stopped", d->misses);
                return;
            }
            schedule(d, K_SECONDS(2));
            return;
        }
        LOG_INF("PAW3222 ready (%u CPI)", cfg->cpi);
    }
    d->misses = 0;
    const struct paw_config *c = d->port;
    int status = read_reg(c, 0x02);
    if (status < 0 || (status == 0xff && read_reg(c, 0x00) != 0x30)) {
        detach(d);
        schedule(d, K_SECONDS(2));
        return;
    }
    if (status & BIT(7)) {
        int x, y, filtered_x, filtered_y;
        if (read_xy(c, &x, &y) == 0 && (x || y) && !link_backed_up() &&
            filter_micro_vibration(d, (int8_t)x, (int8_t)y, cfg->deadzone,
                                   &filtered_x, &filtered_y)) {
            /* Sensor runs at a high CPI so it notices tiny motion early; the
             * output is divided back down with the remainder carried, so the
             * cursor speed is host-independent and slow motion is not lumpy. */
            int sx = filtered_x + d->rem_x, sy = filtered_y + d->rem_y;
            int ox = sx / cfg->divisor, oy = sy / cfg->divisor;
            d->rem_x = sx - ox * cfg->divisor;
            d->rem_y = sy - oy * cfg->divisor;
            if (ox || oy) {
                input_report_rel(d->dev, INPUT_REL_X, (int8_t)ox, false, K_FOREVER);
                input_report_rel(d->dev, INPUT_REL_Y, (int8_t)oy, true, K_FOREVER);
            }
        }
    }
    if (gpio_pin_get_dt(&c->motion) > 0) {
        schedule(d, K_MSEC(cfg->interval));
        return;
    }
    gpio_pin_interrupt_configure_dt(&c->motion, GPIO_INT_EDGE_TO_ACTIVE);
    /* Close the race between the last level read and enabling the interrupt. */
    if (gpio_pin_get_dt(&c->motion) > 0) {
        gpio_pin_interrupt_configure_dt(&c->motion, GPIO_INT_DISABLE);
        schedule(d, K_NO_WAIT);
    }
}
static int port_init(const struct paw_config *c) {
    const struct gpio_dt_spec *pins[] = {&c->candidates[0], &c->candidates[1],
                                         &c->candidates[2], &c->candidates[3]};
    for (int i = 0; i < ARRAY_SIZE(pins); i++) {
        if (!gpio_is_ready_dt(pins[i])) { return -ENODEV; }
        int rc = gpio_pin_configure_dt(pins[i], GPIO_INPUT);
        if (rc < 0) { return rc; }
    }
    return 0;
}
static int paw_init(const struct device *dev) {
    const struct paw_dev_config *cfg = dev->config;
    struct paw_data *d = dev->data;
    int rc = port_init(cfg->pins);
    if (rc < 0) { return rc; }
    d->dev = dev;
    k_work_init_delayable(&d->work, sample_work);
    k_work_queue_start(&d->queue, paw_stack, K_THREAD_STACK_SIZEOF(paw_stack),
                       K_PRIO_PREEMPT(10), NULL);
    schedule(d, K_MSEC(500));
    return 0;
}
#if IS_ENABLED(CONFIG_PM_DEVICE)
static void resume_sampling(struct paw_data *d) {
    if (d->port) {
        gpio_pin_interrupt_configure_dt(&d->port->motion, GPIO_INT_DISABLE);
        set_sleep_modes(d->port, PAW3222_AWAKE_STAGES);
    }
    atomic_clear(&d->suspended);
    schedule(d, K_NO_WAIT);
}
static int paw_pm_action(const struct device *dev, enum pm_device_action action) {
    struct paw_data *d = dev->data;
    switch (action) {
    case PM_DEVICE_ACTION_SUSPEND: {
        atomic_set(&d->suspended, 1);
        struct k_work_sync sync;
        k_work_cancel_delayable_sync(&d->work, &sync);
        /* The worker may have changed ports before cancellation completed. */
        const struct paw_config *c = d->port;
        if (!c) {
            /* Never power off a keyless central without an available wake pin.
             * Do not resurrect exhausted sensor probes on each sleep attempt. */
            atomic_clear(&d->suspended);
            if (d->misses < CONFIG_CRORB_PAW3222_PROBE_ATTEMPTS) {
                schedule(d, K_SECONDS(2)); /* Continue the cancelled probe. */
            }
            return -EBUSY;
        }
        int level = gpio_pin_get_dt(&c->motion);
        if (level != 0) {
            resume_sampling(d);
            return level < 0 ? level : -EBUSY;
        }
        /* Make sure all of Sleep1/2/3 are on before System OFF.
         * Level sensing is retained by nRF52840 System OFF, unlike an edge.
         */
        set_sleep_modes(c, 3);
        int rc = gpio_pin_interrupt_configure_dt(&c->motion, GPIO_INT_LEVEL_ACTIVE);
        if (rc < 0) { resume_sampling(d); return rc; }
        level = gpio_pin_get_dt(&c->motion);
        if (level != 0) {
            resume_sampling(d);
            return level < 0 ? level : -EBUSY;
        }
        return 0;
    }
    case PM_DEVICE_ACTION_RESUME:
        if (atomic_get(&d->suspended)) {
            d->misses = 0;
            resume_sampling(d);
        }
        return 0;
    default:
        return -ENOTSUP;
    }
}
#endif
#define PAW_DEFINE(n) \
    BUILD_ASSERT(DT_INST_PROP(n, res_cpi) >= 608 && DT_INST_PROP(n, res_cpi) <= 4826 \
                 && DT_INST_PROP(n, res_cpi) % 38 == 0, "Invalid PAW3222 CPI"); \
    BUILD_ASSERT(DT_INST_PROP(n, poll_interval_ms) > 0, "Invalid polling interval"); \
    BUILD_ASSERT(DT_INST_PROP(n, output_divisor) >= 1 && DT_INST_PROP(n, output_divisor) <= 8, \
                 "output-divisor must be 1..8"); \
    BUILD_ASSERT(DT_INST_PROP_OR(n, deadzone, 1) >= 0 && DT_INST_PROP_OR(n, deadzone, 1) <= 16, \
                 "Sensor deadzone must be from 0 to 16"); \
    BUILD_ASSERT(DT_INST_PROP_LEN(n, autodetect_gpios) == 4, \
                 "Autodetection requires exactly four signal GPIOs"); \
    static struct paw_data paw_data_##n; \
    static const struct paw_config paw_pins_##n = { \
        .candidates = { \
            GPIO_DT_SPEC_GET_BY_IDX(DT_DRV_INST(n), autodetect_gpios, 0), \
            GPIO_DT_SPEC_GET_BY_IDX(DT_DRV_INST(n), autodetect_gpios, 1), \
            GPIO_DT_SPEC_GET_BY_IDX(DT_DRV_INST(n), autodetect_gpios, 2), \
            GPIO_DT_SPEC_GET_BY_IDX(DT_DRV_INST(n), autodetect_gpios, 3), \
        }, \
    }; \
    static const struct paw_dev_config paw_config_##n = { \
        .pins = &paw_pins_##n, \
        .cpi = DT_INST_PROP(n, res_cpi), .interval = DT_INST_PROP(n, poll_interval_ms), \
        .deadzone = DT_INST_PROP_OR(n, deadzone, 1), \
        .divisor = DT_INST_PROP(n, output_divisor), \
    }; \
    PM_DEVICE_DT_INST_DEFINE(n, paw_pm_action); \
    DEVICE_DT_INST_DEFINE(n, paw_init, PM_DEVICE_DT_INST_GET(n), &paw_data_##n, &paw_config_##n, \
                          POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, NULL);
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "Enable exactly one Cornix sensor node");
DT_INST_FOREACH_STATUS_OKAY(PAW_DEFINE)
