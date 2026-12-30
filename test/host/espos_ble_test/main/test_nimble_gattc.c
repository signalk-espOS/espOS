/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The NimBLE GATT client's slot state machine, against a recording stand-in
 * for the NimBLE host (nimble_fake/). The source is included so each test
 * starts from empty slots; the stack's callbacks are driven by hand in the
 * order NimBLE delivers them.
 */
#define CONFIG_ESPOS_BLE_NIMBLE          1
#define CONFIG_ESPOS_BLE_GATTC_MAX_CONN  2
#define CONFIG_BT_NIMBLE_MAX_CONNECTIONS 2
#define CONFIG_BTDM_CTRL_BLE_MAX_CONN    2
#include "../../../../components/espos_ble/src/ble_nimble_gattc.c"

#include <stdio.h>

#include "unity.h"

/* ---- the stack ---------------------------------------------------------- */

static struct {
    int connect_calls, connect_rc, conn_active;
    ble_addr_t connect_peer[4];
    ble_gap_event_fn *connect_cb[4];
    void *connect_arg[4];
    int connect_done_calls;
    int cancel_calls, terminate_calls;
    const void *cancel_owner, *done_owner;
    uint16_t mtu;
    int write_long_calls;
    uint16_t write_offset;
    uint8_t long_data[32];
    struct os_mbuf long_om;
    uint16_t terminated;
    ble_gatt_mtu_fn *mtu_cb;
    void *mtu_arg, *svc_arg, *chr_arg, *dsc_arg;
    ble_gatt_disc_svc_fn *svc_cb;
    ble_gatt_chr_fn *chr_cb;
    uint16_t chr_start, chr_end;
    ble_gatt_dsc_fn *dsc_cb;
    uint16_t dsc_start, dsc_end;
    int dsc_calls;
    ble_gatt_attr_fn *write_cb;
    void *write_arg;
    uint16_t write_handle;
    uint8_t write_data[8];
    uint16_t write_len;
    int write_calls, write_no_rsp_calls;
    ble_gatt_attr_fn *read_cb;
    void *read_arg;
} st;

static struct {
    int connected, disconnected, errors, notifies, reads, writes_done;
    int last_id, last_reason, done_before_error;
    bool last_ok;
    char last_error[32], last_uuid[ESPOS_BLE_UUID_MAX];
    uint8_t last_data[8];
    size_t last_len;
} cb;

uint8_t espos_ble_peer_addr_type(const uint8_t address[6])
{
    (void)address;
    return 1;
}

int espos_ble_nimble_connect(const ble_addr_t *peer, ble_gap_event_fn *fn, void *arg, const atomic_bool *closing)
{
    if (closing && atomic_load(closing)) return BLE_HS_EAPP;
    int i = st.connect_calls++;
    if (i < 4) {
        st.connect_peer[i] = *peer;
        st.connect_cb[i] = fn;
        st.connect_arg[i] = arg;
    }
    if (st.connect_rc == 0) st.conn_active = 1;
    return st.connect_rc;
}

