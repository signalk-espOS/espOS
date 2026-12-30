/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The NimBLE scanner's state machine (scan, connect, stop) and its scan
 * response pairing, against a recording stand-in for the NimBLE host
 * (nimble_fake/). The source is included, with the names it shares with the
 * GATT client's test renamed, and the stack's events are driven by hand.
 */
#define CONFIG_ESPOS_BLE_NIMBLE         1
#define espos_ble_peer_addr_type        scan_test_peer_addr_type
#define espos_ble_nimble_connect        scan_test_connect
#define espos_ble_nimble_connect_cancel scan_test_connect_cancel
#define espos_ble_nimble_connect_done   scan_test_connect_done
#define espos_ble_nimble_gatt_init      scan_test_gatt_init
#define ble_gap_conn_active             scan_test_conn_active
#include "../../../../components/espos_ble/src/ble_nimble.c"

#include "unity.h"

/* ---- the stack ---------------------------------------------------------- */

struct ble_hs_cfg ble_hs_cfg;

static struct {
    int64_t now_us;
    int disc_calls, disc_cancel_calls, connect_calls, conn_cancel_calls;
    int conn_active;
    struct ble_gap_disc_params disc_params;
    ble_gap_event_fn *disc_cb;
    ble_gap_event_fn *listener_fn;
    ble_gap_event_fn *connect_cb;
    void *connect_arg;
    bool timer_armed;
    uint32_t timer_ticks;
} st;

static struct {
    int count;
    espos_ble_adv_t adv[8];
} seen;

int64_t esp_timer_get_time(void) { return st.now_us; }
esp_bt_controller_status_t esp_bt_controller_get_status(void) { return ESP_BT_CONTROLLER_STATUS_IDLE; }
esp_err_t esp_bt_controller_mem_release(esp_bt_mode_t mode)
{
    (void)mode;
    return ESP_OK;
}
esp_err_t esp_bt_controller_init(esp_bt_controller_config_t *cfg)
{
    (void)cfg;
    return ESP_OK;
}
esp_err_t esp_bt_controller_enable(esp_bt_mode_t mode)
{
    (void)mode;
    return ESP_OK;
}
esp_err_t esp_bt_controller_deinit(void) { return ESP_OK; }
esp_err_t nimble_port_init(void) { return ESP_OK; }
esp_err_t esp_nimble_init(void) { return ESP_OK; }
esp_err_t nimble_port_deinit(void) { return ESP_OK; }
int nimble_port_stop(void) { return 0; }
void nimble_port_run(void) {}
struct ble_npl_eventq *nimble_port_get_dflt_eventq(void) { return NULL; }
/* The host syncs at once, as it does once the controller answers. */
void nimble_port_freertos_init(TaskFunction_t_nimble *fn)
{
    (void)fn;
    ble_hs_cfg.sync_cb();
}
void nimble_port_freertos_deinit(void) {}
int ble_gap_event_listener_register(struct ble_gap_event_listener *listener, ble_gap_event_fn *fn, void *arg)
{
    (void)listener;
    (void)arg;
    st.listener_fn = fn;
    return 0;
}
int ble_gap_disc(uint8_t own, int32_t duration, const struct ble_gap_disc_params *params, ble_gap_event_fn *cb,
                 void *arg)
{
    (void)own;
    (void)duration;
    (void)arg;
    st.disc_calls++;
    st.disc_params = *params;
    st.disc_cb = cb;
    return 0;
}
int ble_gap_disc_cancel(void)
{
    st.disc_cancel_calls++;
    return 0;
}
int ble_gap_connect(uint8_t own, const ble_addr_t *peer, int32_t duration, const struct ble_gap_conn_params *params,
                    ble_gap_event_fn *cb, void *arg)
{
    (void)own;
    (void)peer;
    (void)duration;
    (void)params;
    if (st.conn_active) return BLE_HS_EALREADY;
    st.connect_calls++;
    st.conn_active = 1;
    st.connect_cb = cb;
    st.connect_arg = arg;
    return 0;
}
int ble_gap_conn_cancel(void)
{
    if (!st.conn_active) return BLE_HS_EALREADY;
    st.conn_cancel_calls++;
    return 0;
}
int scan_test_conn_active(void) { return st.conn_active; }
int ble_hs_id_infer_auto(int privacy, uint8_t *out)
{
    (void)privacy;
    *out = 0;
    return 0;
}
int ble_hs_id_copy_addr(uint8_t type, uint8_t *out, int *nrpa)
{
    (void)type;
    (void)nrpa;
    const uint8_t own[6] = { 6, 5, 4, 3, 2, 1 };
    memcpy(out, own, sizeof(own));
    return 0;
}
void ble_npl_callout_init(struct ble_npl_callout *co, struct ble_npl_eventq *q, ble_npl_event_fn *fn, void *arg)
{
    (void)q;
    (void)arg;
    co->fn = fn;
}
int ble_npl_callout_reset(struct ble_npl_callout *co, uint32_t ticks)
{
    (void)co;
    st.timer_armed = true;
    st.timer_ticks = ticks;
    return 0;
}
void ble_npl_callout_stop(struct ble_npl_callout *co)
{
    (void)co;
    st.timer_armed = false;
}
void ble_npl_callout_deinit(struct ble_npl_callout *co) { (void)co; }
uint32_t ble_npl_time_ms_to_ticks32(uint32_t ms) { return ms; }
void scan_test_gatt_init(const espos_ble_callbacks_t *cb) { (void)cb; }

