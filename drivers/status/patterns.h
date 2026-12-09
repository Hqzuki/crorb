/* SPDX-License-Identifier: MIT
 * Shared Cornix status patterns. Timing and breathing LUT follow the
 * Cornix indicator, Copyright (c) 2026 numachang.
 * Pure state/render logic shared by the LED controllers.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct status_rgb { uint8_t r, g, b; };
struct status_frame { struct status_rgb inner, outer; };
struct status_state {
    bool peer_known, peer_connected;
    int64_t peer_since;
    bool profile_valid, host_connected, host_open;
    uint8_t profile, battery;
    bool battery_valid;
    int64_t profile_since, low_since, full_since, charge_since;
    bool powered, full_shown;
    /* Per half, whatever the split role: the Cornix left shows the active
     * layer on its outer LED (layer_outer), the right the host profile. The
     * XIAO hides the peer-link blink (hide_peer). */
    bool hide_peer, layer_outer, layer_valid;
    /* XIAO: its tiny RGB dies do not blend at 13/255, so the BLUETOOTH-layer
     * battery colour is shown at 100/255 there. */
    bool bright_battery;
    uint8_t layer;
    /* ZMK activity state is still synchronized for split behavior and sleep.
     * It does not select a separate LED mode. */
    bool idle, remote_active;
    /* Breathing phase offset (ms) to the central's clock, so every half's
     * breathing LED runs in step. 0 on the central itself. */
    int32_t phase_offset;
};

/* Single source of defaults for firmware (roles: see struct status_state). */
#define STATUS_STATE_DEFAULTS .low_since = -1, .full_since = -1
#define STATUS_STATE_INIT {STATUS_STATE_DEFAULTS}
#define STATUS_STATE_INIT_ROLE(central) \
    {STATUS_STATE_DEFAULTS, .hide_peer = (central), .layer_outer = !(central)}

static inline void status_peer(struct status_state *s, bool connected, int64_t now) {
    if (!s->peer_known || s->peer_connected != connected) {
        s->peer_known = true;
        s->peer_connected = connected;
        s->peer_since = now;
    }
}

static inline bool status_profile(struct status_state *s, uint8_t index, bool connected,
                                  bool open, int64_t now) {
    if (s->profile_valid && s->profile == index && s->host_connected == connected &&
        s->host_open == open) {
        return false;
    }
    s->profile_valid = true;
    s->profile = index;
    s->host_connected = connected;
    s->host_open = open;
    s->profile_since = now;
    return true;
}

static inline void status_layer(struct status_state *s, bool valid, uint8_t layer) {
    s->layer_valid = valid;
    s->layer = layer;
}

/* Central-to-peripheral sync payload: param2 bit0 host connected, bit1 host
 * open, bit2 layer present, bit3 central active, bits 8-15 layer id. */
#define STATUS_SYNC_LAYER  4u
#define STATUS_SYNC_ACTIVE 8u
#define STATUS_SYNC_MASK   0xff0fu

static inline uint32_t status_sync_flags(const struct status_state *s) {
    return (uint32_t)s->host_connected | ((uint32_t)s->host_open << 1) |
           (s->idle ? 0 : STATUS_SYNC_ACTIVE) |
           (s->layer_valid ? STATUS_SYNC_LAYER | ((uint32_t)s->layer << 8) : 0);
}

/* Breathing period shared by every half, and the param1 phase field:
 * bits 0-7 profile, bits 8-19 central breathing phase (ms), bit 31 = phase present. */
#define STATUS_BREATH_MS   3000
#define STATUS_SYNC_PHASE  0x80000000u

static inline uint32_t status_breath_phase(const struct status_state *s, int64_t now) {
    int64_t t = (now + s->phase_offset) % STATUS_BREATH_MS;
    return (uint32_t)(t < 0 ? t + STATUS_BREATH_MS : t);
}

static inline uint32_t status_sync_profile(const struct status_state *s, int64_t now) {
    return (uint32_t)s->profile | (status_breath_phase(s, now) << 8) | STATUS_SYNC_PHASE;
}

static inline bool status_receive(struct status_state *s, uint32_t param, uint32_t flags,
                                  int64_t now) {
    uint32_t profile = param & 0xffu;
    if ((param & ~(STATUS_SYNC_PHASE | 0xfffffu)) || (flags & ~STATUS_SYNC_MASK)) {
        return false;
    }
    if (param & STATUS_SYNC_PHASE) {
        uint32_t phase = (param >> 8) & 0xfffu;
        if (phase < STATUS_BREATH_MS) {
            s->phase_offset = (int32_t)phase - (int32_t)(now % STATUS_BREATH_MS);
        }
    }
    status_profile(s, profile, flags & 1, flags & 2, now);
    status_layer(s, flags & STATUS_SYNC_LAYER, (flags >> 8) & 0xff);
    s->remote_active = flags & STATUS_SYNC_ACTIVE;
    return true;
}

