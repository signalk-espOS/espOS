/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The slice of the NimBLE host API that ble_nimble.c and ble_nimble_gattc.c
 * use, for the linux host tests: same names and shapes, implemented by the
 * tests as recorders. Values that matter to the code under test (error codes, the
 * CCCD UUID) are NimBLE's.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define BLE_HS_EALREADY             2
#define BLE_HS_EDONE                14
#define BLE_HS_ENOTCONN             7
#define BLE_HS_EAPP                 9
#define BLE_HS_ERR_HCI_BASE         0x200
#define BLE_HS_CONN_HANDLE_NONE     0xffff
#define BLE_ERR_REM_USER_CONN_TERM  0x13
#define BLE_ATT_ATTR_MAX_LEN        512
#define BLE_GATT_DSC_CLT_CFG_UUID16 0x2902
#define BLE_UUID_STR_LEN            37

#define BLE_GAP_EVENT_CONNECT       0
#define BLE_GAP_EVENT_DISCONNECT    1
#define BLE_GAP_EVENT_DISC          7
#define BLE_GAP_EVENT_DISC_COMPLETE 8
#define BLE_GAP_EVENT_NOTIFY_RX     12

#define BLE_HS_FOREVER                     INT32_MAX
#define BLE_ERR_CMD_DISALLOWED             0x0c
#define BLE_HS_HCI_ERR(x)                  ((x) ? BLE_HS_ERR_HCI_BASE + (x) : 0)
#define BLE_HCI_ADV_RPT_EVTYPE_ADV_IND     0
#define BLE_HCI_ADV_RPT_EVTYPE_DIR_IND     1
#define BLE_HCI_ADV_RPT_EVTYPE_SCAN_IND    2
#define BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND 3
#define BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP    4

#define BLE_UUID_TYPE_16  16
#define BLE_UUID_TYPE_128 128

typedef struct {
    uint8_t type;
    uint8_t val[6];
} ble_addr_t;

typedef struct {
    uint8_t type;
} ble_uuid_t;

typedef struct {
    ble_uuid_t u;
    uint16_t value;
} ble_uuid16_t;

typedef struct {
    ble_uuid_t u;
    uint8_t value[16]; /* little-endian, as NimBLE keeps it */
} ble_uuid128_t;

typedef union {
    ble_uuid_t u;
    ble_uuid16_t u16;
    ble_uuid128_t u128;
} ble_uuid_any_t;

struct os_mbuf {
    const uint8_t *data;
    uint16_t len;
};

struct ble_gatt_error {
    uint16_t status;
    uint16_t att_handle;
};

struct ble_gatt_svc {
    uint16_t start_handle;
    uint16_t end_handle;
    ble_uuid_any_t uuid;
};

struct ble_gatt_chr {
    uint16_t def_handle;
    uint16_t val_handle;
    uint8_t properties;
    ble_uuid_any_t uuid;
};

struct ble_gatt_dsc {
    uint16_t handle;
    ble_uuid_any_t uuid;
};

struct ble_gatt_attr {
    uint16_t handle;
    uint16_t offset;
    struct os_mbuf *om;
};

struct ble_gap_disc_desc {
    uint8_t event_type;
    uint8_t length_data;
    ble_addr_t addr;
    int8_t rssi;
    const uint8_t *data;
};

struct ble_gap_disc_params {
    uint16_t itvl;
    uint16_t window;
    uint8_t filter_policy;
    uint8_t limited : 1;
    uint8_t passive : 1;
    uint8_t filter_duplicates : 1;
};

struct ble_gap_event {
    uint8_t type;
    union {
        struct ble_gap_disc_desc disc;
        struct {
            int status;
            uint16_t conn_handle;
        } connect;
        struct {
            int reason;
        } disconnect;
        struct {
            struct os_mbuf *om;
            uint16_t attr_handle;
        } notify_rx;
    };
};

struct ble_gap_conn_params;

typedef int ble_gap_event_fn(struct ble_gap_event *event, void *arg);
typedef int ble_gatt_mtu_fn(uint16_t conn_handle, const struct ble_gatt_error *error, uint16_t mtu,
                            void *arg);
