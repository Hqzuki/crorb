/* SPDX-License-Identifier: MIT
 * Scroll coast: inertial scrolling for the PAN layer, written to replace
 * zmk-input-processor-scroll-inertia (user 2026-12-11: "a clunk, then the
 * scroll carries on"). The aim is plain: while the ball turns, its scroll
 * goes out untouched; when it stops, the scroll carries on at the speed it
 * had and fades out.
 *
 * Why not the module: it measured speed as "units per report", so a BLE
 * split packet carrying two 15 ms reports at once read as double speed, and
 * it handed over to the coast mid-roll (on deceleration) with a smoothed,
 * lagging speed. Both made the coast start faster than the finger: a lurch.
 *
 * Here:
 * - Speed is distance over time: the scroll of the reports in the last
 *   window-ms divided by the time they span, so bunched packets do not
 *   change it.
 * - The coast starts only after release-ms without a report, from that
 *   speed, with its first step right away and then one every tick-ms. Each
 *   tick the speed is multiplied by decay/1000 until it drops below stop.
 * - A report during the coast ends it. If the coast is young (credit-ms),
 *   the release was only a BLE gap mid-roll: what the coast already sent is
 *   taken off the following reports, so the scroll does not jump ahead.
 * - The coast sends its own HID scroll reports, scaled by scale/scale-div
 *   like the zip_scroll_scaler after it in the chain.
 */
#define DT_DRV_COMPAT custom_input_processor_scroll_coast

#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/input/input.h>
#include <drivers/input_processor.h>
#include <zmk/hid.h>
#include <zmk/endpoints.h>
#include <zmk/keymap.h>

#define SC_RING 8
/* A gap this long starts a new gesture: older reports no longer count. */
#define SC_GESTURE_GAP_MS 100
/* Events of one sensor report (X and Y) arrive within this many ms. */
#define SC_SAME_REPORT_MS 2

struct scroll_coast_config {
    int8_t layer;
    int32_t scale;
    int32_t scale_div;
    int32_t tick_ms;
    int32_t release_ms;
    int32_t window_ms;
    int32_t start;  /* units per second */
    int32_t stop;   /* units per second */
    int32_t limit;  /* units per second */
    int32_t decay;  /* permille per tick */
    int32_t credit_ms;
    int32_t max_ms;
};

struct sc_entry {
    int64_t t;
    int32_t dy;
    int32_t dx;
};

enum sc_state { SC_IDLE, SC_TRACKING, SC_COASTING };

struct scroll_coast_data {
    const struct device *dev;
    struct k_spinlock lock;
    struct k_work_delayable work;
    enum sc_state state;

    struct sc_entry ring[SC_RING];
    int n;    /* entries in use */
    int head; /* index of the oldest entry */

    /* Coast */
    int64_t coast_start;
    int32_t vy, vx;       /* units per second */
    int64_t acc_y, acc_x; /* output remainders, in units*1000*scale */
    int64_t sent_y, sent_x; /* units*1000 sent by this coast (for credit) */

    /* Credit left from a short coast, taken off the next reports */
    int64_t credit_y, credit_x; /* units*1000 */
    int64_t credit_until;
};

static struct sc_entry *sc_at(struct scroll_coast_data *d, int k) {
    return &d->ring[(d->head + k) % SC_RING];
}

static void sc_clear_ring(struct scroll_coast_data *d) {
    d->n = 0;
    d->head = 0;
}

static void sc_push(struct scroll_coast_data *d, int64_t now, bool is_y, int32_t v) {
    if (d->n > 0) {
        struct sc_entry *last = sc_at(d, d->n - 1);
        if (now - last->t <= SC_SAME_REPORT_MS) {
            if (is_y) {
                last->dy += v;
            } else {
                last->dx += v;
            }
            return;
        }
    }
    if (d->n == SC_RING) {
        d->head = (d->head + 1) % SC_RING;
        d->n--;
    }
    struct sc_entry *e = sc_at(d, d->n);
    e->t = now;
    e->dy = is_y ? v : 0;
    e->dx = is_y ? 0 : v;
    d->n++;
}

/* Speed (units/s) over the reports in the last window: the newest report's
 * time back to the report before the oldest one counted. At least the last
 * interval always counts. */