void espos_ble_nimble_connect_done(const void *owner)
{
    st.connect_done_calls++;
    st.done_owner = owner;
}
int espos_ble_nimble_connect_cancel(const void *owner)
{
    st.cancel_calls++;
    st.cancel_owner = owner;
    return 0;
}
int ble_gap_conn_active(void) { return st.conn_active; }
uint16_t ble_att_mtu(uint16_t conn_handle)
{
    (void)conn_handle;
    return st.mtu;
}
struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len)
{
    st.long_om.data = buf;
    st.long_om.len = len;
    return &st.long_om;
}
int ble_gattc_write_long(uint16_t conn_handle, uint16_t attr_handle, uint16_t offset, struct os_mbuf *om,
                         ble_gatt_attr_fn *fn, void *arg)
{
    (void)conn_handle;
    st.write_long_calls++;
    st.write_handle = attr_handle;
    st.write_offset = offset;
    st.write_len = om->len;
    memcpy(st.long_data, om->data, om->len < sizeof(st.long_data) ? om->len : sizeof(st.long_data));
    st.write_cb = fn;
    st.write_arg = arg;
    return 0;
}
int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason)
{
    (void)hci_reason;
    st.terminate_calls++;
    st.terminated = conn_handle;
    return 0;
}
int ble_gattc_exchange_mtu(uint16_t conn_handle, ble_gatt_mtu_fn *fn, void *arg)
{
    (void)conn_handle;
    st.mtu_cb = fn;
    st.mtu_arg = arg;
    return 0;
}
int ble_gattc_disc_all_svcs(uint16_t conn_handle, ble_gatt_disc_svc_fn *fn, void *arg)
{
    (void)conn_handle;
    st.svc_cb = fn;
    st.svc_arg = arg;
    return 0;
}
int ble_gattc_disc_all_chrs(uint16_t conn_handle, uint16_t start, uint16_t end, ble_gatt_chr_fn *fn,
                            void *arg)
{
    (void)conn_handle;
    st.chr_cb = fn;
    st.chr_arg = arg;
    st.chr_start = start;
    st.chr_end = end;
    return 0;
}
int ble_gattc_disc_all_dscs(uint16_t conn_handle, uint16_t start, uint16_t end, ble_gatt_dsc_fn *fn,
                            void *arg)
{
    (void)conn_handle;
    st.dsc_cb = fn;
    st.dsc_arg = arg;
    st.dsc_start = start;
    st.dsc_end = end;
    st.dsc_calls++;
    return 0;
}
int ble_gattc_read(uint16_t conn_handle, uint16_t attr_handle, ble_gatt_attr_fn *fn, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    st.read_cb = fn;
    st.read_arg = arg;
    return 0;
}
int ble_gattc_write_flat(uint16_t conn_handle, uint16_t attr_handle, const void *data, uint16_t len,
                         ble_gatt_attr_fn *fn, void *arg)
{
    (void)conn_handle;
    st.write_calls++;
    st.write_handle = attr_handle;
    st.write_len = len;
    memcpy(st.write_data, data, len < sizeof(st.write_data) ? len : sizeof(st.write_data));
    st.write_cb = fn;
    st.write_arg = arg;
    return 0;
}
int ble_gattc_write_no_rsp_flat(uint16_t conn_handle, uint16_t attr_handle, const void *data, uint16_t len)
{
    (void)conn_handle;
    (void)data;
    (void)len;
    st.write_no_rsp_calls++;
    st.write_handle = attr_handle;
    return 0;
}
char *ble_uuid_to_str(const ble_uuid_t *uuid, char *dst)
{
    const ble_uuid_any_t *any = (const ble_uuid_any_t *)uuid;
    if (uuid->type == BLE_UUID_TYPE_16) {
        snprintf(dst, BLE_UUID_STR_LEN, "0x%04x", any->u16.value);
    } else {
        const uint8_t *v = any->u128.value;
        snprintf(dst, BLE_UUID_STR_LEN,
                 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", v[15], v[14],
                 v[13], v[12], v[11], v[10], v[9], v[8], v[7], v[6], v[5], v[4], v[3], v[2], v[1], v[0]);
    }
    return dst;
}
uint16_t ble_uuid_u16(const ble_uuid_t *uuid)
{
    return uuid->type == BLE_UUID_TYPE_16 ? ((const ble_uuid_any_t *)uuid)->u16.value : 0;
}
int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out)
{
    uint16_t n = om->len < max_len ? om->len : max_len;
    memcpy(flat, om->data, n);
    *out = n;
    return 0;
}

/* ---- the gateway -------------------------------------------------------- */

static void on_connected(int id, void *arg)
{
    (void)arg;
    cb.connected++;
    cb.last_id = id;
}
static void on_disconnected(int id, int reason, void *arg)
{
    (void)arg;
    cb.disconnected++;
    cb.last_id = id;
    cb.last_reason = reason;
}
static void on_error(int id, const char *error, void *arg)
{
    (void)arg;
    cb.done_before_error = st.connect_done_calls;
    cb.errors++;
    cb.last_id = id;
    snprintf(cb.last_error, sizeof(cb.last_error), "%s", error);
}
static void on_notify(int id, const char *uuid, const uint8_t *data, size_t len, void *arg)
{
    (void)arg;
    cb.notifies++;
    cb.last_id = id;
    snprintf(cb.last_uuid, sizeof(cb.last_uuid), "%s", uuid);
    cb.last_len = len < sizeof(cb.last_data) ? len : sizeof(cb.last_data);
    memcpy(cb.last_data, data, cb.last_len);
}
static void on_read(int id, const char *uuid, const uint8_t *data, size_t len, void *arg)
{
    on_notify(id, uuid, data, len, arg);
    cb.notifies--;
    cb.reads++;
}
static void on_write_done(int id, const char *uuid, bool ok, void *arg)
{
    (void)arg;
    cb.writes_done++;
    cb.last_id = id;
    cb.last_ok = ok;
    snprintf(cb.last_uuid, sizeof(cb.last_uuid), "%s", uuid);
}

