/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Wire-format helpers for signalk-server's BLE provider API. Pure C with no
 * BLE, network or FreeRTOS dependency, so it runs under Unity on the linux
 * host target - which is where the fiddly parts (hex case, defaulting,
 * buffer accounting) are actually verified.
 *
 * The formats are a contract with signalk-server
 * (packages/server-api/src/typebox/ble-schemas.ts). Two asymmetries are
 * deliberate and load-bearing:
 *   - advertisement `adv_data` is UPPERCASE hex, GATT `data` is lowercase;
 *   - an absent `with_response` means write-WITH-response.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ble_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Uppercase colon-separated MAC, including the terminating NUL. */
void espos_ble_format_mac(const uint8_t address[6], char out[ESPOS_BLE_ADDR_LEN]);

/* Hex helpers. Both NUL-terminate and need 2*len+1 bytes of output. */
void espos_ble_hex_encode_upper(const uint8_t *data, size_t len, char *out);
void espos_ble_hex_encode_lower(const uint8_t *data, size_t len, char *out);
/* Decode `hex` into out (max out_max bytes). Returns bytes written, or -1 on
 * a non-hex digit or odd length. */
int espos_ble_hex_decode(const char *hex, uint8_t *out, size_t out_max);

/* Snapshot the variable fields once so sizing and streaming agree even
 * across a second boundary or a change in free heap. */
typedef struct {
    const char *gateway_mac;
    const char *hostname;
    uint32_t uptime_s, free_heap;
    const espos_ble_adv_t *ads;
    size_t n;
} espos_ble_adv_batch_t;

/* The body of POST /signalk/v2/api/ble/gateway/advertisements, written
 * straight into one buffer instead of through a cJSON tree:
 *
 *   {"gateway_id":"<mac>","mac":"<mac>","hostname":"..","uptime":<s>,
 *    "free_heap":<bytes>,
 *    "devices":[{"mac":"..","rssi":-70,"name":"..","adv_data":"<HEX>"},..]}
 *
 * "hostname" only when `hostname` is neither NULL nor empty, so the server
 * has a name to show; "gateway_id" stays the MAC because the server keys the
 * gateway and its GATT claims on it, and a rename must not make a new
 * gateway. "name" only when one was advertised, "adv_data" (UPPERCASE) only when there
 * is a payload. The bytes are those cJSON_PrintUnformatted() makes of the
 * same fields, escaping included: a name is raw advertisement bytes and may
 * hold quotes or control characters. The tree cost about 13 small
 * allocations (500 bytes) per advertisement plus a growing print buffer.
 * The gateway uses the same encoder to count the bytes and stream them.
 *
 * Works like snprintf: returns the length of the whole document without the
 * NUL, writes at most `cap` bytes and NUL-terminates when cap > 0. Size the
 * buffer with out NULL and cap 0, then write. */
size_t espos_ble_adv_body(char *out, size_t cap, const espos_ble_adv_batch_t *batch);

/* Emit the batch in bounded pieces, stopping at the first write error. */
esp_err_t espos_ble_adv_stream(esp_err_t (*write)(const char *, size_t, void *), void *write_arg, void *arg);

/* Reassembly of chained BLE 5 extended advertisements.
 *
 * The controller splits a payload longer than one HCI report (up to 1650
 * bytes) into INCOMPLETE reports ending in a COMPLETE one. Chains are keyed
 * by advertiser address and SID, a few at a time, because a controller
 * following several AUX chains may interleave their reports. A pending chain
 * older than ESPOS_BLE_REASM_MAX_AGE_MS is abandoned, so the remains of an
 * event whose tail was lost are never glued to the next event's report. A
 * payload is handed out whole or not at all, and only when its AD structures
 * parse -- one cut short would end mid structure and the server would read
 * the stub as data. Everything not handed out (too long, TRUNCATED by the
 * controller, evicted, aged out, malformed) counts in `dropped`, and the
 * remaining reports of a chain given up early (evicted or overdue) are
 * discarded with it, through its next terminal report -- at the cost of one
 * advertisement when that was in fact a new event. With more abandoned
 * chains than the skip list holds, no time limit can tell a late tail from a
 * new advertisement, so the reassembler asks for a scan restart (`restart`)
 * and forwards nothing untracked until the caller has restarted the scan and
 * called espos_ble_reasm_reset(). Pure logic so the host suite can drive it;
 * the BTC task is the only caller on the device. */
typedef enum {
    ESPOS_BLE_EXT_DATA_COMPLETE = 0,   /* HCI Data_Status values */
    ESPOS_BLE_EXT_DATA_INCOMPLETE = 1,
    ESPOS_BLE_EXT_DATA_TRUNCATED = 2,
} espos_ble_ext_data_status_t;

#define ESPOS_BLE_REASM_SLOTS      4
#define ESPOS_BLE_REASM_MAX_AGE_MS 100 /* an AUX chain spans a few ms */

