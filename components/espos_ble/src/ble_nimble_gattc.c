/* SPDX-FileCopyrightText: 2026 Jean-Laurent Girod
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sdkconfig.h"
#ifdef CONFIG_ESPOS_BLE_NIMBLE

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ble_proto.h"
#include "ble_types.h"
#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"

#define MAX_CHARS 16
static const char *TAG = "espos_ble_nimble";
_Static_assert(CONFIG_ESPOS_BLE_GATTC_MAX_CONN <= CONFIG_BT_NIMBLE_MAX_CONNECTIONS, "NimBLE connection limit");
_Static_assert(CONFIG_ESPOS_BLE_GATTC_MAX_CONN <= CONFIG_BTDM_CTRL_BLE_MAX_CONN, "controller connection limit");

typedef struct {
    uint8_t uuid[16];
    uint16_t value, cccd;
} characteristic_t;

/* closing: the gateway let the session go; nothing is reported for it any
 * more, and a link that comes up anyway is dropped. pending: waits for
 * another slot's connect, as NimBLE runs one at a time. */
typedef struct {
    atomic_bool used, ready, closing, pending;
    atomic_uint conn;
    ble_addr_t peer;
    bool filtered, truncated;
    uint8_t filter[16];
    uint16_t start, end;
    characteristic_t chars[MAX_CHARS];
    size_t count;
} slot_t;

static slot_t slots[CONFIG_ESPOS_BLE_GATTC_MAX_CONN];
static espos_ble_callbacks_t callbacks;

void espos_ble_nimble_gatt_init(const espos_ble_callbacks_t *cb) { callbacks = *cb; }

static int index_of(const slot_t *s) { return (int)(s - slots); }

static slot_t *lookup(int id)
{
    if (id < 0 || id >= CONFIG_ESPOS_BLE_GATTC_MAX_CONN || !atomic_load(&slots[id].used)) return NULL;
    return &slots[id];
}

static characteristic_t *by_uuid(slot_t *s, const char *uuid)
{
    uint8_t key[16];
    if (!espos_ble_uuid_parse(uuid, key, NULL)) return NULL;
    for (size_t i = 0; i < s->count; i++) {
        if (espos_ble_uuid_equal(key, s->chars[i].uuid)) return &s->chars[i];
    }
    return NULL;
}

static characteristic_t *by_handle(slot_t *s, uint16_t handle)
{
    for (size_t i = 0; i < s->count; i++) {
        if (s->chars[i].value == handle) return &s->chars[i];
    }
    return NULL;
}

static bool decode_uuid(const ble_uuid_t *uuid, uint8_t out[16])
{
    char text[BLE_UUID_STR_LEN];
    ble_uuid_to_str(uuid, text);
    return espos_ble_uuid_parse(text[0] == '0' && text[1] == 'x' ? text + 2 : text, out, NULL);
}

static void deliver(slot_t *s, uint16_t handle, struct os_mbuf *om, bool notification)
{
    characteristic_t *ch = by_handle(s, handle);
    if (!ch || !om) return;
    char uuid[ESPOS_BLE_UUID_MAX];
    uint8_t value[BLE_ATT_ATTR_MAX_LEN];
    uint16_t len;
    if (ble_hs_mbuf_to_flat(om, value, sizeof(value), &len)) return;
    espos_ble_uuid_format(ch->uuid, 128, uuid);
    if (notification && callbacks.on_gatt_notify) {
        callbacks.on_gatt_notify(index_of(s), uuid, value, len, callbacks.arg);
    } else if (!notification && callbacks.on_gatt_read) {
        callbacks.on_gatt_read(index_of(s), uuid, value, len, callbacks.arg);
    }
}