static inline void status_battery(struct status_state *s, uint8_t level, int64_t now) {
    if (level > 100) {
        return;
    }
    s->battery = level;
    s->battery_valid = true;

    if (level <= 20) {
        s->low_since = now;
    }

    if (s->powered && level >= 95 && !s->full_shown) {
        s->full_shown = true;
        s->full_since = now;
    } else if (s->powered && level < 90 && s->full_shown) {
        /* Hysteresis: once full, stay steady green until below 90%. */
        s->full_shown = false;
        s->full_since = -1;
        s->charge_since = now;
    }
}

static inline void status_power(struct status_state *s, bool powered, int64_t now) {
    if (s->powered == powered) {
        return;
    }
    s->powered = powered;
    s->charge_since = now;
    s->full_shown = powered && s->battery >= 95;
    s->full_since = s->full_shown ? now : -1;
}

/* Host BT profiles 0-4 (BLUETOOTH layer selects all five). */
static inline struct status_rgb status_profile_color(uint8_t profile) {
    static const struct status_rgb colors[] = {
        {0,0,13}, {13,0,0}, {0,13,0}, {13,8,0}, {10,0,13},
    };
    return profile < 5 ? colors[profile] : (struct status_rgb){7,7,7};
}

/* Layer ids follow config/crorb_layout.keymap: MAC, WIN, ONISHI, NUM, FN,
 * BLUETOOTH, WINDOW, PAN, GESTURE, MOUSE. Only this keymap exists (the old stock-Cornix
 * table was removed: if a build ever missed one of the CONFIG_CRORB_* role
 * symbols it silently picked the stock table, whose colours are all permuted). */
#define STATUS_LAYER_BLUETOOTH 5
#define STATUS_LAYER_MOUSE     9 /* auto-mouse temp layer, never shown */
static inline struct status_rgb status_layer_color(uint8_t layer) {
    static const struct status_rgb colors[] = {
        {0,0,13},   /* 0 MAC: same blue as BT slot 0 */
        {13,0,0},   /* 1 WIN: same red as BT slot 1 */
        {13,2,5},   /* 2 ONISHI: pink (trial layer) */
        {0,13,0},   /* 3 NUM: green (the old NUMFN colour) */
        {13,3,0},   /* 4 FN: orange */
        {8,8,8},    /* 5 BLUETOOTH: white */
        {6,0,13},   /* 6 WINDOW: purple */
        {13,8,0},   /* 7 PAN: yellow */
        {13,0,13},  /* 8 GESTURE: magenta */
        {0,13,13},  /* 9 MOUSE: cyan */
    };
    return layer < sizeof(colors) / sizeof(colors[0]) ? colors[layer] : (struct status_rgb){0};
}

static inline struct status_frame status_render(const struct status_state *s, int64_t now) {
    struct status_frame f = {0};

    /* Turn off all LEDs while idle. */
    if (s->idle && !s->powered) {
        return f;
    }

    const struct status_rgb red = {13,0,0};
    const struct status_rgb blue = {0,0,13};
    const struct status_rgb green = {0,13,0};

    int64_t low = now - s->low_since;
    int64_t peer = now - s->peer_since;

    /* Each half uses its own latest battery sample. Keep the outer layer/
     * profile indicator; temporarily replace only the inner LED while BT is
     * the displayed layer. Unknown is dark, distinct from a measured 0%. */
    if (s->layer_valid && s->layer == STATUS_LAYER_BLUETOOTH) {
        if (s->battery_valid) {
            uint8_t v = s->bright_battery ? 100 : 13;
            f.inner = s->battery <= 20 ? (struct status_rgb){v,0,0} :
                      s->battery <= 50 ? (struct status_rgb){v,v*8/13,0} :
                                         (struct status_rgb){0,v,0};
        }

    /* Reserve the whole low-battery pattern, including its dark gaps. */
    } else if (s->low_since >= 0 && low >= 0 && low < 1200) {
        if (low < 400 || low >= 800) {
            f.inner = red;
        }

    } else if (!s->hide_peer && s->peer_known && peer >= 0 &&
               peer < (s->peer_connected ? 3000 : 10000)) {
        if (s->peer_connected || peer % 1000 < 400) {
            f.inner = blue;
        }

    } else if (s->powered) {
        if (s->full_shown) {
            f.inner = green; /* charge complete: steady while USB stays connected */
        } else {
            static const uint8_t breath[60] = {
                0,0,0,1,1,2,3,4,5,7,8,9,11,13,14,16,18,19,21,23,
                24,25,27,28,29,30,31,31,32,32,32,32,31,31,30,29,28,27,25,24,
                23,21,19,18,16,14,13,11,9,8,7,5,4,3,2,1,1,0,0,0
            };
            /* Scale the original 0..32 curve to a maximum of 13/255. */
            f.inner.g = breath[((now - s->charge_since) % 2000) * 60 / 2000] * 13 / 32;
        }
    }

    if (s->layer_outer) {
        if (s->layer_valid) {
            /* Steady colour for every layer (WIN/MAC no longer breathe). */
            f.outer = status_layer_color(s->layer);
        }
    } else if (s->profile_valid) {
        /* Show the selected slot steadily while active, even disconnected. */
        f.outer = status_profile_color(s->profile);
    }

    return f;
}