typedef int ble_gatt_disc_svc_fn(uint16_t conn_handle, const struct ble_gatt_error *error,
                                 const struct ble_gatt_svc *service, void *arg);
typedef int ble_gatt_chr_fn(uint16_t conn_handle, const struct ble_gatt_error *error,
                            const struct ble_gatt_chr *chr, void *arg);
typedef int ble_gatt_dsc_fn(uint16_t conn_handle, const struct ble_gatt_error *error,
                            uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg);
typedef int ble_gatt_attr_fn(uint16_t conn_handle, const struct ble_gatt_error *error,
                             struct ble_gatt_attr *attr, void *arg);

struct ble_gap_event_listener {
    ble_gap_event_fn *fn;
    void *arg;
};

struct ble_hs_cfg {
    void (*reset_cb)(int reason);
    void (*sync_cb)(void);
};
extern struct ble_hs_cfg ble_hs_cfg;

struct ble_npl_event;
typedef void ble_npl_event_fn(struct ble_npl_event *ev);
struct ble_npl_eventq;
struct ble_npl_callout {
    ble_npl_event_fn *fn;
};

int ble_gap_event_listener_register(struct ble_gap_event_listener *listener, ble_gap_event_fn *fn, void *arg);
int ble_gap_disc(uint8_t own_addr_type, int32_t duration_ms, const struct ble_gap_disc_params *params,
                 ble_gap_event_fn *cb, void *cb_arg);
int ble_gap_disc_cancel(void);
int ble_gap_connect(uint8_t own_addr_type, const ble_addr_t *peer_addr, int32_t duration_ms,
                    const struct ble_gap_conn_params *params, ble_gap_event_fn *cb, void *cb_arg);
int ble_hs_id_infer_auto(int privacy, uint8_t *out_addr_type);
int ble_hs_id_copy_addr(uint8_t id_addr_type, uint8_t *out_id_addr, int *out_is_nrpa);
void ble_npl_callout_init(struct ble_npl_callout *co, struct ble_npl_eventq *evq, ble_npl_event_fn *fn,
                          void *arg);
int ble_npl_callout_reset(struct ble_npl_callout *co, uint32_t ticks);
void ble_npl_callout_stop(struct ble_npl_callout *co);
void ble_npl_callout_deinit(struct ble_npl_callout *co);
uint32_t ble_npl_time_ms_to_ticks32(uint32_t ms);
int ble_gap_conn_active(void);
int ble_gap_conn_cancel(void);
int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason);
int ble_gattc_exchange_mtu(uint16_t conn_handle, ble_gatt_mtu_fn *cb, void *cb_arg);
int ble_gattc_disc_all_svcs(uint16_t conn_handle, ble_gatt_disc_svc_fn *cb, void *cb_arg);
int ble_gattc_disc_all_chrs(uint16_t conn_handle, uint16_t start_handle, uint16_t end_handle,
                            ble_gatt_chr_fn *cb, void *cb_arg);
int ble_gattc_disc_all_dscs(uint16_t conn_handle, uint16_t start_handle, uint16_t end_handle,
                            ble_gatt_dsc_fn *cb, void *cb_arg);
int ble_gattc_read(uint16_t conn_handle, uint16_t attr_handle, ble_gatt_attr_fn *cb, void *cb_arg);
int ble_gattc_write_flat(uint16_t conn_handle, uint16_t attr_handle, const void *data, uint16_t data_len,
                         ble_gatt_attr_fn *cb, void *cb_arg);
int ble_gattc_write_no_rsp_flat(uint16_t conn_handle, uint16_t attr_handle, const void *data,
                                uint16_t data_len);
int ble_gattc_write_long(uint16_t conn_handle, uint16_t attr_handle, uint16_t offset, struct os_mbuf *txom,
                         ble_gatt_attr_fn *cb, void *cb_arg);
uint16_t ble_att_mtu(uint16_t conn_handle);
char *ble_uuid_to_str(const ble_uuid_t *uuid, char *dst);
uint16_t ble_uuid_u16(const ble_uuid_t *uuid);
