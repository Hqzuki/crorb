/* SPDX-License-Identifier: MIT
 * BLE read-pattern approach: cormoran/zmk-feature-os-detection,
 * src/os_detection_ble.c blob 71014c18274f10023b6b5878db97c2bd6b9b958f.
 * See auto_os.LICENSE for attribution. No settings, USB hooks or custom RPC.
 */
#include <stdint.h>
#include <string.h>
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

static bool needs_apple_probe(const struct host_session *s) {
    /* A host that cached our GATT data reads nothing when it reconnects, so
     * ask every host not yet known to be Apple. While its reads are still
     * coming in, wait for them to settle first. Nothing is saved: each
     * connection is judged afresh. */
    return s->os != OS_APPLE && (s->settled || !s->reads);
}

static void update_layout(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(update_work, update_layout);
static void request_update(void) { k_work_reschedule(&update_work, K_NO_WAIT); }

/* iPadOS 27 was observed reading Map + Info + PnP, identical to Android, and a
 * reconnecting Mac may read nothing at all. Asking the host resolves both:
 * its service list first, then its manufacturer name. Never read
 * notification/media values or subscribe.
 * One retained context serializes requests, including disconnect cancellation.
 */
static const struct bt_uuid_128 ancs_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x7905f431, 0xb5ce, 0x4e99, 0xa40f, 0x4b1e122d00d0));
static const struct bt_uuid_128 ams_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x89d3502b, 0x0f36, 0x433a, 0x8ef4, 0xc502ad55f8dc));
static struct {
    struct bt_conn *conn;
    struct bt_gatt_discover_params params;
    struct bt_gatt_read_params read;
    bool done;
} probe;
/* Continuity: offered by Macs as well, unlike ANCS and AMS. */
static const struct bt_uuid_128 continuity_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0xd0611e78, 0xbbb4, 0x4591, 0xa5f8, 0x487910ae4366));
/* Last step: the host's own Device Information, "Apple Inc." on a Mac. */
static const struct bt_uuid_16 manufacturer_uuid = BT_UUID_INIT_16(BT_UUID_DIS_MANUFACTURER_NAME_VAL);
static void probe_hosts(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(probe_work, probe_hosts);
static void request_probe(void) { k_work_reschedule(&probe_work, K_NO_WAIT); }

static bool probe_is_current(struct bt_conn *conn) {
    uint8_t index = bt_conn_index(conn);
    k_spinlock_key_t key = k_spin_lock(&session_lock);
    bool current = index < ARRAY_SIZE(sessions) && sessions[index].conn == conn;
    k_spin_unlock(&session_lock, key);
    return current;
}

static void probe_finish(struct bt_conn *conn, bool apple) {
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
        LOG_INF("Bluetooth OS Apple probe: conn=%u found=%u", index, apple);
        if (apple) { request_update(); }
    }
    request_probe();
}

static uint8_t manufacturer_result(struct bt_conn *conn, uint8_t err,
                                   struct bt_gatt_read_params *params, const void *data,
                                   uint16_t length) {
    ARG_UNUSED(params);
    static const char apple[] = "Apple";
    probe_finish(conn, !err && data && length >= sizeof(apple) - 1 &&
                           !memcmp(data, apple, sizeof(apple) - 1));
    return BT_GATT_ITER_STOP;
}

static uint8_t probe_result(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                            struct bt_gatt_discover_params *params) {
    ARG_UNUSED(params);
    const struct bt_gatt_service_val *service = attr ? attr->user_data : NULL;
    bool apple = service &&
        (!bt_uuid_cmp(service->uuid, &ancs_uuid.uuid) ||
         !bt_uuid_cmp(service->uuid, &ams_uuid.uuid) ||
         !bt_uuid_cmp(service->uuid, &continuity_uuid.uuid));
    if (attr && !apple) { return BT_GATT_ITER_CONTINUE; }
    if (!apple && probe_is_current(conn)) {
        probe.read = (struct bt_gatt_read_params){
            .func = manufacturer_result,
            .handle_count = 0,
            .by_uuid = {
                .start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
                .end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
                .uuid = &manufacturer_uuid.uuid,
            },
        };
        if (bt_gatt_read(conn, &probe.read) == 0) { return BT_GATT_ITER_STOP; }
    }
    probe_finish(conn, apple);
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
        bt_gatt_cancel(cancel, &probe.read);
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
        }
    }
    k_spin_unlock(&session_lock, key);
    if (probe_candidate) { request_probe(); }
    if (active) { bt_conn_unref(active); }
    for (size_t i = 0; i < ARRAY_SIZE(finalized); i++) {
        if (finalized[i]) {
            LOG_INF("Bluetooth OS evidence: conn=%u reads=0x%02x result=%d",
                    (unsigned)i, (unsigned)finalized[i], classify(finalized[i]));
        }
    }

    /* WIN until there is a settled Apple fingerprint. Never save a guess. */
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
    sessions[index] = (struct host_session){.conn = ref, .probe_at = k_uptime_get() + 1000};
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