/* ---- the gateway -------------------------------------------------------- */

static void on_adv(const espos_ble_adv_t *adv, void *arg)
{
    (void)arg;
    if (seen.count < 8) seen.adv[seen.count] = *adv;
    seen.count++;
}

static void reset(void)
{
    if (atomic_load(&initialised)) espos_ble_backend_deinit();
    memset(&st, 0, sizeof(st));
    memset(&seen, 0, sizeof(seen));
    connect_owner = NULL;
    scan_gen = 0;
    const espos_ble_callbacks_t cbs = { .on_advertisement = on_adv };
    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_backend_init(&cbs));
    TEST_ASSERT_TRUE(atomic_load(&synced));
}

static void report(uint8_t type, uint8_t last_octet, const uint8_t *data, uint8_t len)
{
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_DISC };
    ev.disc.event_type = type;
    ev.disc.addr.val[0] = last_octet; /* NimBLE keeps addresses little-endian */
    ev.disc.rssi = -60;
    ev.disc.data = data;
    ev.disc.length_data = len;
    st.listener_fn(&ev, NULL);
}

static void connect_ended(int status)
{
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_CONNECT };
    ev.connect.status = status;
    ev.connect.conn_handle = BLE_HS_CONN_HANDLE_NONE;
    st.conn_active = 0;
    st.connect_cb(&ev, st.connect_arg);
}

static int on_connect_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type == BLE_GAP_EVENT_CONNECT) espos_ble_nimble_connect_done(arg);
    return 0;
}

static const ble_addr_t peer = { .type = 0, .val = { 1, 2, 3, 4, 5, 6 } };

TEST_CASE("a scan starts with the asked parameters and stops", "[nimble_scan]")
{
    reset();
    TEST_ASSERT_EQUAL_STRING("01:02:03:04:05:06", espos_ble_mac());
    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_scan_start(false, false, 100, 200));
    TEST_ASSERT_EQUAL_INT(1, st.disc_calls);
    TEST_ASSERT_TRUE(st.disc_params.passive);
    TEST_ASSERT_EQUAL_UINT16(160, st.disc_params.itvl);
    TEST_ASSERT_EQUAL_UINT16(160, st.disc_params.window); /* no longer than the interval */
    TEST_ASSERT_TRUE(espos_ble_is_scanning());

    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_scan_stop());
    TEST_ASSERT_EQUAL_INT(1, st.disc_cancel_calls);
    TEST_ASSERT_FALSE(espos_ble_is_scanning());
    const uint8_t data[] = { 2, 1, 6 };
    report(BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND, 1, data, sizeof(data));
    TEST_ASSERT_EQUAL_INT(0, seen.count);
}

TEST_CASE("a scan stop during a connect cancels it and the scan ends", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(false, false, 100, 50);
    int owner;
    TEST_ASSERT_EQUAL_INT(0, espos_ble_nimble_connect(&peer, on_connect_event, &owner, NULL));

    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_scan_stop());
    /* A disable now would wipe the connect's state in the host. */
    TEST_ASSERT_EQUAL_INT(0, st.disc_cancel_calls);
    TEST_ASSERT_EQUAL_INT(1, st.conn_cancel_calls);
    const uint8_t data[] = { 2, 1, 6 };
    report(BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND, 1, data, sizeof(data));
    TEST_ASSERT_EQUAL_INT(0, seen.count);

    connect_ended(BLE_HS_EAPP);
    TEST_ASSERT_EQUAL_INT(1, st.disc_cancel_calls);
    TEST_ASSERT_FALSE(espos_ble_is_scanning());
    TEST_ASSERT_EQUAL_INT(1, st.disc_calls); /* not started again */
}

TEST_CASE("a second scan stop sends no second cancel", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(false, false, 100, 50);
    int owner;
    espos_ble_nimble_connect(&peer, on_connect_event, &owner, NULL);
    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_scan_stop());
    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_scan_stop());
    TEST_ASSERT_EQUAL_INT(1, st.conn_cancel_calls);
}

