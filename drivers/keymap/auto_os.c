/* SPDX-License-Identifier: MIT
 * BLE read-pattern approach: cormoran/zmk-feature-os-detection,
 * src/os_detection_ble.c blob 71014c18274f10023b6b5878db97c2bd6b9b958f.
 * See auto_os.LICENSE for attribution. No USB hooks or custom RPC.
 * The result is remembered per bonded host: a host that cached our GATT data
 * reads nothing on reconnect, so without memory a Mac would fall back to WIN.
 */
#include <stdint.h>
#include <string.h>
#include <zephyr/settings/settings.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/keymap.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

enum evidence {
    REPORT_MAP = BIT(0), HID_INFO = BIT(1), PNP_ID = BIT(2), APPEARANCE = BIT(3),
    APPLE_SERVICE = BIT(4),
};
enum host_os { OS_UNKNOWN, OS_WIN, OS_APPLE };

/* These are stable keymap IDs, not Studio display-order indices.
 * The layer order is MAC (0, default), WIN (1). ZMK never deactivates the
 * default layer, so Windows is selected by activating WIN on top of MAC
 * (cornix-zmk-custom had WIN first and activated MAC on top instead). */
#define MAC_LAYER_ID 0
#define WIN_LAYER_ID 1

struct host_session {
    struct bt_conn *conn; /* retained only until disconnect */
    uint8_t reads;
    bool settled;
    enum host_os os;
    int64_t deadline;
    uint8_t probe_attempts;
    int64_t probe_at;
};
static struct host_session sessions[CONFIG_BT_MAX_CONN];
static struct k_spinlock session_lock;

static enum host_os classify(uint8_t reads) {
    if (reads & APPLE_SERVICE) { return OS_APPLE; }
    if ((reads & (PNP_ID | APPEARANCE)) == (PNP_ID | APPEARANCE)) {
        return OS_WIN; /* Also Linux/BlueZ: indistinguishable with this signal. */
    }
    if ((reads & (REPORT_MAP | HID_INFO)) == (REPORT_MAP | HID_INFO)) {
        return OS_WIN; /* Android uses the same base modifier layout. */
    }
    if (reads & (REPORT_MAP | PNP_ID)) {
        /* Recorded macOS capture read only DIS PnP ID (no Report Map).
         * iOS read only Report Map. Evaluate these after the WIN rules. */
        return OS_APPLE;
    }
    return OS_UNKNOWN;
}

/* How sure a set of reads is; a weaker guess never replaces a remembered,
 * surer one (a partial read on reconnect must not flip a known host). */
static uint8_t confidence(uint8_t reads) {
    if (reads & APPLE_SERVICE) { return 3; }
    if ((reads & (PNP_ID | APPEARANCE)) == (PNP_ID | APPEARANCE)) { return 3; }
    if (classify(reads) == OS_APPLE) { return 2; }
    return classify(reads) == OS_WIN ? 1 : 0;
}

/* Remembered result per host address, saved in flash under crorb_os/hosts.
 * Only touched on the system work queue and while settings load at boot. */
struct saved_host {
    bt_addr_le_t addr;
    uint8_t os;
    uint8_t confidence;
};
static struct saved_host saved[ZMK_BLE_PROFILE_COUNT];
/* Remember a result only once the host's reads have been quiet this long, so
 * a half-finished discovery is never stored. */
#define SAVE_AFTER_MS 10000

static const struct saved_host *saved_for(int profile, const bt_addr_le_t *addr) {
    if (profile < 0 || profile >= ZMK_BLE_PROFILE_COUNT || !saved[profile].confidence ||
        bt_addr_le_cmp(&saved[profile].addr, addr)) {
        return NULL;
    }
    return &saved[profile];
}

static bool needs_apple_probe(const struct host_session *s) {
    /* Preserve the old passive path for Mac, Windows and unknown/cached
     * connections. Only the observed iPad/Android collision needs a query.
     * In particular, do not query Mac while its discovery is still settling.
     */
    return s->settled && s->os == OS_WIN && !(s->reads & APPEARANCE) &&
           (s->reads & (REPORT_MAP | HID_INFO)) == (REPORT_MAP | HID_INFO);
}