#define BATTERY "00002a19-0000-1000-8000-00805f9b34fb"
#define CONTROL "00002a1a-0000-1000-8000-00805f9b34fb"

static void reset(void)
{
    memset(slots, 0, sizeof(slots));
    memset(&st, 0, sizeof(st));
    memset(&cb, 0, sizeof(cb));
    st.mtu = 247;
    const espos_ble_callbacks_t callbacks_in = {
        .on_gatt_connected = on_connected,
        .on_gatt_disconnected = on_disconnected,
        .on_gatt_notify = on_notify,
        .on_gatt_read = on_read,
        .on_gatt_write_done = on_write_done,
        .on_gatt_error = on_error,
    };
    espos_ble_nimble_gatt_init(&callbacks_in);
}

static const struct ble_gatt_error ok_status = { 0 };
static const struct ble_gatt_error done_status = { .status = BLE_HS_EDONE };

static void send_connect(int call, int status, uint16_t handle)
{
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_CONNECT };
    ev.connect.status = status;
    ev.connect.conn_handle = handle;
    st.conn_active = 0;
    st.connect_cb[call](&ev, st.connect_arg[call]);
}

static void send_disconnect(int call, int reason)
{
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_DISCONNECT };
    ev.disconnect.reason = reason;
    st.connect_cb[call](&ev, st.connect_arg[call]);
}

static struct ble_gatt_chr chr16(uint16_t def, uint16_t uuid)
{
    struct ble_gatt_chr c = { .def_handle = def, .val_handle = (uint16_t)(def + 1) };
    c.uuid.u16.u.type = BLE_UUID_TYPE_16;
    c.uuid.u16.value = uuid;
    return c;
}

static struct ble_gatt_dsc cccd(uint16_t handle)
{
    struct ble_gatt_dsc d = { .handle = handle };
    d.uuid.u16.u.type = BLE_UUID_TYPE_16;
    d.uuid.u16.value = BLE_GATT_DSC_CLT_CFG_UUID16;
    return d;
}

/* Connect slot `call` and walk discovery: one service 1..20 with a battery
 * level (value 3, CCCD 4) and a control point (value 6, no CCCD). */
static void open_session(int call, uint16_t handle, void *slot)
{
    send_connect(call, 0, handle);
    TEST_ASSERT_NOT_NULL(st.mtu_cb);
    TEST_ASSERT_EQUAL_PTR(slot, st.mtu_arg);
    st.mtu_cb(handle, &ok_status, 247, st.mtu_arg);
    struct ble_gatt_svc svc = { .start_handle = 1, .end_handle = 20 };
    svc.uuid.u16.u.type = BLE_UUID_TYPE_16;
    svc.uuid.u16.value = 0x180f;
    st.svc_cb(handle, &ok_status, &svc, st.svc_arg);
    st.svc_cb(handle, &done_status, NULL, st.svc_arg);
    TEST_ASSERT_EQUAL_UINT16(1, st.chr_start);
    TEST_ASSERT_EQUAL_UINT16(20, st.chr_end);
    TEST_ASSERT_EQUAL_PTR(slot, st.svc_arg);
    TEST_ASSERT_EQUAL_PTR(slot, st.chr_arg);
    struct ble_gatt_chr a = chr16(2, 0x2a19), b = chr16(5, 0x2a1a);
    st.chr_cb(handle, &ok_status, &a, st.chr_arg);
    st.chr_cb(handle, &ok_status, &b, st.chr_arg);
    st.chr_cb(handle, &done_status, NULL, st.chr_arg);
    TEST_ASSERT_EQUAL_UINT16(3, st.dsc_start);
    TEST_ASSERT_EQUAL_PTR(slot, st.dsc_arg);
    struct ble_gatt_dsc d = cccd(4);
    st.dsc_cb(handle, &ok_status, 3, &d, st.dsc_arg);
    st.dsc_cb(handle, &done_status, 0, NULL, st.dsc_arg);
}