static bool sc_speed(struct scroll_coast_data *d, const struct scroll_coast_config *cfg,
                     int32_t *vy, int32_t *vx) {
    if (d->n < 2) {
        return false;
    }
    int64_t tl = sc_at(d, d->n - 1)->t;
    int64_t sy = 0, sx = 0, tb = tl;
    for (int k = d->n - 1; k >= 1; k--) {
        struct sc_entry *cur = sc_at(d, k);
        struct sc_entry *prev = sc_at(d, k - 1);
        if (k < d->n - 1 && tl - prev->t > cfg->window_ms) {
            break;
        }
        sy += cur->dy;
        sx += cur->dx;
        tb = prev->t;
    }
    int64_t span = tl - tb;
    if (span < 5) {
        return false;
    }
    *vy = (int32_t)(sy * 1000 / span);
    *vx = (int32_t)(sx * 1000 / span);
    return true;
}

static int32_t sc_mag(int32_t y, int32_t x) {
    int32_t a = abs(y), b = abs(x);
    return a > b ? a + b / 2 : b + a / 2;
}

static int32_t sc_clamp(int32_t v, int32_t lim) {
    return v > lim ? lim : (v < -lim ? -lim : v);
}

/* Move a credit (units*1000) against an event value: returns the value
 * left over and reduces the credit. Only a same-sign credit applies. */
static int32_t sc_apply_credit(int64_t *credit, int32_t value) {
    if (*credit == 0 || value == 0 || ((*credit > 0) != (value > 0))) {
        return value;
    }
    int64_t take = llabs(*credit) / 1000;
    if (take > abs(value)) {
        take = abs(value);
    }
    if (value > 0) {
        *credit -= take * 1000;
        value -= (int32_t)take;
    } else {
        *credit += take * 1000;
        value += (int32_t)take;
    }
    if (llabs(*credit) < 1000) {
        *credit = 0;
    }
    return value;
}

static void sc_send(int16_t x, int16_t y) {
    zmk_hid_mouse_movement_set(0, 0);
    zmk_hid_mouse_scroll_set(x, y);
    zmk_endpoint_send_mouse_report();
    zmk_hid_mouse_scroll_set(0, 0);
}

/* One coast step: advance by the current speed, emit whole output units,
 * then decay. Returns false when the coast is over. Lock held. */
static bool sc_step(struct scroll_coast_data *d, const struct scroll_coast_config *cfg,
                    int16_t *out_y, int16_t *out_x) {
    int64_t step_y = (int64_t)d->vy * cfg->tick_ms; /* units*1000 */
    int64_t step_x = (int64_t)d->vx * cfg->tick_ms;
    d->sent_y += step_y;
    d->sent_x += step_x;

    int64_t unit = 1000LL * cfg->scale_div;
    d->acc_y += step_y * cfg->scale;
    d->acc_x += step_x * cfg->scale;
    int64_t ey = d->acc_y / unit;
    int64_t ex = d->acc_x / unit;
    d->acc_y -= ey * unit;
    d->acc_x -= ex * unit;
    *out_y = (int16_t)ey;
    *out_x = (int16_t)ex;

    d->vy = (int32_t)((int64_t)d->vy * cfg->decay / 1000);
    d->vx = (int32_t)((int64_t)d->vx * cfg->decay / 1000);
    return sc_mag(d->vy, d->vx) >= cfg->stop;
}

static void sc_end_coast(struct scroll_coast_data *d) {
    d->state = SC_IDLE;
    d->vy = 0;
    d->vx = 0;
    d->acc_y = 0;
    d->acc_x = 0;
    d->sent_y = 0;
    d->sent_x = 0;
}

static void sc_work(struct k_work *work) {
    struct k_work_delayable *dw = k_work_delayable_from_work(work);
    struct scroll_coast_data *d = CONTAINER_OF(dw, struct scroll_coast_data, work);
    const struct scroll_coast_config *cfg = d->dev->config;
    int16_t oy = 0, ox = 0;
    bool send = false;
    bool more = false;

    k_spinlock_key_t key = k_spin_lock(&d->lock);
    int64_t now = k_uptime_get();

    if (cfg->layer >= 0 && !zmk_keymap_layer_active(cfg->layer)) {
        sc_end_coast(d);
        sc_clear_ring(d);
    } else if (d->state == SC_TRACKING &&
               (d->n == 0 || now - sc_at(d, d->n - 1)->t < cfg->release_ms - 1)) {
        /* A report came in while this run waited for the lock: the
         * rescheduled run will check again. */
    } else if (d->state == SC_TRACKING) {
        /* Released: start the coast from the measured speed. */
        int32_t vy, vx;
        if (sc_speed(d, cfg, &vy, &vx) && sc_mag(vy, vx) >= cfg->start) {
            d->vy = sc_clamp(vy, cfg->limit);
            d->vx = sc_clamp(vx, cfg->limit);
            d->acc_y = 0;
            d->acc_x = 0;
            d->sent_y = 0;
            d->sent_x = 0;
            d->credit_y = 0;
            d->credit_x = 0;
            d->coast_start = now;
            d->state = SC_COASTING;
            more = sc_step(d, cfg, &oy, &ox);
            send = true;
        } else {
            d->state = SC_IDLE;
        }
    } else if (d->state == SC_COASTING) {
        if (now - d->coast_start > cfg->max_ms) {
            sc_end_coast(d);
        } else {
            more = sc_step(d, cfg, &oy, &ox);
            send = true;
        }
    }

    if (d->state == SC_COASTING) {
        if (more) {
            k_work_schedule(&d->work, K_MSEC(cfg->tick_ms));
        } else {
            sc_end_coast(d);
        }
    }
    k_spin_unlock(&d->lock, key);

    if (send && (oy != 0 || ox != 0)) {
        sc_send(ox, oy);
    }
}