static void fail(slot_t *s, const char *why)
{
    atomic_store(&s->ready, false);
    if (!atomic_load(&s->closing) && callbacks.on_gatt_error) {
        callbacks.on_gatt_error(index_of(s), why, callbacks.arg);
    }
    if (s->conn == BLE_HS_CONN_HANDLE_NONE) {
        atomic_store(&s->used, false);
    } else {
        ble_gap_terminate(s->conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static int descriptors(uint16_t conn, const struct ble_gatt_error *err, uint16_t value,
                       const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)value;
    slot_t *s = arg;
    if (conn != s->conn) return 0;
    if (err->status == 0) {
        if (ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16) {
            /* NimBLE reports the start of the requested range in value.
             * The descriptor belongs to the preceding characteristic. */
            for (size_t i = s->count; i > 0; i--) {
                characteristic_t *ch = &s->chars[i - 1];
                if (ch->value < dsc->handle) {
                    ch->cccd = dsc->handle;
                    break;
                }
            }
        }
    } else if (err->status == BLE_HS_EDONE) {
        if (atomic_load(&s->closing)) return 0;
        atomic_store(&s->ready, true);
        if (callbacks.on_gatt_connected) callbacks.on_gatt_connected(index_of(s), callbacks.arg);
    } else {
        fail(s, "descriptor discovery failed");
    }
    return 0;
}

static int characteristics(uint16_t conn, const struct ble_gatt_error *err,
                           const struct ble_gatt_chr *chr, void *arg)
{
    slot_t *s = arg;
    if (conn != s->conn) return 0;
    if (err->status == 0) {
        if (s->truncated) return 0;
        characteristic_t *ch = &s->chars[s->count];
        if (s->count < MAX_CHARS && decode_uuid(&chr->uuid.u, ch->uuid)) {
            ch->value = chr->val_handle;
            ch->cccd = 0;
            s->count++;
        } else {
            /* Descriptors are matched to the stored characteristic before
             * them, so a CCCD past this one would land on the wrong one. */
            s->truncated = true;
            s->end = chr->def_handle - 1;
        }
    } else if (err->status != BLE_HS_EDONE || !s->count) {
        fail(s, "characteristic discovery failed");
    } else if (s->chars[0].value == s->end) {
        descriptors(conn, err, 0, NULL, s);
    } else if (ble_gattc_disc_all_dscs(conn, s->chars[0].value, s->end, descriptors, s)) {
        fail(s, "descriptor discovery failed");
    }
    return 0;
}

static int services(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *service, void *arg)
{
    slot_t *s = arg;
    if (conn != s->conn) return 0;
    if (err->status == 0) {
        uint8_t uuid[16];
        if (!s->filtered || (decode_uuid(&service->uuid.u, uuid) && espos_ble_uuid_equal(uuid, s->filter))) {
            s->start = service->start_handle;
            s->end = service->end_handle;
        }
    } else if (err->status != BLE_HS_EDONE || !s->start) {
        fail(s, "service not found");
    } else if (ble_gattc_disc_all_chrs(conn, s->start, s->end, characteristics, s)) {
        fail(s, "characteristic discovery failed");
    }
    return 0;
}

static int mtu_done(uint16_t conn, const struct ble_gatt_error *err, uint16_t mtu, void *arg)
{
    (void)err;
    (void)mtu;
    slot_t *s = arg;
    if (conn == s->conn && ble_gattc_disc_all_svcs(conn, services, s)) fail(s, "service discovery failed");
    return 0;
}

static int connection_event(struct ble_gap_event *event, void *arg);
int espos_ble_nimble_connect(const ble_addr_t *peer, ble_gap_event_fn *cb, void *arg, const atomic_bool *closing);
int espos_ble_nimble_connect_cancel(const void *owner);
void espos_ble_nimble_connect_done(const void *owner);

/* Starts the next waiting connect. Runs on the host task once a connect has
 * finished, which is when NimBLE takes the next one. */
static void start_pending(void)
{
    for (size_t i = 0; i < CONFIG_ESPOS_BLE_GATTC_MAX_CONN; i++) {
        slot_t *s = &slots[i];
        if (!atomic_exchange(&s->pending, false)) continue;
        int rc = espos_ble_nimble_connect(&s->peer, connection_event, s, &s->closing);
        if (rc == 0) return;
        /* Closed after this task took it off the queue: nobody else frees it. */
        if (rc == BLE_HS_EAPP) {
            atomic_store(&s->used, false);
            continue;
        }
        if (rc == BLE_HS_EALREADY) {
            atomic_store(&s->pending, true);
            return;
        }
        fail(s, "connect failed");
    }
}

static int connection_event(struct ble_gap_event *event, void *arg)
{
    slot_t *s = arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        /* Before fail() frees the slot: a connect started on the reused slot
         * would otherwise lose its owner to this one's end. The scan comes
         * first too, or a stop deferred by this connect would wait for the
         * next one. */
        espos_ble_nimble_connect_done(s);
        if (event->connect.status) {
            /* EAPP: cancelled, here only by a scan stop (a close is silent). */
            fail(s, event->connect.status == BLE_HS_EAPP ? "connect cancelled" : "connect failed");
        } else {
            s->conn = event->connect.conn_handle;
            if (atomic_load(&s->closing)) {
                ble_gap_terminate(s->conn, BLE_ERR_REM_USER_CONN_TERM);
            } else if (ble_gattc_exchange_mtu(s->conn, mtu_done, s)) {
                mtu_done(s->conn, NULL, 0, s);
            }
        }
        start_pending();
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        atomic_store(&s->ready, false);
        s->conn = BLE_HS_CONN_HANDLE_NONE;
        if (!atomic_load(&s->closing) && callbacks.on_gatt_disconnected) {
            int reason = event->disconnect.reason;
            if (reason >= BLE_HS_ERR_HCI_BASE && reason < BLE_HS_ERR_HCI_BASE + 256) reason -= BLE_HS_ERR_HCI_BASE;
            callbacks.on_gatt_disconnected(index_of(s), reason, callbacks.arg);
        }
        atomic_store(&s->used, false);
        break;
    case BLE_GAP_EVENT_NOTIFY_RX:
        if (s->ready) deliver(s, event->notify_rx.attr_handle, event->notify_rx.om, true);
        break;
    default: break;
    }
    return 0;
}

int espos_ble_gatt_connect(const char *mac, const char *service)
{
    unsigned octets[6];
    if (!mac || sscanf(mac, "%02x:%02x:%02x:%02x:%02x:%02x",
                       &octets[0], &octets[1], &octets[2], &octets[3], &octets[4], &octets[5]) != 6) return -1;
    uint8_t address[6];
    ble_addr_t peer;
    for (size_t i = 0; i < 6; i++) {
        address[i] = octets[i];
        peer.val[5 - i] = address[i];
    }
    peer.type = espos_ble_peer_addr_type(address);
    for (size_t i = 0; i < CONFIG_ESPOS_BLE_GATTC_MAX_CONN; i++) {
        slot_t *s = &slots[i];
        if (atomic_exchange(&s->used, true)) continue;
        s->conn = BLE_HS_CONN_HANDLE_NONE;
        s->ready = false;
        s->closing = false;
        s->pending = false;
        s->peer = peer;
        s->count = 0;
        s->truncated = false;
        s->start = s->end = 0;
        s->filtered = service && service[0] && espos_ble_uuid_parse(service, s->filter, NULL);
        /* Bluedroid queues opens; NimBLE refuses a second one while the first
         * runs. The slot then waits, and that connect's CONNECT event starts
         * it. A connect that ended before the flag was set started nothing,
         * so this tries again; a few rounds cover any interleaving. */
        for (int tries = 0; tries < 3; tries++) {
            int rc = espos_ble_nimble_connect(&peer, connection_event, s, NULL);
            if (rc == 0) return (int)i;
            if (rc != BLE_HS_EALREADY) break;
            atomic_store(&s->pending, true);
            if (ble_gap_conn_active()) return (int)i;
            if (!atomic_exchange(&s->pending, false)) return (int)i; /* started meanwhile */
        }
        atomic_store(&s->used, false);
        return -1;
    }
    return -1;
}

/* The gateway frees its session as soon as this returns, so the slot is
 * marked closing and cleans up after itself, whatever state it is in. */
esp_err_t espos_ble_gatt_disconnect(int id)
{
    slot_t *s = lookup(id);
    if (!s) return ESP_ERR_INVALID_STATE;
    atomic_store(&s->closing, true);
    atomic_store(&s->ready, false);
    if (atomic_exchange(&s->pending, false)) {
        atomic_store(&s->used, false);
        return ESP_OK;
    }
    uint16_t conn = (uint16_t)atomic_load(&s->conn);
    /* No link yet: cancel this slot's connect if it runs. One about to start
     * sees closing, and a link already up is dropped by its CONNECT event. */
    int rc = conn == BLE_HS_CONN_HANDLE_NONE ? espos_ble_nimble_connect_cancel(s)
                                             : ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    return rc == 0 || rc == BLE_HS_EALREADY || rc == BLE_HS_ENOTCONN ? ESP_OK : ESP_FAIL;
}

uint32_t espos_ble_gatt_active_count(void)
{
    uint32_t count = 0;
    for (size_t i = 0; i < CONFIG_ESPOS_BLE_GATTC_MAX_CONN; i++) {
        if (slots[i].used && slots[i].conn != BLE_HS_CONN_HANDLE_NONE) count++;
    }
    return count;
}

/* A refused subscription ends the session with an error, so the server
 * knows and can open it again, instead of a session that stays silent. */
static int cccd_done(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    slot_t *s = arg;
    if (err->status == 0 || conn != s->conn || !atomic_load(&s->used)) return 0;
    ESP_LOGW(TAG, "CCCD write failed: %d", err->status);
    fail(s, "subscribe failed");
    return 0;
}

esp_err_t espos_ble_gatt_subscribe(int id, const char *uuid)
{
    slot_t *s = lookup(id);
    if (!s || !s->ready) return ESP_ERR_INVALID_STATE;
    characteristic_t *ch = by_uuid(s, uuid);
    if (!ch || !ch->cccd) return ESP_ERR_NOT_FOUND;
    const uint8_t enable[] = { 1, 0 };
    return ble_gattc_write_flat(s->conn, ch->cccd, enable, sizeof(enable), cccd_done, s) == 0 ? ESP_OK : ESP_FAIL;
}

static int read_done(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    slot_t *s = arg;
    if (s->conn == conn && s->ready && !err->status && attr) deliver(s, attr->handle, attr->om, false);
    return 0;
}

esp_err_t espos_ble_gatt_read(int id, const char *uuid)
{
    slot_t *s = lookup(id);
    if (!s || !s->ready) return ESP_ERR_INVALID_STATE;
    characteristic_t *ch = by_uuid(s, uuid);
    if (!ch) return ESP_ERR_NOT_FOUND;
    return ble_gattc_read(s->conn, ch->value, read_done, s) == 0 ? ESP_OK : ESP_FAIL;
}

static int write_done(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    slot_t *s = arg;
    if (s->conn != conn || !s->ready || !callbacks.on_gatt_write_done) return 0;
    characteristic_t *ch = by_handle(s, attr ? attr->handle : err->att_handle);
    if (ch) {
        char uuid[ESPOS_BLE_UUID_MAX];
        espos_ble_uuid_format(ch->uuid, 128, uuid);
        callbacks.on_gatt_write_done(index_of(s), uuid, err->status == 0, callbacks.arg);
    }
    return 0;
}

esp_err_t espos_ble_gatt_write(int id, const char *uuid, const uint8_t *data, size_t len,
                               espos_ble_write_mode_t mode)
{
    slot_t *s = lookup(id);
    if (!s || !s->ready) return ESP_ERR_INVALID_STATE;
    if (len > BLE_ATT_ATTR_MAX_LEN) return ESP_ERR_INVALID_SIZE;
    characteristic_t *ch = by_uuid(s, uuid);
    if (!ch) return ESP_ERR_NOT_FOUND;
    /* NimBLE cuts a PDU to the MTU without a word. A write with response
     * goes as a long write then, as Bluedroid sends it; a write without
     * response has no such form and is refused rather than sent short. */
    uint16_t mtu = ble_att_mtu(s->conn);
    bool long_value = mtu > 3 && len > (size_t)(mtu - 3);
    if (mode == ESPOS_BLE_WRITE_NO_RESPONSE) {
        if (long_value) return ESP_ERR_INVALID_SIZE;
        return ble_gattc_write_no_rsp_flat(s->conn, ch->value, data, len) == 0 ? ESP_ERR_NOT_FINISHED : ESP_FAIL;
    }
    if (long_value) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
        if (!om) return ESP_ERR_NO_MEM;
        /* The procedure owns om from here, on failure too. */
        return ble_gattc_write_long(s->conn, ch->value, 0, om, write_done, s) == 0 ? ESP_OK : ESP_FAIL;
    }
    return ble_gattc_write_flat(s->conn, ch->value, data, len, write_done, s) == 0 ? ESP_OK : ESP_FAIL;
}
#endif