TEST_CASE("a connect started as a cancelled one ends keeps its owner", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(false, false, 100, 50);
    int a, b;
    espos_ble_nimble_connect(&peer, on_connect_event, &a, NULL);
    espos_ble_scan_stop();
    /* a's end reaches its slot, which frees it; the gateway opens b at
     * once, before a's end reaches the scanner. */
    ble_gap_event_fn *a_cb = st.connect_cb;
    st.conn_active = 0;
    TEST_ASSERT_EQUAL_INT(0, espos_ble_nimble_connect(&peer, on_connect_event, &b, NULL));
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_CONNECT };
    ev.connect.status = BLE_HS_EAPP;
    a_cb(&ev, &a);
    /* b holds the scan on with no scan wanted, so it is cancelled too. */
    TEST_ASSERT_EQUAL_INT(2, st.conn_cancel_calls);
    TEST_ASSERT_EQUAL_INT(0, st.disc_cancel_calls);
    TEST_ASSERT_EQUAL_INT(0, espos_ble_nimble_connect_cancel(&b));
    TEST_ASSERT_EQUAL_INT(3, st.conn_cancel_calls);
    connect_ended(BLE_HS_EAPP);
    TEST_ASSERT_EQUAL_INT(1, st.disc_cancel_calls);
    TEST_ASSERT_FALSE(espos_ble_is_scanning());
}

TEST_CASE("a connect for a closing slot does not start", "[nimble_scan]")
{
    reset();
    int a;
    atomic_bool closing = true;
    TEST_ASSERT_EQUAL_INT(BLE_HS_EAPP, espos_ble_nimble_connect(&peer, on_connect_event, &a, &closing));
    TEST_ASSERT_EQUAL_INT(0, st.connect_calls);
}

TEST_CASE("a connect's end starts the scan again", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(true, false, 100, 50);
    int owner;
    espos_ble_nimble_connect(&peer, on_connect_event, &owner, NULL);
    connect_ended(0);
    TEST_ASSERT_EQUAL_INT(1, st.disc_cancel_calls);
    TEST_ASSERT_EQUAL_INT(2, st.disc_calls);
    TEST_ASSERT_FALSE(st.disc_params.passive);
    TEST_ASSERT_TRUE(espos_ble_is_scanning());
}

TEST_CASE("a scan asked for during a connect starts when it ends", "[nimble_scan]")
{
    reset();
    int owner;
    espos_ble_nimble_connect(&peer, on_connect_event, &owner, NULL);
    TEST_ASSERT_EQUAL_INT(ESP_OK, espos_ble_scan_start(false, false, 100, 50));
    TEST_ASSERT_EQUAL_INT(0, st.disc_calls);
    connect_ended(0);
    TEST_ASSERT_EQUAL_INT(1, st.disc_calls);
    TEST_ASSERT_TRUE(espos_ble_is_scanning());
}

TEST_CASE("a connect is cancelled only for the slot that started it", "[nimble_scan]")
{
    reset();
    int a, b;
    TEST_ASSERT_EQUAL_INT(0, espos_ble_nimble_connect(&peer, on_connect_event, &a, NULL));
    TEST_ASSERT_EQUAL_INT(BLE_HS_EALREADY, espos_ble_nimble_connect(&peer, on_connect_event, &b, NULL));
    TEST_ASSERT_EQUAL_INT(BLE_HS_EALREADY, espos_ble_nimble_connect_cancel(&b));
    TEST_ASSERT_EQUAL_INT(0, st.conn_cancel_calls);
    TEST_ASSERT_EQUAL_INT(0, espos_ble_nimble_connect_cancel(&a));
    TEST_ASSERT_EQUAL_INT(1, st.conn_cancel_calls);
    connect_ended(BLE_HS_EAPP);
    TEST_ASSERT_EQUAL_INT(BLE_HS_EALREADY, espos_ble_nimble_connect_cancel(&a));
    TEST_ASSERT_EQUAL_INT(1, st.conn_cancel_calls);
}

TEST_CASE("a host reset ends the scan and the sync starts it again", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(false, false, 100, 50);
    ble_hs_cfg.reset_cb(19);
    TEST_ASSERT_FALSE(espos_ble_is_scanning());
    ble_hs_cfg.sync_cb();
    TEST_ASSERT_EQUAL_INT(2, st.disc_calls);
    TEST_ASSERT_TRUE(espos_ble_is_scanning());
}

static const uint8_t adv_a[] = { 2, 1, 6 }, rsp_a[] = { 3, 9, 'A', 'a' };
static const uint8_t adv_b[] = { 2, 1, 5 }, rsp_b[] = { 3, 9, 'B', 'b' };