typedef struct {
    bool active;
    bool overflow;
    uint8_t addr[6];
    uint8_t sid;
    uint16_t len;
    uint32_t started_ms;
    uint8_t data[ESPOS_BLE_ADV_DATA_MAX];
} espos_ble_reasm_slot_t;

/* A chain given up before its last report: the rest of it is discarded
 * rather than taken for a new advertisement. */
typedef struct {
    bool active;
    uint8_t addr[6];
    uint8_t sid;
} espos_ble_reasm_skip_t;

typedef struct {
    espos_ble_reasm_slot_t slot[ESPOS_BLE_REASM_SLOTS];
    espos_ble_reasm_skip_t skip[ESPOS_BLE_REASM_SLOTS];
    /* Set when a chain had to be given up with the skip list full: any report
     * outside the chains being followed could be its untracked rest, so none
     * is forwarded or starts a chain until the scan is restarted -- the one
     * boundary no report of an earlier chain crosses -- and reset clears it.
     * Also what heals skip records of advertisers that never came back. */
    bool restart;
    uint32_t dropped;
} espos_ble_reasm_t;

/* Whether data[0..len) is a well-formed sequence of AD structures (a zero
 * length byte ends it, as padding). */
bool espos_ble_ad_valid(const uint8_t *data, uint16_t len);

/* Feeds one report received at now_ms. Returns true when a whole payload is
 * ready: *out points at it (into `data` or into r) and stays valid until the
 * next call. */
bool espos_ble_reasm_feed(espos_ble_reasm_t *r, uint32_t now_ms, const uint8_t addr[6],
                          uint8_t sid, int status, const uint8_t *data, uint16_t len,
                          const uint8_t **out, uint16_t *out_len);
/* Forget pending chains without counting them (the scan stopped). */
void espos_ble_reasm_reset(espos_ble_reasm_t *r);

/* Address types seen in scan reports.
 *
 * A GATT connect has to name the peer's address type. The controller treats a
 * random static address and a public one with the same six bytes as two
 * devices, and Bluedroid hands the type it is given to the LE Create
 * Connection unchanged. The scan reports carry the type; this table keeps it
 * for the addresses that are not public. An address it does not hold is
 * public, so public advertisers never take a slot and cannot push a
 * random-address sensor out; when the table is full, the address seen least
 * recently goes. Not thread-safe: the caller locks. */
#define ESPOS_BLE_ADDR_TYPE_PUBLIC 0 /* HCI address types; 1 is random */
#define ESPOS_BLE_ADDR_TYPES_MAX   32

typedef struct {
    struct {
        uint8_t addr[6];
        uint8_t type; /* never ESPOS_BLE_ADDR_TYPE_PUBLIC */
        bool used;
        uint32_t seen; /* `tick` when last noted */
    } slot[ESPOS_BLE_ADDR_TYPES_MAX];
    uint32_t tick;
} espos_ble_addr_types_t;

/* Record the type one report carried for addr. A public type forgets addr. */
void espos_ble_addr_types_note(espos_ble_addr_types_t *t, const uint8_t addr[6], uint8_t type);
/* The type last noted for addr, or ESPOS_BLE_ADDR_TYPE_PUBLIC. */
uint8_t espos_ble_addr_types_get(const espos_ble_addr_types_t *t, const uint8_t addr[6]);

/* Ring buffer of pending advertisements.
 *
 * Fixed capacity with drop-oldest: a server that is slow, unreachable or
 * simply absent must never grow this without bound. Drops are counted, so
 * "we lost data" is visible rather than silent. */
typedef struct {
    espos_ble_adv_t *slots;
    size_t cap;
    size_t head;    /* next write */
    size_t count;   /* live entries */
    uint32_t dropped;
} espos_ble_advq_t;

void espos_ble_advq_init(espos_ble_advq_t *q, espos_ble_adv_t *storage, size_t cap);
/* Append, evicting the oldest when full. Returns true if something was
 * dropped to make room. */
bool espos_ble_advq_push(espos_ble_advq_t *q, const espos_ble_adv_t *adv);
/* Copy up to max entries oldest-first into out and remove them. */
size_t espos_ble_advq_drain(espos_ble_advq_t *q, espos_ble_adv_t *out, size_t max);
static inline size_t espos_ble_advq_count(const espos_ble_advq_t *q) { return q->count; }

/* GATT frames waiting for the control WebSocket.
 *
 * The Bluetooth stack task serialises a frame and pushes it here instead of
 * sending it: a send can wait on a busy socket, and a notification that
 * missed its 100 ms send window used to be gone. The gateway task pops the
 * oldest frame, sends it and, when the send fails, puts it back at the head
 * so it goes out first once the socket works. One FIFO for every frame type
 * keeps notifications, read results and session events in the order they
 * happened.
 *
 * Frames are heap strings owned by the queue while queued. Fixed capacity
 * with drop-oldest, and every frame the queue frees unsent is counted. */
typedef struct {
    char **slots;
    size_t cap;
    size_t head;  /* oldest entry */
    size_t count; /* live entries */
    uint32_t dropped;
} espos_ble_frameq_t;