TEST_CASE("a session connects, discovers and reports connected", "[nimble_gattc]")
{
    reset();
    int id = espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    TEST_ASSERT_EQUAL_INT(0, id);
    TEST_ASSERT_EQUAL_INT(1, st.connect_calls);
    /* NimBLE keeps addresses little-endian; the type comes from the scan. */
    TEST_ASSERT_EQUAL_HEX8(0x01, st.connect_peer[0].val[0]);
    TEST_ASSERT_EQUAL_HEX8(0xaa, st.connect_peer[0].val[5]);
    TEST_ASSERT_EQUAL_UINT8(1, st.connect_peer[0].type);
    TEST_ASSERT_EQUAL_UINT32(0, espos_ble_gatt_active_count());

    open_session(0, 7, &slots[0]);
    TEST_ASSERT_EQUAL_INT(1, cb.connected);
    TEST_ASSERT_EQUAL_INT(0, cb.last_id);
    TEST_ASSERT_EQUAL_INT(1, st.connect_done_calls);
    TEST_ASSERT_EQUAL_PTR(&slots[0], st.done_owner);
    TEST_ASSERT_EQUAL_UINT32(1, espos_ble_gatt_active_count());
    TEST_ASSERT_EQUAL_UINT16(4, slots[0].chars[0].cccd);
    TEST_ASSERT_EQUAL_UINT16(0, slots[0].chars[1].cccd);
}

TEST_CASE("subscribe writes the CCCD and a refusal ends the session", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    open_session(0, 7, &slots[0]);

    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_gatt_subscribe(0, "2a19"));
    TEST_ASSERT_EQUAL_UINT16(4, st.write_handle);
    TEST_ASSERT_EQUAL_UINT16(2, st.write_len);
    TEST_ASSERT_EQUAL_HEX8(1, st.write_data[0]);
    TEST_ASSERT_EQUAL_HEX8(0, st.write_data[1]);
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NOT_FOUND, espos_ble_gatt_subscribe(0, "2a1a"));

    struct ble_gatt_error refused = { .status = 0x103, .att_handle = 4 };
    st.write_cb(7, &refused, NULL, st.write_arg);
    TEST_ASSERT_EQUAL_INT(1, cb.errors);
    TEST_ASSERT_EQUAL_STRING("subscribe failed", cb.last_error);
    TEST_ASSERT_EQUAL_INT(1, st.terminate_calls);
    TEST_ASSERT_EQUAL_UINT16(7, st.terminated);
}

TEST_CASE("notifications, reads and both write modes reach the gateway", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    open_session(0, 7, &slots[0]);

    const uint8_t level[] = { 0x5a };
    struct os_mbuf om = { level, sizeof(level) };
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_NOTIFY_RX };
    ev.notify_rx.attr_handle = 3;
    ev.notify_rx.om = &om;
    st.connect_cb[0](&ev, st.connect_arg[0]);
    TEST_ASSERT_EQUAL_INT(1, cb.notifies);
    TEST_ASSERT_EQUAL_STRING(BATTERY, cb.last_uuid);
    TEST_ASSERT_EQUAL_HEX8(0x5a, cb.last_data[0]);

    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_gatt_read(0, "2a19"));
    struct ble_gatt_attr attr = { .handle = 3, .om = &om };
    st.read_cb(7, &ok_status, &attr, st.read_arg);
    TEST_ASSERT_EQUAL_INT(1, cb.reads);

    const uint8_t cmd[] = { 0x01, 0x02 };
    /* No completion event follows a no-response write, so the caller is told
     * not to wait for one. */
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NOT_FINISHED,
                          espos_ble_gatt_write(0, "2a1a", cmd, sizeof(cmd), ESPOS_BLE_WRITE_NO_RESPONSE));
    TEST_ASSERT_EQUAL_INT(1, st.write_no_rsp_calls);
    TEST_ASSERT_EQUAL_UINT16(6, st.write_handle);
    TEST_ASSERT_EQUAL_INT(0, cb.writes_done);

    TEST_ASSERT_EQUAL_INT(ESP_OK,
                          espos_ble_gatt_write(0, "2a1a", cmd, sizeof(cmd), ESPOS_BLE_WRITE_WITH_RESPONSE));
    struct ble_gatt_attr written = { .handle = 6 };
    st.write_cb(7, &ok_status, &written, st.write_arg);
    TEST_ASSERT_EQUAL_INT(1, cb.writes_done);
    TEST_ASSERT_TRUE(cb.last_ok);
    TEST_ASSERT_EQUAL_STRING(CONTROL, cb.last_uuid);

    TEST_ASSERT_EQUAL_INT(ESP_ERR_NOT_FOUND,
                          espos_ble_gatt_write(0, "2a1b", cmd, sizeof(cmd), ESPOS_BLE_WRITE_WITH_RESPONSE));
}