TEST_CASE("an active scan forwards an advertisement with its scan response", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(true, false, 100, 50);
    report(BLE_HCI_ADV_RPT_EVTYPE_ADV_IND, 0xa1, adv_a, sizeof(adv_a));
    TEST_ASSERT_EQUAL_INT(0, seen.count);
    TEST_ASSERT_TRUE(st.timer_armed);
    report(BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP, 0xa1, rsp_a, sizeof(rsp_a));
    TEST_ASSERT_EQUAL_INT(1, seen.count);
    TEST_ASSERT_EQUAL_UINT8(sizeof(adv_a) + sizeof(rsp_a), seen.adv[0].adv_data_len);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(rsp_a, seen.adv[0].adv_data + sizeof(adv_a), sizeof(rsp_a));
    TEST_ASSERT_EQUAL_HEX8(0xa1, seen.adv[0].address[5]);
    TEST_ASSERT_FALSE(st.timer_armed);
}

TEST_CASE("another advertiser in between does not split a scan response", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(true, false, 100, 50);
    report(BLE_HCI_ADV_RPT_EVTYPE_ADV_IND, 0xa1, adv_a, sizeof(adv_a));
    report(BLE_HCI_ADV_RPT_EVTYPE_ADV_IND, 0xb2, adv_b, sizeof(adv_b));
    report(BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND, 0xc3, adv_b, sizeof(adv_b));
    TEST_ASSERT_EQUAL_INT(1, seen.count); /* the non-scannable one, at once */
    report(BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP, 0xa1, rsp_a, sizeof(rsp_a));
    report(BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP, 0xb2, rsp_b, sizeof(rsp_b));
    TEST_ASSERT_EQUAL_INT(3, seen.count);
    TEST_ASSERT_EQUAL_HEX8(0xa1, seen.adv[1].address[5]);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(rsp_a, seen.adv[1].adv_data + sizeof(adv_a), sizeof(rsp_a));
    TEST_ASSERT_EQUAL_HEX8(0xb2, seen.adv[2].address[5]);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(rsp_b, seen.adv[2].adv_data + sizeof(adv_b), sizeof(rsp_b));
}

TEST_CASE("an advertisement without a response goes alone when due", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(true, false, 100, 50);
    report(BLE_HCI_ADV_RPT_EVTYPE_ADV_IND, 0xa1, adv_a, sizeof(adv_a));
    st.now_us = 60 * 1000;
    report(BLE_HCI_ADV_RPT_EVTYPE_SCAN_IND, 0xb2, adv_b, sizeof(adv_b));
    /* The older one's turn, a tick late rather than early. */
    TEST_ASSERT_EQUAL_UINT32(HELD_MAX_MS - 60 + 1, st.timer_ticks);

    st.now_us = HELD_MAX_MS * 1000;
    held_timer.fn(NULL);
    TEST_ASSERT_EQUAL_INT(1, seen.count);
    TEST_ASSERT_EQUAL_HEX8(0xa1, seen.adv[0].address[5]);
    TEST_ASSERT_EQUAL_UINT8(sizeof(adv_a), seen.adv[0].adv_data_len);
    TEST_ASSERT_TRUE(st.timer_armed);
    TEST_ASSERT_EQUAL_UINT32(60 + 1, st.timer_ticks);

    st.now_us = (60 + HELD_MAX_MS) * 1000;
    held_timer.fn(NULL);
    TEST_ASSERT_EQUAL_INT(2, seen.count);
    TEST_ASSERT_FALSE(st.timer_armed);
}

TEST_CASE("with every slot taken the oldest advertisement goes alone", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(true, false, 100, 50);
    for (uint8_t i = 0; i <= HELD_SLOTS; i++) {
        st.now_us = i * 1000;
        report(BLE_HCI_ADV_RPT_EVTYPE_ADV_IND, (uint8_t)(0xa0 + i), adv_a, sizeof(adv_a));
    }
    TEST_ASSERT_EQUAL_INT(1, seen.count);
    TEST_ASSERT_EQUAL_HEX8(0xa0, seen.adv[0].address[5]);
    /* The same advertiser again: the earlier report had no response. */
    report(BLE_HCI_ADV_RPT_EVTYPE_ADV_IND, 0xa2, adv_b, sizeof(adv_b));
    TEST_ASSERT_EQUAL_INT(2, seen.count);
    TEST_ASSERT_EQUAL_HEX8(0xa2, seen.adv[1].address[5]);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(adv_a, seen.adv[1].adv_data, sizeof(adv_a));
}

TEST_CASE("the end of the discovery forwards what waits", "[nimble_scan]")
{
    reset();
    espos_ble_scan_start(true, false, 100, 50);
    report(BLE_HCI_ADV_RPT_EVTYPE_ADV_IND, 0xa1, adv_a, sizeof(adv_a));
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_DISC_COMPLETE };
    st.disc_cb(&ev, NULL);
    TEST_ASSERT_EQUAL_INT(1, seen.count);
    TEST_ASSERT_FALSE(espos_ble_is_scanning());
    TEST_ASSERT_FALSE(st.timer_armed);
}