void espos_ble_frameq_init(espos_ble_frameq_t *q, char **storage, size_t cap);
/* Append, taking ownership of `frame`. When full, the oldest frame is freed
 * and counted. Returns true if a frame was dropped. A NULL frame is ignored. */
bool espos_ble_frameq_push(espos_ble_frameq_t *q, char *frame);
/* Remove and return the oldest frame, or NULL when empty; the caller owns it. */
char *espos_ble_frameq_pop(espos_ble_frameq_t *q);
/* Put a frame that could not be sent back at the head, taking ownership.
 * When the queue filled up meanwhile, that frame is the oldest, so it is the
 * one freed and counted; returns false then. */
bool espos_ble_frameq_unshift(espos_ble_frameq_t *q, char *frame);
/* Free every queued frame without counting it as dropped. */
void espos_ble_frameq_clear(espos_ble_frameq_t *q);
static inline size_t espos_ble_frameq_count(const espos_ble_frameq_t *q) { return q->count; }

/* When the gateway POSTs.
 *
 * A full batch goes out as soon as it is waiting and a partial one after at
 * most the interval. One POST per interval would cap the rate at one batch
 * per ble.post_int_ms (40 per 2 s, 20 a second), fewer than thirty-odd
 * devices in range send. After a failed POST only the interval counts, so a
 * struggling server is not retried on every pass of the gateway task. */
typedef struct {
    int64_t next_us; /* the interval's next deadline */
    bool held;       /* the last POST failed */
} espos_ble_post_sched_t;

/* True when a POST is due at now_us with `pending` advertisements buffered.
 * A batch is full at batch_max, or at `capacity` when the ring holds fewer
 * than that: a ring of 10 never reaches 40. A zeroed schedule is due at
 * once. */
bool espos_ble_post_due(const espos_ble_post_sched_t *s, int64_t now_us, size_t pending, size_t batch_max,
                        size_t capacity);
/* Records a POST that finished at now_us: the next interval deadline is
 * interval_ms on, and a failure holds full batches back until then. The time
 * is the end of the POST, not its start, so a POST that ran longer than the
 * interval still leaves a full interval before the retry. */
void espos_ble_post_done(espos_ble_post_sched_t *s, int64_t now_us, bool ok, uint32_t interval_ms);

/* Parsed `gatt_subscribe` sub-descriptors. */
#define ESPOS_BLE_UUID_MAX       40
#define ESPOS_BLE_WRITE_DATA_MAX 64

typedef struct {
    char char_uuid[ESPOS_BLE_UUID_MAX];
    uint8_t data[ESPOS_BLE_WRITE_DATA_MAX];
    size_t data_len;
    espos_ble_write_mode_t mode;
} espos_ble_init_write_t;

typedef struct {
    char char_uuid[ESPOS_BLE_UUID_MAX];
    uint32_t interval_ms;
    /* Optional command written before each read; empty when unused. */
    uint8_t write_before_read[ESPOS_BLE_WRITE_DATA_MAX];
    size_t write_before_read_len;
} espos_ble_poll_t;

typedef struct {
    char char_uuid[ESPOS_BLE_UUID_MAX];
    uint8_t data[ESPOS_BLE_WRITE_DATA_MAX];
    size_t data_len;
    uint32_t interval_ms;
    espos_ble_write_mode_t mode;
} espos_ble_periodic_write_t;

/* UUID text <-> 128-bit big-endian bytes.
 *
 * Kept here, away from the Bluedroid headers, because the endianness is the
 * classic place to get this wrong: BLE stores 128-bit UUIDs little-endian in
 * the wire struct, while the text form is big-endian. Testing it on the host
 * beats discovering a reversed UUID as "characteristic not found" on a boat.
 *
 * Accepts the 4-char ("180f"), 8-char ("0000180f") and 36-char dashed forms.
 * `out` receives 16 bytes big-endian and `out_bits` the original width
 * (16/32/128). Returns false on a malformed string. */
bool espos_ble_uuid_parse(const char *str, uint8_t out[16], uint8_t *out_bits);

/* Format 16 big-endian bytes back to text: the short forms when the UUID is
 * in the Bluetooth base range, otherwise the dashed 36-char form. `out` needs
 * ESPOS_BLE_UUID_MAX bytes. Always lowercase - characteristic UUIDs are keyed
 * lowercase throughout. */
void espos_ble_uuid_format(const uint8_t uuid[16], uint8_t bits, char *out);

/* True when two UUIDs denote the same attribute, comparing 128-bit forms so
 * "180f" and its expanded base-range equivalent match. */
bool espos_ble_uuid_equal(const uint8_t a[16], const uint8_t b[16]);

/* Read the optional `with_response` field of a gatt command object.
 * Absent, or not a boolean, means write-with-response - matching the
 * descriptor's default on the server side and the behaviour of every gateway
 * build that predates the flag. `obj_json` is a JSON object. */
espos_ble_write_mode_t espos_ble_parse_write_mode(const void *cjson_obj);

#ifdef __cplusplus
}
#endif