TEST_CASE("a peer disconnect is reported and frees the slot", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    open_session(0, 7, &slots[0]);
    send_disconnect(0, BLE_HS_ERR_HCI_BASE + 0x08);
    TEST_ASSERT_EQUAL_INT(1, cb.disconnected);
    TEST_ASSERT_EQUAL_INT(0x08, cb.last_reason);
    TEST_ASSERT_EQUAL_UINT32(0, espos_ble_gatt_active_count());
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_STATE, espos_ble_gatt_subscribe(0, "2a19"));
    TEST_ASSERT_EQUAL_INT(0, espos_ble_gatt_connect("AA:BB:CC:DD:EE:02", NULL));
}

TEST_CASE("a failed connect reports an error and frees the slot", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    send_connect(0, 13, BLE_HS_CONN_HANDLE_NONE);
    TEST_ASSERT_EQUAL_INT(1, cb.errors);
    TEST_ASSERT_EQUAL_STRING("connect failed", cb.last_error);
    TEST_ASSERT_FALSE(atomic_load(&slots[0].used));
    TEST_ASSERT_EQUAL_INT(1, st.connect_done_calls);
    /* The connect's owner is let go before the slot is free for reuse. */
    TEST_ASSERT_EQUAL_INT(1, cb.done_before_error);
}

TEST_CASE("a second connect waits for the first and then starts", "[nimble_gattc]")
{
    reset();
    TEST_ASSERT_EQUAL_INT(0, espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL));
    st.connect_rc = BLE_HS_EALREADY;
    TEST_ASSERT_EQUAL_INT(1, espos_ble_gatt_connect("AA:BB:CC:DD:EE:02", NULL));
    TEST_ASSERT_TRUE(atomic_load(&slots[1].pending));
    TEST_ASSERT_EQUAL_INT(-1, espos_ble_gatt_connect("AA:BB:CC:DD:EE:03", NULL)); /* both slots taken */

    st.connect_rc = 0;
    int before = st.connect_calls;
    open_session(0, 7, &slots[0]);
    TEST_ASSERT_EQUAL_INT(before + 1, st.connect_calls);
    TEST_ASSERT_EQUAL_PTR(&slots[1], st.connect_arg[before]);
    TEST_ASSERT_EQUAL_HEX8(0x02, st.connect_peer[before].val[0]);
    TEST_ASSERT_FALSE(atomic_load(&slots[1].pending));
}

TEST_CASE("a connect refused for another reason is not queued", "[nimble_gattc]")
{
    reset();
    st.connect_rc = 6; /* BLE_HS_ENOMEM */
    TEST_ASSERT_EQUAL_INT(-1, espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL));
    TEST_ASSERT_FALSE(atomic_load(&slots[0].used));
    TEST_ASSERT_EQUAL_INT(-1, espos_ble_gatt_connect("not a mac", NULL));
}

