/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Wire-format helpers - see ble_proto.h. Pure C, host-testable.
 */

#include "ble_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static const char kHexUpper[] = "0123456789ABCDEF";
static const char kHexLower[] = "0123456789abcdef";

static void hex_encode(const uint8_t *data, size_t len, char *out, const char *digits)
{
    size_t i;
    for (i = 0; i < len; i++) {
        out[i * 2] = digits[data[i] >> 4];
        out[i * 2 + 1] = digits[data[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

/* The case difference between these two is not cosmetic: the advertisement
 * POST body uses uppercase and the GATT control frames use lowercase. Keep
 * them apart so a future edit cannot quietly unify them. */
void espos_ble_hex_encode_upper(const uint8_t *data, size_t len, char *out)
{
    hex_encode(data, len, out, kHexUpper);
}

void espos_ble_hex_encode_lower(const uint8_t *data, size_t len, char *out)
{
    hex_encode(data, len, out, kHexLower);
}

void espos_ble_format_mac(const uint8_t address[6], char out[ESPOS_BLE_ADDR_LEN])
{
    snprintf(out, ESPOS_BLE_ADDR_LEN, "%02X:%02X:%02X:%02X:%02X:%02X",
             address[0], address[1], address[2], address[3], address[4], address[5]);
}

/* Counting, a bounded string and a stream all use the same encoder. */
typedef struct {
    char *out;
    size_t cap, len;
    esp_err_t (*write)(const char *, size_t, void *);
    void *write_arg;
    size_t used;
    esp_err_t err;
} body_writer_t;

static void bw_flush(body_writer_t *w)
{
    if (w->used && w->err == ESP_OK) {
        w->err = w->write(w->out, w->used, w->write_arg);
        w->used = 0;
    }
}

static void bw_char(body_writer_t *w, char c)
{
    if (w->write) {
        if (w->err != ESP_OK) return;
        w->out[w->used++] = c;
        if (w->used == w->cap) bw_flush(w);
    } else if (w->len + 1 < w->cap) {
        w->out[w->len] = c;
    }
    w->len++;
}

static void bw_raw(body_writer_t *w, const char *s)
{
    while (*s) {
        bw_char(w, *s++);
    }
}

/* A JSON string the way cJSON prints one: the two-character escapes it
 * knows, \u00xx (lowercase) for the other control characters, every other
 * byte as it is -- cJSON does not validate UTF-8 and neither does this. */
static void bw_string(body_writer_t *w, const char *s)
{
    bw_char(w, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': bw_raw(w, "\\\""); break;
        case '\\': bw_raw(w, "\\\\"); break;
        case '\b': bw_raw(w, "\\b"); break;
        case '\f': bw_raw(w, "\\f"); break;
        case '\n': bw_raw(w, "\\n"); break;
        case '\r': bw_raw(w, "\\r"); break;
        case '\t': bw_raw(w, "\\t"); break;
        default:
            if (*p < 0x20) {
                bw_raw(w, "\\u00");
                bw_char(w, kHexLower[*p >> 4]);
                bw_char(w, kHexLower[*p & 0x0f]);
            } else {
                bw_char(w, (char)*p);
            }
        }
    }
    bw_char(w, '"');
}

static void bw_long(body_writer_t *w, long v)
{
    char num[24];
    snprintf(num, sizeof(num), "%ld", v);
    bw_raw(w, num);
}

/* Resolve the name from the queued payload the way the callback did with
 * esp_ble_resolve_adv_data_by_type(): the first complete local name (AD type
 * 0x09) unless it is empty, else the first shortened one (0x08). Later fields
 * of a type already seen are ignored, even when the first one was empty.
 * Legacy reports can end in padding or an incomplete AD structure. */
static void copy_name(char name[ESPOS_BLE_NAME_MAX], const uint8_t *src, size_t n)
{
    if (n >= ESPOS_BLE_NAME_MAX) n = ESPOS_BLE_NAME_MAX - 1;
    memcpy(name, src, n);
    name[n] = '\0';
}

static void adv_name(const espos_ble_adv_t *adv, char name[ESPOS_BLE_NAME_MAX])
{
    bool complete_seen = false, short_seen = false;
    size_t short_pos = 0, short_len = 0;
    name[0] = '\0';
    for (size_t pos = 0; pos < adv->adv_data_len;) {
        size_t len = adv->adv_data[pos++];
        if (!len || len > adv->adv_data_len - pos) break;
        uint8_t type = adv->adv_data[pos];
        if (type == 0x09 && !complete_seen) {
            complete_seen = true;
            if (len > 1) {
                copy_name(name, &adv->adv_data[pos + 1], len - 1);
                return;
            }
        } else if (type == 0x08 && !short_seen) {
            short_seen = true;
            short_pos = pos + 1;
            short_len = len - 1;
        }
        pos += len;
    }
    if (short_len) copy_name(name, &adv->adv_data[short_pos], short_len);
}

static void write_body(body_writer_t *w, const espos_ble_adv_batch_t *batch)
{
    bw_raw(w, "{\"gateway_id\":");
    bw_string(w, batch->gateway_mac);
    bw_raw(w, ",\"mac\":");
    bw_string(w, batch->gateway_mac);
    if (batch->hostname && batch->hostname[0]) {
        bw_raw(w, ",\"hostname\":");
        bw_string(w, batch->hostname);
    }
    bw_raw(w, ",\"uptime\":");
    bw_long(w, (long)batch->uptime_s);
    bw_raw(w, ",\"free_heap\":");
    bw_long(w, (long)batch->free_heap);
    bw_raw(w, ",\"devices\":[");
    for (size_t i = 0; i < batch->n && w->err == ESP_OK; i++) {
        const espos_ble_adv_t *a = &batch->ads[i];
        bw_raw(w, i ? ",{\"mac\":" : "{\"mac\":");
        char address[ESPOS_BLE_ADDR_LEN];
        espos_ble_format_mac(a->address, address);
        bw_string(w, address);
        bw_raw(w, ",\"rssi\":");
        bw_long(w, a->rssi);
        char name[ESPOS_BLE_NAME_MAX];
        adv_name(a, name);
        if (name[0]) {
            bw_raw(w, ",\"name\":");
            bw_string(w, name);
        }
        if (a->adv_data_len) {
            bw_raw(w, ",\"adv_data\":\"");
            for (size_t k = 0; k < a->adv_data_len; k++) {
                bw_char(w, kHexUpper[a->adv_data[k] >> 4]);
                bw_char(w, kHexUpper[a->adv_data[k] & 0x0f]);
            }
            bw_char(w, '"');
        }
        bw_char(w, '}');
    }
    bw_raw(w, "]}");
}

size_t espos_ble_adv_body(char *out, size_t cap, const espos_ble_adv_batch_t *batch)
{
    body_writer_t w = { .out = out, .cap = out ? cap : 0 };
    write_body(&w, batch);
    if (w.cap) {
        w.out[w.len < w.cap ? w.len : w.cap - 1] = '\0';
    }
    return w.len;
}

esp_err_t espos_ble_adv_stream(esp_err_t (*write)(const char *, size_t, void *), void *write_arg, void *arg)
{
    if (!arg || !write) return ESP_ERR_INVALID_ARG;
    char chunk[256];
    body_writer_t w = { .out = chunk, .cap = sizeof(chunk), .write = write, .write_arg = write_arg };
    write_body(&w, arg);
    bw_flush(&w);
    return w.err;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int espos_ble_hex_decode(const char *hex, uint8_t *out, size_t out_max)
{
    if (!hex || !out) return -1;
    size_t len = strlen(hex);
    if (len % 2 != 0) return -1; /* odd length is malformed, not truncatable */
    size_t bytes = len / 2;
    if (bytes > out_max) return -1;

    for (size_t i = 0; i < bytes; i++) {
        int hi = hex_val(hex[i * 2]);
        int lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (int)bytes;
}

void espos_ble_advq_init(espos_ble_advq_t *q, espos_ble_adv_t *storage, size_t cap)
{
    q->slots = storage;
    q->cap = cap;
    q->head = 0;
    q->count = 0;
    q->dropped = 0;
}

bool espos_ble_advq_push(espos_ble_advq_t *q, const espos_ble_adv_t *adv)
{
    if (!q || !q->cap) return false;

    bool evicted = (q->count == q->cap);
    q->slots[q->head] = *adv;
    q->head = (q->head + 1) % q->cap;
    if (evicted) {
        /* Full: head has just overwritten the oldest entry, so the count is
         * unchanged and one advertisement is gone. Counting here (rather than
         * from a size delta after the fact) is what keeps the tally honest. */
        q->dropped++;
    } else {
        q->count++;
    }
    return evicted;
}

bool espos_ble_post_due(const espos_ble_post_sched_t *s, int64_t now_us, size_t pending, size_t batch_max,
                        size_t capacity)
{
    if (now_us >= s->next_us) return true;
    size_t full = batch_max < capacity ? batch_max : capacity;
    return !s->held && full && pending >= full;
}

void espos_ble_post_done(espos_ble_post_sched_t *s, int64_t now_us, bool ok, uint32_t interval_ms)
{
    s->held = !ok;
    s->next_us = now_us + (int64_t)interval_ms * 1000;
}

size_t espos_ble_advq_drain(espos_ble_advq_t *q, espos_ble_adv_t *out, size_t max)
{
    if (!q || !out) return 0;
    size_t n = q->count < max ? q->count : max;
    /* Oldest entry sits `count` slots behind head, modulo capacity. */
    size_t tail = (q->head + q->cap - q->count) % q->cap;
    for (size_t i = 0; i < n; i++) {
        out[i] = q->slots[(tail + i) % q->cap];
    }
    q->count -= n;
    return n;
}

void espos_ble_frameq_init(espos_ble_frameq_t *q, char **storage, size_t cap)
{
    q->slots = storage;
    q->cap = cap;
    q->head = 0;
    q->count = 0;
    q->dropped = 0;
}

bool espos_ble_frameq_push(espos_ble_frameq_t *q, char *frame)
{
    if (!q || !frame) return false;
    if (!q->cap) {
        free(frame);
        q->dropped++;
        return true;
    }
    bool evicted = false;
    if (q->count == q->cap) {
        free(q->slots[q->head]);
        q->slots[q->head] = NULL;
        q->head = (q->head + 1) % q->cap;
        q->count--;
        q->dropped++;
        evicted = true;
    }
    q->slots[(q->head + q->count) % q->cap] = frame;
    q->count++;
    return evicted;
}

char *espos_ble_frameq_pop(espos_ble_frameq_t *q)
{
    if (!q || !q->count) return NULL;
    char *frame = q->slots[q->head];
    q->slots[q->head] = NULL;
    q->head = (q->head + 1) % q->cap;
    q->count--;
    return frame;
}

bool espos_ble_frameq_unshift(espos_ble_frameq_t *q, char *frame)
{
    if (!q || !frame) return false;
    if (q->count == q->cap) {
        free(frame);
        q->dropped++;
        return false;
    }
    q->head = (q->head + q->cap - 1) % q->cap;
    q->slots[q->head] = frame;
    q->count++;
    return true;
}

void espos_ble_frameq_clear(espos_ble_frameq_t *q)
{
    if (!q) return;
    while (q->count) free(espos_ble_frameq_pop(q));
    q->head = 0;
}

espos_ble_write_mode_t espos_ble_parse_write_mode(const void *cjson_obj)
{
    const cJSON *obj = (const cJSON *)cjson_obj;
    const cJSON *wr = cJSON_GetObjectItemCaseSensitive(obj, "with_response");
    /* Absent or non-boolean -> with-response. Anything else would silently
     * change the behaviour of every existing server command that omits it. */
    if (!cJSON_IsBool(wr)) return ESPOS_BLE_WRITE_WITH_RESPONSE;
    return cJSON_IsTrue(wr) ? ESPOS_BLE_WRITE_WITH_RESPONSE
                            : ESPOS_BLE_WRITE_NO_RESPONSE;
}

/* The Bluetooth base UUID: 0000xxxx-0000-1000-8000-00805F9B34FB. A 16- or
 * 32-bit UUID is shorthand for this with the short value in bytes 0-3. */
static const uint8_t kBaseUuid[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb
};

static int hex_byte(const char *s)
{
    int hi = hex_val(s[0]);
    int lo = hex_val(s[1]);
    if (hi < 0 || lo < 0) return -1;
    return (hi << 4) | lo;
}

bool espos_ble_uuid_parse(const char *str, uint8_t out[16], uint8_t *out_bits)
{
    if (!str || !out) return false;
    size_t len = strlen(str);

    /* Short forms expand into the base UUID, so everything downstream can
     * compare a single 128-bit representation. */
    if (len == 4 || len == 8) {
        memcpy(out, kBaseUuid, 16);
        size_t nbytes = len / 2;
        for (size_t i = 0; i < nbytes; i++) {
            int b = hex_byte(str + i * 2);
            if (b < 0) return false;
            /* Right-align into bytes 0..3 (big-endian). */
            out[(4 - nbytes) + i] = (uint8_t)b;
        }
        if (out_bits) *out_bits = (len == 4) ? 16 : 32;
        return true;
    }

    if (len == 36) {
        static const int dash[] = { 8, 13, 18, 23 };
        for (size_t i = 0; i < 4; i++) {
            if (str[dash[i]] != '-') return false;
        }
        size_t o = 0;
        for (size_t i = 0; i < 36 && o < 16; i++) {
            if (str[i] == '-') continue;
            int b = hex_byte(str + i);
            if (b < 0) return false;
            out[o++] = (uint8_t)b;
            i++; /* hex_byte consumed two characters */
        }
        if (o != 16) return false;
        if (out_bits) *out_bits = 128;
        return true;
    }

    return false;
}

void espos_ble_uuid_format(const uint8_t uuid[16], uint8_t bits, char *out)
{
    /* Only shorten when the UUID really is in the base range - otherwise a
     * vendor UUID that happens to be 16-bit-ish would be mangled. */
    bool base = (memcmp(uuid + 4, kBaseUuid + 4, 12) == 0);

    if (base && bits == 16 && uuid[0] == 0 && uuid[1] == 0) {
        snprintf(out, ESPOS_BLE_UUID_MAX, "%02x%02x", uuid[2], uuid[3]);
        return;
    }
    if (base && bits == 32) {
        snprintf(out, ESPOS_BLE_UUID_MAX, "%02x%02x%02x%02x",
                 uuid[0], uuid[1], uuid[2], uuid[3]);
        return;
    }
    snprintf(out, ESPOS_BLE_UUID_MAX,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
             "%02x%02x%02x%02x%02x%02x",
             uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6],
             uuid[7], uuid[8], uuid[9], uuid[10], uuid[11], uuid[12],
             uuid[13], uuid[14], uuid[15]);
}

bool espos_ble_uuid_equal(const uint8_t a[16], const uint8_t b[16])
{
    return memcmp(a, b, 16) == 0;
}

bool espos_ble_ad_valid(const uint8_t *data, uint16_t len)
{
    uint16_t pos = 0;
    while (pos < len) {
        uint8_t ad_len = data[pos];
        if (ad_len == 0) return true;
        if ((uint32_t)pos + 1U + ad_len > len) return false;
        pos = (uint16_t)(pos + 1U + ad_len);
    }
    return true;
}

static void reasm_drop(espos_ble_reasm_t *r, espos_ble_reasm_slot_t *s)
{
    if (s->active) r->dropped++;
    s->active = false;
}

/* Gives up a chain before its last report: count it, and remember it so the
 * reports still to come are discarded too. With the skip list full nothing
 * is overwritten; the reassembler asks for a scan restart instead. */
static void reasm_abandon(espos_ble_reasm_t *r, espos_ble_reasm_slot_t *s)
{
    if (!s->active) return;
    espos_ble_reasm_skip_t *k = NULL;
    /* A record never expires by time: only the chain's terminal report (or
     * the next one from that set, which costs one advertisement when the
     * tail was lost) or a scan reset ends it. */
    for (size_t i = 0; i < ESPOS_BLE_REASM_SLOTS && !k; i++) {
        if (!r->skip[i].active) k = &r->skip[i];
    }
    if (k) {
        k->active = true;
        memcpy(k->addr, s->addr, sizeof(k->addr));
        k->sid = s->sid;
    } else {
        r->restart = true;
    }
    reasm_drop(r, s);
}

static bool reasm_emit(espos_ble_reasm_t *r, const uint8_t *data, uint16_t len,
                       const uint8_t **out, uint16_t *out_len)
{
    if (len > ESPOS_BLE_ADV_DATA_MAX || !espos_ble_ad_valid(data, len)) {
        r->dropped++;
        return false;
    }
    *out = data;
    *out_len = len;
    return true;
}

bool espos_ble_reasm_feed(espos_ble_reasm_t *r, uint32_t now_ms, const uint8_t addr[6],
                          uint8_t sid, int status, const uint8_t *data, uint16_t len,
                          const uint8_t **out, uint16_t *out_len)
{
    /* Then overdue chains: an AUX chain spans a few ms, so one older than the
     * limit has lost reports. Its identity is discarded through its next
     * terminal report, because HCI cannot tell a late continuation from the
     * start of a new event -- the price is one lost advertisement when it
     * was the latter. */
    for (size_t i = 0; i < ESPOS_BLE_REASM_SLOTS; i++) {
        espos_ble_reasm_slot_t *c = &r->slot[i];
        if (c->active && (uint32_t)(now_ms - c->started_ms) > ESPOS_BLE_REASM_MAX_AGE_MS) {
            reasm_abandon(r, c);
        }
    }

    for (size_t i = 0; i < ESPOS_BLE_REASM_SLOTS; i++) {
        espos_ble_reasm_skip_t *k = &r->skip[i];
        if (k->active && k->sid == sid && memcmp(k->addr, addr, sizeof(k->addr)) == 0) {
            if (status != ESPOS_BLE_EXT_DATA_INCOMPLETE) k->active = false;
            return false; /* already counted when the chain was given up */
        }
    }

    espos_ble_reasm_slot_t *s = NULL, *free_slot = NULL, *oldest = NULL;
    for (size_t i = 0; i < ESPOS_BLE_REASM_SLOTS; i++) {
        espos_ble_reasm_slot_t *c = &r->slot[i];
        if (!c->active) {
            if (!free_slot) free_slot = c;
            continue;
        }
        if (c->sid == sid && memcmp(c->addr, addr, sizeof(c->addr)) == 0) s = c;
        if (!oldest || (int32_t)(c->started_ms - oldest->started_ms) < 0) oldest = c;
    }

    /* Waiting for a scan restart: a report that belongs to no chain being
     * followed could be the untracked rest of one given up, so it starts
     * nothing. */
    if (!s && r->restart) {
        if (status != ESPOS_BLE_EXT_DATA_INCOMPLETE) r->dropped++;
        return false;
    }

    /* The common case: the whole payload in one report, nothing pending. */
    if (!s && status == ESPOS_BLE_EXT_DATA_COMPLETE) {
        return reasm_emit(r, data, len, out, out_len);
    }
    if (!s && status == ESPOS_BLE_EXT_DATA_TRUNCATED) {
        r->dropped++;
        return false;
    }

    if (!s) {
        s = free_slot;
        if (!s) {
            s = oldest;
            reasm_abandon(r, s);
        }
        s->active = true;
        s->overflow = false;
        memcpy(s->addr, addr, sizeof(s->addr));
        s->sid = sid;
        s->len = 0;
        s->started_ms = now_ms;
    }
    if (!s->overflow) {
        if ((size_t)s->len + len > sizeof(s->data)) {
            s->overflow = true;
        } else if (len) {
            memcpy(s->data + s->len, data, len);
            s->len = (uint16_t)(s->len + len);
        }
    }

    if (status == ESPOS_BLE_EXT_DATA_INCOMPLETE) return false;
    if (status == ESPOS_BLE_EXT_DATA_COMPLETE && !s->overflow) {
        s->active = false;
        return reasm_emit(r, s->data, s->len, out, out_len);
    }
    reasm_drop(r, s);
    return false;
}

void espos_ble_reasm_reset(espos_ble_reasm_t *r)
{
    for (size_t i = 0; i < ESPOS_BLE_REASM_SLOTS; i++) {
        r->slot[i].active = false;
        r->skip[i].active = false;
    }
    r->restart = false;
}

void espos_ble_addr_types_note(espos_ble_addr_types_t *t, const uint8_t addr[6], uint8_t type)
{
    t->tick++;
    int found = -1;
    for (int i = 0; i < ESPOS_BLE_ADDR_TYPES_MAX; i++) {
        if (t->slot[i].used && memcmp(t->slot[i].addr, addr, 6) == 0) {
            found = i;
            break;
        }
    }
    if (type == ESPOS_BLE_ADDR_TYPE_PUBLIC) {
        if (found >= 0) t->slot[found].used = false;
        return;
    }
    if (found < 0) {
        /* A free slot, else the one seen least recently. The age is an
         * unsigned difference, so it stays right when tick wraps. */
        uint32_t oldest = 0;
        for (int i = 0; i < ESPOS_BLE_ADDR_TYPES_MAX; i++) {
            if (!t->slot[i].used) {
                found = i;
                break;
            }
            uint32_t age = t->tick - t->slot[i].seen;
            if (found < 0 || age > oldest) {
                found = i;
                oldest = age;
            }
        }
        memcpy(t->slot[found].addr, addr, 6);
        t->slot[found].used = true;
    }
    t->slot[found].type = type;
    t->slot[found].seen = t->tick;
}

uint8_t espos_ble_addr_types_get(const espos_ble_addr_types_t *t, const uint8_t addr[6])
{
    for (int i = 0; i < ESPOS_BLE_ADDR_TYPES_MAX; i++) {
        if (t->slot[i].used && memcmp(t->slot[i].addr, addr, 6) == 0) return t->slot[i].type;
    }
    return ESPOS_BLE_ADDR_TYPE_PUBLIC;
}