static int sc_handle(const struct device *dev, struct input_event *event, uint32_t p1,
                     uint32_t p2, struct zmk_input_processor_state *state) {
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(state);
    struct scroll_coast_data *d = dev->data;
    const struct scroll_coast_config *cfg = dev->config;

    if (event->type != INPUT_EV_REL ||
        (event->code != INPUT_REL_WHEEL && event->code != INPUT_REL_HWHEEL)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    if (event->value == 0) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    bool is_y = event->code == INPUT_REL_WHEEL;
    int32_t raw = event->value;

    k_spinlock_key_t key = k_spin_lock(&d->lock);
    int64_t now = k_uptime_get();

    if (d->state == SC_COASTING) {
        int32_t cv = is_y ? d->vy : d->vx;
        bool same_dir = cv != 0 && ((cv > 0) == (raw > 0));
        if (same_dir && now - d->coast_start <= cfg->credit_ms) {
            /* Only a gap mid-roll: the coast ran ahead of the finger. */
            d->credit_y = d->sent_y;
            d->credit_x = d->sent_x;
            d->credit_until = now + 100;
        } else {
            d->credit_y = 0;
            d->credit_x = 0;
            if (!same_dir) {
                sc_clear_ring(d); /* reversed or other axis: a new gesture */
            }
        }
        sc_end_coast(d);
        k_work_cancel_delayable(&d->work);
    }

    if (d->n > 0 && now - sc_at(d, d->n - 1)->t > SC_GESTURE_GAP_MS) {
        sc_clear_ring(d);
    }
    sc_push(d, now, is_y, raw);

    if (now > d->credit_until) {
        d->credit_y = 0;
        d->credit_x = 0;
    }
    event->value = sc_apply_credit(is_y ? &d->credit_y : &d->credit_x, raw);

    d->state = SC_TRACKING;
    k_work_reschedule(&d->work, K_MSEC(cfg->release_ms));
    k_spin_unlock(&d->lock, key);

    return ZMK_INPUT_PROC_CONTINUE;
}

static int sc_init(const struct device *dev) {
    struct scroll_coast_data *d = dev->data;
    d->dev = dev;
    k_work_init_delayable(&d->work, sc_work);
    return 0;
}

static const struct zmk_input_processor_driver_api sc_api = {
    .handle_event = sc_handle,
};

#define SC_INST(n)                                                                               \
    static const struct scroll_coast_config sc_config_##n = {                                    \
        .layer = DT_INST_PROP(n, layer),                                                          \
        .scale = DT_INST_PROP(n, scale),                                                          \
        .scale_div = DT_INST_PROP(n, scale_div),                                                  \
        .tick_ms = DT_INST_PROP(n, tick_ms),                                                      \
        .release_ms = DT_INST_PROP(n, release_ms),                                                \
        .window_ms = DT_INST_PROP(n, window_ms),                                                  \
        .start = DT_INST_PROP(n, start),                                                          \
        .stop = DT_INST_PROP(n, stop),                                                            \
        .limit = DT_INST_PROP(n, limit),                                                          \
        .decay = DT_INST_PROP(n, decay),                                                          \
        .credit_ms = DT_INST_PROP(n, credit_ms),                                                  \
        .max_ms = DT_INST_PROP(n, max_ms),                                                        \
    };                                                                                           \
    static struct scroll_coast_data sc_data_##n;                                                 \
    DEVICE_DT_INST_DEFINE(n, sc_init, NULL, &sc_data_##n, &sc_config_##n, POST_KERNEL,           \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &sc_api);

DT_INST_FOREACH_STATUS_OKAY(SC_INST)