TEST_CASE("a waiting connect that is closed never starts", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    st.connect_rc = BLE_HS_EALREADY;
    TEST_ASSERT_EQUAL_INT(1, espos_ble_gatt_connect("AA:BB:CC:DD:EE:02", NULL));
    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_gatt_disconnect(1));
    TEST_ASSERT_FALSE(atomic_load(&slots[1].used));
    TEST_ASSERT_EQUAL_INT(0, st.cancel_calls);

    st.connect_rc = 0;
    int before = st.connect_calls;
    open_session(0, 7, &slots[0]);
    TEST_ASSERT_EQUAL_INT(before, st.connect_calls);
}

TEST_CASE("a close during the connect drops the link silently", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_gatt_disconnect(0));
    TEST_ASSERT_EQUAL_INT(1, st.cancel_calls);
    TEST_ASSERT_EQUAL_PTR(&slots[0], st.cancel_owner);

    /* The link was up before the cancel reached the controller. */
    send_connect(0, 0, 9);
    TEST_ASSERT_EQUAL_INT(1, st.terminate_calls);
    TEST_ASSERT_EQUAL_UINT16(9, st.terminated);
    TEST_ASSERT_NULL(st.mtu_cb);
    send_disconnect(0, BLE_HS_ERR_HCI_BASE + 0x16);
    TEST_ASSERT_EQUAL_INT(0, cb.connected + cb.disconnected + cb.errors);
    TEST_ASSERT_FALSE(atomic_load(&slots[0].used));
}

TEST_CASE("a connect cancelled by its close is not reported", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    espos_ble_gatt_disconnect(0);
    send_connect(0, BLE_HS_EAPP, BLE_HS_CONN_HANDLE_NONE);
    TEST_ASSERT_EQUAL_INT(0, cb.errors);
    TEST_ASSERT_FALSE(atomic_load(&slots[0].used));
}

TEST_CASE("a CCCD past the stored characteristics stays unassigned", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    send_connect(0, 0, 7);
    st.mtu_cb(7, &ok_status, 23, st.mtu_arg);
    struct ble_gatt_svc svc = { .start_handle = 1, .end_handle = 200 };
    svc.uuid.u16.u.type = BLE_UUID_TYPE_16;
    svc.uuid.u16.value = 0x180f;
    st.svc_cb(7, &ok_status, &svc, st.svc_arg);
    st.svc_cb(7, &done_status, NULL, st.svc_arg);
    /* One more characteristic than a slot stores, each three handles long:
     * declaration, value, CCCD. */
    for (uint16_t i = 0; i <= MAX_CHARS; i++) {
        struct ble_gatt_chr c = chr16((uint16_t)(2 + 3 * i), (uint16_t)(0x2a00 + i));
        st.chr_cb(7, &ok_status, &c, st.chr_arg);
    }
    st.chr_cb(7, &done_status, NULL, st.chr_arg);
    TEST_ASSERT_EQUAL_size_t(MAX_CHARS, slots[0].count);
    uint16_t dropped_def = (uint16_t)(2 + 3 * MAX_CHARS);
    TEST_ASSERT_EQUAL_UINT16(dropped_def - 1, st.dsc_end);
    for (uint16_t i = 0; i < MAX_CHARS; i++) {
        struct ble_gatt_dsc d = cccd((uint16_t)(4 + 3 * i));
        st.dsc_cb(7, &ok_status, 0, &d, st.dsc_arg);
    }
    st.dsc_cb(7, &done_status, 0, NULL, st.dsc_arg);
    TEST_ASSERT_EQUAL_INT(1, cb.connected);
    TEST_ASSERT_EQUAL_UINT16(4 + 3 * (MAX_CHARS - 1), slots[0].chars[MAX_CHARS - 1].cccd);
}

TEST_CASE("a service filter keeps only the named service", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", "180f");
    send_connect(0, 0, 7);
    st.mtu_cb(7, &ok_status, 23, st.mtu_arg);
    struct ble_gatt_svc a = { .start_handle = 1, .end_handle = 9 };
    a.uuid.u16.u.type = BLE_UUID_TYPE_16;
    a.uuid.u16.value = 0x180f;
    struct ble_gatt_svc b = { .start_handle = 10, .end_handle = 20 };
    b.uuid.u16.u.type = BLE_UUID_TYPE_16;
    b.uuid.u16.value = 0x180a;
    st.svc_cb(7, &ok_status, &a, st.svc_arg);
    st.svc_cb(7, &ok_status, &b, st.svc_arg);
    st.svc_cb(7, &done_status, NULL, st.svc_arg);
    TEST_ASSERT_EQUAL_UINT16(1, st.chr_start);
    TEST_ASSERT_EQUAL_UINT16(9, st.chr_end);
}