static void update_layout(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(update_work, update_layout);
static void request_update(void) { k_work_reschedule(&update_work, K_NO_WAIT); }

static int saved_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    const char *next;
    if (!settings_name_steq(name, "hosts", &next) || next) { return -ENOENT; }
    if (len != sizeof(saved)) { return 0; } /* other layout: learn again */
    ssize_t rc = read_cb(cb_arg, saved, sizeof(saved));
    if (rc != sizeof(saved)) {
        memset(saved, 0, sizeof(saved));
        return rc < 0 ? (int)rc : -EIO;
    }
    return 0;
}
static int saved_commit(void) {
    request_update();
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(crorb_os, "crorb_os", NULL, saved_set, saved_commit, NULL);

/* iPadOS 27 was observed reading Map + Info + PnP, identical to Android.
 * Positive ANCS/AMS service discovery resolves that ambiguity. Discover only
 * service declarations: never read notification/media values or subscribe.
 * One retained context serializes requests, including disconnect cancellation.
 */
static const struct bt_uuid_128 ancs_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x7905f431, 0xb5ce, 0x4e99, 0xa40f, 0x4b1e122d00d0));
static const struct bt_uuid_128 ams_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x89d3502b, 0x0f36, 0x433a, 0x8ef4, 0xc502ad55f8dc));
static struct {
    struct bt_conn *conn;
    struct bt_gatt_discover_params params;
    bool done;
} probe;
static void probe_hosts(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(probe_work, probe_hosts);
static void request_probe(void) { k_work_reschedule(&probe_work, K_NO_WAIT); }

static uint8_t probe_result(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                            struct bt_gatt_discover_params *params) {
    ARG_UNUSED(params);
    const struct bt_gatt_service_val *service = attr ? attr->user_data : NULL;
    bool apple = service &&
        (!bt_uuid_cmp(service->uuid, &ancs_uuid.uuid) ||
         !bt_uuid_cmp(service->uuid, &ams_uuid.uuid));
    if (attr && !apple) { return BT_GATT_ITER_CONTINUE; }
    uint8_t index = bt_conn_index(conn);
    k_spinlock_key_t key = k_spin_lock(&session_lock);
    bool current = index < ARRAY_SIZE(sessions) && sessions[index].conn == conn;
    if (current && apple) {
        sessions[index].reads |= APPLE_SERVICE;
        sessions[index].settled = true;
        sessions[index].os = OS_APPLE;
    }
    probe.done = true;
    k_spin_unlock(&session_lock, key);
    if (current) {
        LOG_INF("Bluetooth OS Apple service: conn=%u found=%u", index, apple);
        if (apple) { request_update(); }
    }
    request_probe();
    return BT_GATT_ITER_STOP;
}

static void probe_hosts(struct k_work *work) {
    ARG_UNUSED(work);
    struct bt_conn *release = NULL, *cancel = NULL, *start = NULL;
    int64_t now = k_uptime_get(), next = INT64_MAX;
    k_spinlock_key_t key = k_spin_lock(&session_lock);
    if (probe.conn) {
        uint8_t index = bt_conn_index(probe.conn);
        if (probe.done) {
            release = probe.conn;
            probe.conn = NULL;
        } else if (index >= ARRAY_SIZE(sessions) || sessions[index].conn != probe.conn) {
            cancel = probe.conn;
        } else {
            k_spin_unlock(&session_lock, key);
            return; /* Completion or disconnect wakes this work. */
        }
    }
    if (!cancel) {
        for (size_t i = 0; i < ARRAY_SIZE(sessions); i++) {
            struct host_session *s = &sessions[i];
            if (!s->conn || !needs_apple_probe(s) || s->probe_attempts >= 3) { continue; }
            if (s->probe_at <= now && !start) {
                start = bt_conn_ref(s->conn);
                s->probe_attempts++;
                s->probe_at = now + 4000;
            } else if (s->probe_at < next) { next = s->probe_at; }
        }
        if (start) {
            probe.conn = start;
            probe.done = false;
            probe.params = (struct bt_gatt_discover_params){
                .func = probe_result, .type = BT_GATT_DISCOVER_PRIMARY,
                .start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
                .end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
            };
        }
    }
    k_spin_unlock(&session_lock, key);
    if (release) { bt_conn_unref(release); }
    if (cancel) {
        bt_gatt_cancel(cancel, &probe.params);
        key = k_spin_lock(&session_lock);
        probe.done = true;
        k_spin_unlock(&session_lock, key);
        request_probe();
    } else if (start) {
        int rc = bt_gatt_discover(start, &probe.params);
        if (rc < 0) {
            LOG_INF("Bluetooth OS Apple probe: conn=%u start failed=%d", bt_conn_index(start), rc);
            key = k_spin_lock(&session_lock);
            probe.done = true;
            k_spin_unlock(&session_lock, key);
            request_probe();
        }
    } else if (next != INT64_MAX) {
        k_work_schedule(&probe_work, K_MSEC(MAX(0, next - k_uptime_get())));
    }
}

static void update_layout(struct k_work *work) {
    ARG_UNUSED(work);
    int64_t now = k_uptime_get();
    int64_t next = INT64_MAX;
    enum host_os os = OS_UNKNOWN;
    uint8_t active_confidence = 0;
    bool save = false;
    uint8_t finalized[CONFIG_BT_MAX_CONN] = {0};
    bool probe_candidate = false;
    /* ZMK returns a reference, including when this is not the active endpoint. */
    struct bt_conn *active = zmk_ble_active_profile_conn();
    struct zmk_endpoint_instance endpoint = zmk_endpoint_get_selected();
    k_spinlock_key_t key = k_spin_lock(&session_lock);
    for (size_t i = 0; i < ARRAY_SIZE(sessions); i++) {
        struct host_session *s = &sessions[i];
        if (!s->conn) { continue; }
        if (s->reads && !s->settled) {
            if (now >= s->deadline) {
                s->settled = true;
                s->os = classify(s->reads);
                finalized[i] = s->reads;
                probe_candidate |= needs_apple_probe(s);
            } else if (s->deadline < next) {
                next = s->deadline;
            }
        }
        if (s->conn == active &&
            endpoint.transport == ZMK_TRANSPORT_BLE) {
            os = s->os;
            active_confidence = confidence(s->reads);
        }
        if (s->settled && s->os != OS_UNKNOWN) {
            int64_t save_at = s->deadline + SAVE_AFTER_MS;
            const bt_addr_le_t *addr = bt_conn_get_dst(s->conn);
            int profile = zmk_ble_profile_index(addr);
            uint8_t sure = confidence(s->reads);
            const struct saved_host *known = saved_for(profile, addr);
            if (profile < 0 || profile >= ZMK_BLE_PROFILE_COUNT ||
                (known && (known->confidence > sure ||
                           (known->os == s->os && known->confidence == sure)))) {
                continue;
            }
            if (now < save_at) {
                next = MIN(next, save_at);
                continue;
            }
            saved[profile] = (struct saved_host){.os = s->os, .confidence = sure};
            bt_addr_le_copy(&saved[profile].addr, addr);
            save = true;
        }
    }
    k_spin_unlock(&session_lock, key);
    if (active && endpoint.transport == ZMK_TRANSPORT_BLE) {
        const struct saved_host *known =
            saved_for(zmk_ble_active_profile_index(), bt_conn_get_dst(active));
        if (known && known->confidence > active_confidence) { os = known->os; }
    }
    if (probe_candidate) { request_probe(); }
    if (active) { bt_conn_unref(active); }
    if (save) {
        int rc = settings_save_one("crorb_os/hosts", saved, sizeof(saved));
        if (rc < 0) { LOG_ERR("Could not remember host OS (%d)", rc); }
    }
    for (size_t i = 0; i < ARRAY_SIZE(finalized); i++) {
        if (finalized[i]) {
            LOG_INF("Bluetooth OS evidence: conn=%u reads=0x%02x result=%d",
                    (unsigned)i, (unsigned)finalized[i], classify(finalized[i]));
        }
    }

    /* WIN until this host is known, or has just been seen, to be Apple. */
    bool win = os != OS_APPLE;
    if (zmk_keymap_layer_active(WIN_LAYER_ID) != win) {
        int rc = win ? zmk_keymap_layer_activate(WIN_LAYER_ID, false)
                     : zmk_keymap_layer_deactivate(WIN_LAYER_ID, false);
        if (rc < 0) {
            LOG_ERR("Could not apply automatic host layout (%d)", rc);
        } else {
            LOG_INF("Automatic Bluetooth layout: %s", win ? "WIN" : "Apple");
        }
    }
    /* Preserve any immediate request queued by a callback during this run. */
    if (next != INT64_MAX) {
        k_work_schedule(&update_work, K_MSEC(MAX(0, next - k_uptime_get())));
    }
}

static void host_connected(struct bt_conn *conn, uint8_t err) {
    struct bt_conn_info info;
    if (err || bt_conn_get_info(conn, &info) || info.type != BT_CONN_TYPE_LE ||
        info.role != BT_CONN_ROLE_PERIPHERAL) { return; }
    /* The split peer has the opposite role and must never affect host OS. */
    uint8_t index = bt_conn_index(conn);
    if (index >= ARRAY_SIZE(sessions)) { return; }
    struct bt_conn *ref = bt_conn_ref(conn);
    k_spinlock_key_t key = k_spin_lock(&session_lock);
    struct bt_conn *old = sessions[index].conn;
    sessions[index] = (struct host_session){.conn = ref, .probe_at = k_uptime_get() + 2000};
    k_spin_unlock(&session_lock, key);
    if (old) { bt_conn_unref(old); }
    LOG_INF("Bluetooth OS host connected: conn=%u (waiting for read evidence)", index);
    request_update();
    request_probe();
}

static void host_disconnected(struct bt_conn *conn, uint8_t reason) {
    ARG_UNUSED(reason);
    uint8_t index = bt_conn_index(conn);
    if (index >= ARRAY_SIZE(sessions)) { return; }
    k_spinlock_key_t key = k_spin_lock(&session_lock);
    struct bt_conn *old = NULL;
    if (sessions[index].conn == conn) {
        old = sessions[index].conn;
        sessions[index] = (struct host_session){0};
    }
    k_spin_unlock(&session_lock, key);
    if (old) { bt_conn_unref(old); request_update(); request_probe(); }
}

static bool observe_read(struct bt_conn *conn, const struct bt_gatt_attr *attr) {
    if (!conn) { return true; }
    uint8_t bit;
    if (!bt_uuid_cmp(attr->uuid, BT_UUID_HIDS_REPORT_MAP)) { bit = REPORT_MAP; }
    else if (!bt_uuid_cmp(attr->uuid, BT_UUID_HIDS_INFO)) { bit = HID_INFO; }
    else if (!bt_uuid_cmp(attr->uuid, BT_UUID_DIS_PNP_ID)) { bit = PNP_ID; }
    else if (!bt_uuid_cmp(attr->uuid, BT_UUID_GAP_APPEARANCE)) { bit = APPEARANCE; }
    else { return true; } /* Battery polls and report reads cannot delay settling. */
    uint8_t index = bt_conn_index(conn);
    if (index >= ARRAY_SIZE(sessions)) { return true; }
    bool changed = false;
    uint8_t reads = 0;
    k_spinlock_key_t key = k_spin_lock(&session_lock);
    struct host_session *s = &sessions[index];
    if (s->conn == conn && !(s->reads & bit)) {
        s->reads |= bit;
        /* Keep observing throughout the connection. Late discovery must be
         * able to refine a guess, without repeated polls restarting it. */
        s->settled = false;
        s->deadline = k_uptime_get() + CONFIG_CRORB_AUTO_OS_SETTLE_MS;
        reads = s->reads;
        changed = true;
    }
    k_spin_unlock(&session_lock, key);
    if (changed) {
        LOG_INF("Bluetooth OS read: conn=%u signal=0x%02x reads=0x%02x",
                index, bit, reads);
        request_update();
    }
    return true; /* Observe only; never reject a read. */
}

static struct bt_gatt_authorization_cb authorization = {.read_authorize = observe_read};
BT_CONN_CB_DEFINE(auto_os_connections) = {
    .connected = host_connected,
    .disconnected = host_disconnected,
};

static int auto_os_init(void) {
    int rc = bt_gatt_authorization_cb_register(&authorization);
    if (rc < 0) { LOG_ERR("Could not register host OS observer (%d)", rc); }
    else { LOG_INF("Bluetooth OS observer ready"); }
    return rc;
}
SYS_INIT(auto_os_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static int host_changed(const zmk_event_t *event) {
    ARG_UNUSED(event);
    request_update();
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(auto_os, host_changed);
ZMK_SUBSCRIPTION(auto_os, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(auto_os, zmk_endpoint_changed);