TEST_CASE("a missing service fails the session", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", "180f");
    send_connect(0, 0, 7);
    st.mtu_cb(7, &ok_status, 23, st.mtu_arg);
    st.svc_cb(7, &done_status, NULL, st.svc_arg);
    TEST_ASSERT_EQUAL_INT(1, cb.errors);
    TEST_ASSERT_EQUAL_STRING("service not found", cb.last_error);
    TEST_ASSERT_EQUAL_INT(1, st.terminate_calls);
}

TEST_CASE("a write with response past the MTU goes as a long write", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    open_session(0, 7, &slots[0]);
    st.mtu = 23;
    uint8_t data[21];
    memset(data, 0xa5, sizeof(data));

    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_gatt_write(0, "2a1a", data, 20, ESPOS_BLE_WRITE_WITH_RESPONSE));
    TEST_ASSERT_EQUAL_INT(1, st.write_calls);
    TEST_ASSERT_EQUAL_INT(0, st.write_long_calls);

    TEST_ASSERT_EQUAL_INT(ESP_OK,
                          espos_ble_gatt_write(0, "2a1a", data, sizeof(data), ESPOS_BLE_WRITE_WITH_RESPONSE));
    TEST_ASSERT_EQUAL_INT(1, st.write_calls);
    TEST_ASSERT_EQUAL_INT(1, st.write_long_calls);
    TEST_ASSERT_EQUAL_UINT16(6, st.write_handle);
    TEST_ASSERT_EQUAL_UINT16(sizeof(data), st.write_len);
    TEST_ASSERT_EQUAL_UINT16(0, st.write_offset);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(data, st.long_data, sizeof(data));
    struct ble_gatt_attr written = { .handle = 6 };
    st.write_cb(7, &ok_status, &written, st.write_arg);
    TEST_ASSERT_EQUAL_INT(1, cb.writes_done);
    TEST_ASSERT_TRUE(cb.last_ok);
}

TEST_CASE("a write without response past the MTU is refused, not cut", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    open_session(0, 7, &slots[0]);
    st.mtu = 23;
    uint8_t data[21] = { 0 };
    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_SIZE,
                          espos_ble_gatt_write(0, "2a1a", data, sizeof(data), ESPOS_BLE_WRITE_NO_RESPONSE));
    TEST_ASSERT_EQUAL_INT(0, st.write_no_rsp_calls);
    TEST_ASSERT_EQUAL_INT(ESP_ERR_NOT_FINISHED,
                          espos_ble_gatt_write(0, "2a1a", data, 20, ESPOS_BLE_WRITE_NO_RESPONSE));
}

TEST_CASE("a connect cancelled for a scan stop is reported", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    send_connect(0, BLE_HS_EAPP, BLE_HS_CONN_HANDLE_NONE);
    TEST_ASSERT_EQUAL_INT(1, cb.errors);
    TEST_ASSERT_EQUAL_STRING("connect cancelled", cb.last_error);
    TEST_ASSERT_FALSE(atomic_load(&slots[0].used));
}

TEST_CASE("a queued slot closed before its start is freed, not started", "[nimble_gattc]")
{
    reset();
    espos_ble_gatt_connect("AA:BB:CC:DD:EE:01", NULL);
    st.connect_rc = BLE_HS_EALREADY;
    TEST_ASSERT_EQUAL_INT(1, espos_ble_gatt_connect("AA:BB:CC:DD:EE:02", NULL));
    /* The close has marked the slot but not yet taken it off the queue. */
    atomic_store(&slots[1].closing, true);

    st.connect_rc = 0;
    int before = st.connect_calls;
    open_session(0, 7, &slots[0]);
    TEST_ASSERT_EQUAL_INT(before, st.connect_calls);
    TEST_ASSERT_FALSE(atomic_load(&slots[1].used));
    TEST_ASSERT_EQUAL_INT(0, cb.errors);
}
