/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Inbound side of the stream: subscription table, dispatch of parsed
 * updates, PUT request tracking, raw outbound frames. Everything the
 * stream task needs is behind espos_sk_inbound_* (sk_ws.c calls those);
 * the public espos_sk_subscribe/put/send_raw are thread-safe.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_random.h"

#include "espos_sk.h"
#include "espos_sk_delta.h"
#include "espos_sk_priv.h"

static const char *TAG = "espos_skin";

#define MAX_PUTS       8
#define PUT_TIMEOUT_MS 10000
/* After PENDING the server waits up to 60 s for the device that took the
 * PUT (signalk-server's put timeout); a deferring espOS device answers
 * within that, so the callback has to stay as long. */
#define PUT_PENDING_TIMEOUT_MS 65000
#define MAX_RAW                16
#define MAX_OWED               4
#define MAX_LATE               4 /* kept answers without a reservation */
/* Reservations for answers: the owed ones, the frame being handled, and
 * those kept while they wait for room. Never more than MAX_HELD. */
#define MAX_HELD (MAX_OWED + 1)
/* The queue has a slot for every reservation on top of MAX_RAW, so
 * whatever answers hold, other frames always get the MAX_RAW slots they
 * had before answers were reserved. */
#define RAW_RING (MAX_RAW + MAX_HELD)
/* Answers that keep a reservation always find a place behind those. */
#define LATE_RING   (MAX_LATE + MAX_HELD)
#define OWED_ID_MAX 64
/* signalk-server answers a PUT itself after 60 s; past that nobody waits. */
#define OWED_TTL_MS 65000
/* espos_sk_put_live() gives up at the server's own deadline instead: the
 * clock here is the last tick's, and a late tick must not let a worker
 * act after the server stopped waiting. */
#define LIVE_TTL_MS 60000
/* Ids one unsubscribe frame carries. A panel that changes the page ends
 * dozens of subscriptions at once; they go out in frames of this many,
 * which keeps each frame small. */
#define UNSUB_PER_FRAME 8

typedef struct {
    int handle;
    char pattern[ESPOS_SK_PATH_MAX];
    uint32_t period_ms;
    espos_sk_sub_cb_t cb;
    void *arg;
    bool sent;                 /* included in a subscribe frame on the live connection */
} sub_t;

/* An unsubscribe waiting for the running callback of its handle. It lives
 * on the waiting task's stack and is woken only by the end of that one
 * callback, so a completion can never release a waiter of another handle. */
struct cb_waiter {
    int handle;
    StaticSemaphore_t buf;
    SemaphoreHandle_t done;
    struct cb_waiter *next;
};

typedef struct {
    char id[40];
    espos_sk_put_cb_t cb;
    void *arg;
    uint32_t sent_ms;
    bool pending; /* PENDING seen: waits PUT_PENDING_TIMEOUT_MS from then */
    bool used;
} put_t;

/* Inbound: a path this device lets the server operate. Exact paths only --
 * a wildcard handler would have to decide what a PUT to "electrical.*"
 * means, and every honest answer to that is a per-path handler anyway. */
typedef struct {
    char path[ESPOS_SK_PATH_MAX];
    espos_sk_put_handler_t cb;
    void *arg;
    bool used;
    /* supportsPut:true has gone out on the live connection. Clients offer a
     * control only where the meta says so, and signalk-server sets it only
     * for its plugins' handlers, so a device has to say it itself. */
    bool announced;
    /* Announced to some server since it was registered. Only such a path is
     * withdrawn: one no server heard of needs no false, and leaving it out
     * keeps the withdrawal table for paths a client may show as controls. */
    bool told;
    /* s.put_gen when this slot last changed hands for path; kept when the
     * handler goes, so a meta GET can tell its path was touched meanwhile. */
    uint32_t gen;
} put_handler_t;

/* A path unregistered while the server may still hold supportsPut:true for
 * it, from this connection or an earlier one; kept apart from the handlers so
 * a new handler never costs an old path its supportsPut:false. Lost, a
 * withdrawal leaves clients a control the device answers 405. */
typedef struct {
    char path[ESPOS_SK_PATH_MAX];
    bool used;
    /* The false is with the stream task. The task takes the next frame only
     * after a send went through, and a failed send disconnects first, so the
     * next take ends the withdrawal and a disconnect puts it back. */
    bool inflight;
} put_withdraw_t;

/* Tables are heap-allocated on first use: ~8 KiB of static .bss here was
 * enough to push the ESP32-P4 main task stack out of internal RAM into
 * SPM (esp_hosted eats most of RETENT_RAM before app_main), where the
 * first flash op asserts. Keep .bss small. */
static struct {
    SemaphoreHandle_t lock;
    sub_t *subs;
    /* dispatch()'s matches, ESPOS_SK_SUBS_CAP entries allocated with subs:
     * on the stream task's stack they would grow it with the Kconfig value. */
    int *hit;
    /* The subscription callback running now, if any. dispatch() calls
     * callbacks without the lock, so espos_sk_unsubscribe() reads these to
     * wait for a callback already under way instead of returning while it
     * still runs with the caller's arg. */
    int cb_handle;
    TaskHandle_t cb_task;
    struct cb_waiter *cb_waiters; /* unsubscribe calls waiting on cb_handle */
    size_t n_subs;
    int next_handle;
    bool dirty;                /* subs changed: (re)send subscribe frame */
    /* Patterns to end on the server, by the subscriptionId they were sent
     * with. Kept only for signalk-server 2.39 or later (signalk-server#3288);
     * every other server closes the connection on any unsubscribe but
     * unsubscribe-all, so for those resync is set instead.
     * ESPOS_SK_SUBS_CAP entries, allocated on the first one: unsubscribes go
     * out before any subscribe, so no more patterns than that were sent
     * since they last went out. */
    char (*pending_unsub)[ESPOS_SK_PATH_MAX];
    size_t n_unsub;
    bool resync;               /* unsubscribe-all, then subscribe what is left */
    bool server_ids;           /* this connection's server ends subscriptions by id */
    put_t puts[MAX_PUTS];
    put_handler_t *handlers;   /* ESPOS_SK_MAX_PUT_HANDLERS, allocated on first register */
    put_withdraw_t *withdraws; /* ESPOS_SK_MAX_PUT_HANDLERS, allocated with handlers */
    uint32_t put_gen;          /* bumped on every register and unregister */
    bool puts_closed;          /* espos_sk_put_admit(false): 503 to every PUT */
    /* The newest gen a slot held when another path took it over: that path's
     * history is gone, so a GET begun before it counts every path touched. */
    uint32_t put_evicted_gen;
    uint32_t puts_in, puts_rejected;
    uint32_t answers_lost; /* given, then dropped unsent (no room, no memory) */
    /* Answers deferred PUTs still owe (espos_sk_put_defer), each with a
     * queue slot kept for it until it is sent, the connection ends or the
     * server has given up on the request. */
    struct {
        bool used;
        espos_sk_put_token_t token;
        /* The request's frame is still being handled: the answer waits
         * until every path has run, so a later path's failure can win. */
        bool frame_open;
        /* The answer is decided but could not be queued yet: the tick
         * tries again. */
        bool ready;
        /* A later path's failure, which answers in place of the worker. */
        int fail_code;
        char fail_msg[64];
        /* The worker's answer, kept while frame_open or ready. */
        bool answered;
        int code;
        char msg[64];
        char id[OWED_ID_MAX];
        uint32_t since_ms;
        /* when it was deferred, on a clock that runs between ticks:
         * espos_sk_put_live() must not lag the server's deadline */
        TickType_t deferred_at;
    } owed[MAX_OWED];
    /* Answers to PUTs that found the queue full, sent once it has room:
     * without them the client waits out its timeout and cannot tell a
     * refusal from a lost reply. They hold no reservation. */
    struct {
        char *frame;
        uint32_t since_ms;
        bool reserved; /* still holds the slot its answer was kept for */
    } late[LATE_RING];
    size_t late_head, late_n, late_unreserved;
    espos_sk_put_token_t next_token;
    uint32_t now_ms; /* as of the last espos_sk_inbound_tick() */
    char *raw[RAW_RING];       /* outbound frames waiting for the stream task */
    size_t raw_head, raw_n;
    bool raw_inflight; /* a frame taken from raw[] that may still be being written */
    bool connected;
    /* A queue slot kept for the answer of the PUT frame being handled, so
     * frames from other tasks cannot crowd it out while its paths run. */
    bool frame_slot;
    uint32_t received, frames, puts_sent, puts_failed;
} s;

static void lock(void) { xSemaphoreTake(s.lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s.lock); }

static void ensure_init(void)
{
    if (!s.lock) {
        s.lock = xSemaphoreCreateMutex();
        s.next_handle = 1;
    }
}

/* ---------------------------------------------------------- public */

int espos_sk_subscribe(const char *pattern, uint32_t period_ms, espos_sk_sub_cb_t cb, void *arg)
{
    if (!pattern || !*pattern || !cb || strlen(pattern) >= ESPOS_SK_PATH_MAX) {
        return -ESP_ERR_INVALID_ARG;
    }
    ensure_init();
    lock();
    /* Allocated here, under the lock, so a failed allocation is retried by
     * the next subscribe rather than refusing every later one. */
    if (!s.subs) {
        s.subs = calloc(ESPOS_SK_SUBS_CAP, sizeof(sub_t));
    }
    if (!s.hit) {
        s.hit = calloc(ESPOS_SK_SUBS_CAP, sizeof(int));
    }
    if (!s.subs || !s.hit || s.n_subs >= ESPOS_SK_SUBS_CAP) {
        unlock();
        return -ESP_ERR_NO_MEM;
    }
    sub_t *e = &s.subs[s.n_subs++];
    memset(e, 0, sizeof(*e));
    e->handle = s.next_handle++;
    snprintf(e->pattern, sizeof(e->pattern), "%s", pattern);
    e->period_ms = period_ms ? period_ms : 1000;
    e->cb = cb;
    e->arg = arg;
    s.dirty = true;
    int h = e->handle;
    unlock();
    return h;
}

size_t espos_sk_max_subs(void)
{
    return ESPOS_SK_SUBS_CAP;
}

esp_err_t espos_sk_unsubscribe(int handle)
{
    ensure_init();
    lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < s.n_subs; i++) {
        if (s.subs[i].handle == handle) {
            if (s.subs[i].sent) {
                /* Another handle on the same pattern keeps the server's
                 * subscription, and takes it over if it had not been sent
                 * yet: a second subscribe under the same id would be refused
                 * by a server that knows ids, and doubled by one that does
                 * not. Only the last one tells the server. */
                bool other = false;
                for (size_t j = 0; j < s.n_subs; j++) {
                    if (j != i && strcmp(s.subs[j].pattern, s.subs[i].pattern) == 0) {
                        other = true;
                        s.subs[j].sent = true;
                    }
                }
                if (!other) {
                    if (s.server_ids && !s.pending_unsub) {
                        s.pending_unsub = calloc(ESPOS_SK_SUBS_CAP, ESPOS_SK_PATH_MAX);
                    }
                    if (s.server_ids && s.pending_unsub && s.n_unsub < ESPOS_SK_SUBS_CAP) {
                        snprintf(s.pending_unsub[s.n_unsub++], ESPOS_SK_PATH_MAX, "%s", s.subs[i].pattern);
                    } else {
                        s.resync = true;
                    }
                }
            }
            memmove(&s.subs[i], &s.subs[i + 1], (s.n_subs - i - 1) * sizeof(sub_t));
            s.n_subs--;
            err = ESP_OK;
            break;
        }
    }
    /* With the entry gone dispatch() starts no new call for it, but one
     * already running finishes first: once this returns the caller may free
     * arg or bind the path anew, and a late value from the old subscription
     * must not land after that. A second unsubscribe of the same handle
     * waits too, as its caller may free arg just the same. A callback that
     * unsubscribes runs on the dispatching task and must not wait for its
     * own return. */
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (handle > 0 && s.cb_handle == handle && s.cb_task != self) {
        struct cb_waiter w = { .handle = handle };
        w.done = xSemaphoreCreateBinaryStatic(&w.buf);
        w.next = s.cb_waiters;
        s.cb_waiters = &w;
        unlock();
        /* dispatch() unlinks w before giving, so once this returns nothing
         * refers to it; no later call for the handle can start, as its
         * entry is gone. */
        xSemaphoreTake(w.done, portMAX_DELAY);
        vSemaphoreDelete(w.done);
        return err;
    }
    unlock();
    return err;
}

static void uuid4(char out[40])
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;
    snprintf(out, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* Slots held back for answers that deferred PUTs still owe
 * (espos_sk_put_defer): every other frame leaves them free, so a worker's
 * answer always finds room, even while the stream task is busy. */
static esp_err_t enqueue_raw_reserved_locked(char *frame)
{
    if (s.raw_n >= RAW_RING) {
        return ESP_ERR_NO_MEM;
    }
    s.raw[(s.raw_head + s.raw_n) % RAW_RING] = frame;
    s.raw_n++;
    return ESP_OK;
}

static size_t owed_count_locked(void)
{
    size_t n = s.frame_slot + (s.late_n - s.late_unreserved);
    for (size_t i = 0; i < MAX_OWED; i++) {
        n += s.owed[i].used;
    }
    return n;
}

/* Copies at most n-1 bytes, cut back to a whole UTF-8 character so the
 * answer never carries a broken one. */
static void copy_msg(char *dst, size_t n, const char *src)
{
    size_t len = src ? strlen(src) : 0;
    if (len >= n) {
        len = n - 1;
        while (len > 0 && ((unsigned char)src[len] & 0xC0) == 0x80) {
            len--; /* src[len] continues a character: drop that character */
        }
    }
    if (len) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static void owed_free_locked(int k)
{
    memset(&s.owed[k], 0, sizeof(s.owed[k]));
}

static int owed_find_locked(espos_sk_put_token_t token)
{
    for (int i = 0; token && i < MAX_OWED; i++) {
        if (s.owed[i].used && s.owed[i].token == token) {
            return i;
        }
    }
    return -1;
}

static bool owed_has_id_locked(const char *id)
{
    for (int i = 0; i < MAX_OWED; i++) {
        if (s.owed[i].used && strcmp(s.owed[i].id, id) == 0) {
            return true;
        }
    }
    return false;
}

/* Queues the answer entry k has decided on -- a later path's failure over
 * the worker's -- in the slot kept for it, and frees the entry. On failure
 * the tick tries again. */
static esp_err_t enqueue_answer_locked(char *frame, bool reserved);

static esp_err_t owed_send_locked(int k)
{
    int code = s.owed[k].fail_code ? s.owed[k].fail_code : s.owed[k].code;
    const char *msg = s.owed[k].fail_code ? s.owed[k].fail_msg : s.owed[k].msg;
    char *frame = espos_sk_put_response_frame(s.owed[k].id, "COMPLETED", code, *msg ? msg : NULL);
    esp_err_t err = frame ? enqueue_answer_locked(frame, true) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        owed_free_locked(k);
    } else {
        free(frame);
        s.owed[k].ready = true;
    }
    return err;
}

static esp_err_t enqueue_raw_locked(char *frame)
{
    if (s.raw_n + owed_count_locked() >= RAW_RING) {
        return ESP_ERR_NO_MEM;
    }
    s.raw[(s.raw_head + s.raw_n) % RAW_RING] = frame;
    s.raw_n++;
    return ESP_OK;
}

static void late_clear_locked(void)
{
    for (size_t i = 0; i < s.late_n; i++) {
        free(s.late[(s.late_head + i) % LATE_RING].frame);
    }
    s.late_head = 0;
    s.late_n = 0;
    s.late_unreserved = 0;
}

/* Moves kept answers into the queue, oldest first, as room allows: one
 * that kept its reservation needs only a free slot, any other must leave
 * free the slots held for answers not in this ring. Called after each frame the stream task takes,
 * before a new answer, and from the tick. */
static void late_send_locked(void)
{
    while (s.late_n) {
        size_t k = s.late_head;
        bool reserved = s.late[k].reserved;
        if ((int32_t)(s.now_ms - (s.late[k].since_ms + OWED_TTL_MS)) >= 0) {
            ESP_LOGW(TAG, "a PUT answer waited too long for room and was dropped");
            s.answers_lost++;
            free(s.late[k].frame);
        } else {
            /* An unreserved head leaves alone only the slots still held
             * outside this ring: the reserved answers behind it wait for it
             * anyway, and counting them could block it for good. */
            size_t held = owed_count_locked() - (s.late_n - s.late_unreserved);
            if (!reserved && s.raw_n + held >= RAW_RING) {
                return;
            }
            if (enqueue_raw_reserved_locked(s.late[k].frame) != ESP_OK) {
                return;
            }
        }
        s.late_unreserved -= !reserved;
        s.late[k].frame = NULL;
        s.late_head = (s.late_head + 1) % LATE_RING;
        s.late_n--;
    }
}

/* Takes the frame: queued now if there is room, else kept. Every answer
 * waits behind those kept before it, so a PENDING never arrives after the
 * COMPLETED of the same request. A `reserved` answer has a slot held for
 * it, which it keeps while it waits, so it is never refused. */
static esp_err_t enqueue_answer_locked(char *frame, bool reserved)
{
    late_send_locked();
    esp_err_t err = ESP_ERR_NO_MEM;
    if (s.late_n == 0) {
        err = reserved ? enqueue_raw_reserved_locked(frame) : enqueue_raw_locked(frame);
    }
    if (err != ESP_ERR_NO_MEM) {
        return err;
    }
    if ((!reserved && s.late_unreserved == MAX_LATE) || s.late_n == LATE_RING) {
        return ESP_ERR_NO_MEM;
    }
    size_t k = (s.late_head + s.late_n) % LATE_RING;
    s.late[k].frame = frame;
    s.late[k].since_ms = s.now_ms;
    s.late[k].reserved = reserved;
    s.late_n++;
    s.late_unreserved += !reserved;
    return ESP_OK;
}

esp_err_t espos_sk_send_raw(const char *json)
{
    if (!json) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_init();
    lock();
    if (!s.connected) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    char *copy = strdup(json);
    esp_err_t err = copy ? enqueue_raw_locked(copy) : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        free(copy);
    }
    unlock();
    return err;
}

esp_err_t espos_sk_put(const char *path, const char *value_json, espos_sk_put_cb_t cb, void *arg)
{
    if (!path || !*path || !value_json || strlen(path) >= ESPOS_SK_PATH_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_init();
    lock();
    if (!s.connected) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    put_t *slot = NULL;
    for (size_t i = 0; i < MAX_PUTS; i++) {
        if (!s.puts[i].used) {
            slot = &s.puts[i];
            break;
        }
    }
    if (!slot) {
        unlock();
        return ESP_ERR_NO_MEM;
    }
    char id[40];
    uuid4(id);
    size_t n = strlen(path) + strlen(value_json) + 160;   /* envelope + 36-char uuid */
    char *frame = malloc(n);
    if (!frame) {
        unlock();
        return ESP_ERR_NO_MEM;
    }
    snprintf(frame, n, "{\"context\":\"vessels.self\",\"requestId\":\"%s\",\"put\":{\"path\":\"%s\",\"value\":%s}}", id, path, value_json);
    esp_err_t err = enqueue_raw_locked(frame);
    if (err != ESP_OK) {
        free(frame);
        unlock();
        return err;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    strcpy(slot->id, id);
    slot->cb = cb;
    slot->arg = arg;
    slot->sent_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    unlock();
    return ESP_OK;
}

/* ------------------------------------------------- inbound PUT handlers */

esp_err_t espos_sk_put_handler_register(const char *path, espos_sk_put_handler_t cb, void *arg)
{
    if (!path || !*path || !cb || strlen(path) >= ESPOS_SK_PATH_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_init();
    lock();
    if (!s.handlers) {
        put_handler_t *h = calloc(ESPOS_SK_MAX_PUT_HANDLERS, sizeof(put_handler_t));
        put_withdraw_t *w = calloc(ESPOS_SK_MAX_PUT_HANDLERS, sizeof(put_withdraw_t));
        if (!h || !w) {
            free(h);
            free(w);
            unlock();
            return ESP_ERR_NO_MEM;
        }
        s.handlers = h;
        s.withdraws = w;
    }
    put_handler_t *free_slot = NULL;
    for (size_t i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        if (s.handlers[i].used && strcmp(s.handlers[i].path, path) == 0) {
            /* Re-registering a path replaces it rather than adding a second
             * handler: two handlers for one path have no defined winner, and
             * the common cause of a repeat is a node being rebuilt. */
            s.handlers[i].cb = cb;
            s.handlers[i].arg = arg;
            unlock();
            return ESP_OK;
        }
        if (!s.handlers[i].used && !free_slot) {
            free_slot = &s.handlers[i];
        }
    }
    if (!free_slot) {
        unlock();
        return ESP_ERR_NO_MEM;
    }
    bool told = false;
    for (size_t i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        put_withdraw_t *w = &s.withdraws[i];
        if (w->used && !w->inflight && strcmp(w->path, path) == 0) {
            /* Taken back before the withdrawal went out: the server is told
             * true once more, never false in between. One already in flight
             * stays, and the true follows it. The server still holds the old
             * true, so removed again, the path is withdrawn again. */
            w->used = false;
            told = true;
        }
    }
    if (free_slot->gen && strcmp(free_slot->path, path) != 0 &&
        (int32_t)(free_slot->gen - s.put_evicted_gen) > 0) {
        s.put_evicted_gen = free_slot->gen;
    }
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->told = told;
    free_slot->gen = ++s.put_gen;
    snprintf(free_slot->path, sizeof(free_slot->path), "%s", path);
    free_slot->cb = cb;
    free_slot->arg = arg;
    free_slot->used = true;
    unlock();
    ESP_LOGI(TAG, "PUT handler for %s", path);
    return ESP_OK;
}

static void withdraw_locked(const char *path)
{
    put_withdraw_t *free_w = NULL;
    for (size_t i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        put_withdraw_t *w = &s.withdraws[i];
        if (w->used && !w->inflight && strcmp(w->path, path) == 0) {
            return; /* already owed */
        }
        if (!w->used && !free_w) {
            free_w = w;
        }
    }
    if (!free_w) {
        /* Not expected: only announced paths are withdrawn, and withdrawals
         * go out before any announcement, so they stay within the handler
         * count. Should it happen, the server keeps this path's stale flag
         * until it restarts. */
        ESP_LOGW(TAG, "no room to withdraw supportsPut for %s", path);
        return;
    }
    snprintf(free_w->path, sizeof(free_w->path), "%s", path);
    free_w->inflight = false;
    free_w->used = true;
}

esp_err_t espos_sk_put_handler_unregister(const char *path)
{
    if (!path) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_init();
    lock();
    for (size_t i = 0; s.handlers && i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        if (s.handlers[i].used && strcmp(s.handlers[i].path, path) == 0) {
            s.handlers[i].used = false;
            s.handlers[i].announced = false;
            s.handlers[i].gen = ++s.put_gen;
            if (s.handlers[i].told) {
                withdraw_locked(path);
            }
            unlock();
            return ESP_OK;
        }
    }
    unlock();
    return ESP_ERR_NOT_FOUND;
}

uint32_t espos_sk_inbound_put_gen(void)
{
    ensure_init();
    lock();
    uint32_t gen = s.put_gen;
    unlock();
    return gen;
}

espos_sk_put_touch_t espos_sk_inbound_put_touched(const char *path, uint32_t since)
{
    if (!path) {
        return ESPOS_SK_PUT_UNCHANGED;
    }
    ensure_init();
    lock();
    espos_sk_put_touch_t touched = ESPOS_SK_PUT_UNCHANGED;
    for (size_t i = 0; s.handlers && i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        if (strcmp(s.handlers[i].path, path) == 0 && (int32_t)(s.handlers[i].gen - since) > 0) {
            touched = ESPOS_SK_PUT_CHANGED;
            break;
        }
    }
    if (touched == ESPOS_SK_PUT_UNCHANGED && s.put_evicted_gen && (int32_t)(s.put_evicted_gen - since) > 0) {
        touched = ESPOS_SK_PUT_UNKNOWN;
    }
    unlock();
    return touched;
}

bool espos_sk_inbound_put_meta_owed(void)
{
    ensure_init();
    lock();
    bool owed = false;
    for (size_t i = 0; s.withdraws && i < ESPOS_SK_MAX_PUT_HANDLERS && !owed; i++) {
        owed = s.withdraws[i].used;
    }
    unlock();
    return owed;
}

bool espos_sk_inbound_frames_owed(void)
{
    ensure_init();
    lock();
    /* frame_slot: a handler is still running, its answer not queued yet */
    bool owed = s.raw_n || s.late_n || s.raw_inflight || s.frame_slot;
    /* every answer still owed: a worker still at work, one answered while
     * its frame is handled, one waiting to be built again */
    for (int i = 0; i < MAX_OWED && !owed; i++) {
        owed = s.owed[i].used;
    }
    unlock();
    return owed;
}

uint32_t espos_sk_inbound_answers_lost(void)
{
    ensure_init();
    lock();
    uint32_t n = s.answers_lost;
    unlock();
    return n;
}

bool espos_sk_inbound_owns_put_meta(const char *path)
{
    if (!path) {
        return false;
    }
    ensure_init();
    lock();
    bool owns = false;
    for (size_t i = 0; s.handlers && i < ESPOS_SK_MAX_PUT_HANDLERS && !owns; i++) {
        owns = (s.handlers[i].used && strcmp(s.handlers[i].path, path) == 0) ||
               (s.withdraws[i].used && strcmp(s.withdraws[i].path, path) == 0);
    }
    unlock();
    return owns;
}

static esp_err_t respond(const char *request_id, const char *state, int status_code, const char *message)
{
    if (!request_id || !*request_id || !state) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_init();
    /* Built by the parser half (pure, host-tested: the exact shape
     * signalk-server accepts) and queued like any other frame, so it goes
     * out behind whatever the stream task is already sending. */
    char *frame = espos_sk_put_response_frame(request_id, state, status_code, message);
    lock();
    esp_err_t err;
    if (!frame) {
        err = ESP_ERR_NO_MEM;
    } else if (!s.connected) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        err = enqueue_answer_locked(frame, false);
    }
    unlock();
    if (err != ESP_OK) {
        free(frame);
    }
    return err;
}

esp_err_t espos_sk_put_respond(const char *request_id, const char *state, int status_code, const char *message)
{
    return respond(request_id, state, status_code, message);
}

bool espos_sk_put_live(espos_sk_put_token_t token)
{
    ensure_init();
    lock();
    int k = owed_find_locked(token);
    bool live = k >= 0 && s.connected && !s.owed[k].fail_code && !s.owed[k].answered &&
                (int32_t)(s.now_ms - (s.owed[k].since_ms + LIVE_TTL_MS)) < 0 &&
                xTaskGetTickCount() - s.owed[k].deferred_at < pdMS_TO_TICKS(LIVE_TTL_MS);
    unlock();
    return live;
}

esp_err_t espos_sk_put_complete(espos_sk_put_token_t token, int status_code, const char *message)
{
    ensure_init();
    lock();
    int k = owed_find_locked(token);
    esp_err_t err;
    if (k < 0) {
        /* answered already (a later path failed), expired, or its
         * connection ended: nothing left to answer */
        err = ESP_ERR_NOT_FOUND;
    } else if (s.owed[k].fail_code) {
        err = ESP_ERR_NOT_FOUND; /* a later path's failure answers it */
    } else if (s.owed[k].answered) {
        err = ESP_ERR_INVALID_STATE; /* answered once already */
    } else if (!s.connected || xTaskGetTickCount() - s.owed[k].deferred_at >= pdMS_TO_TICKS(OWED_TTL_MS)) {
        /* the stream is closing, or the server stopped waiting before the
         * tick got round to dropping the entry */
        err = ESP_ERR_NOT_FOUND;
    } else {
        s.owed[k].answered = true;
        s.owed[k].code = status_code;
        copy_msg(s.owed[k].msg, sizeof(s.owed[k].msg), message);
        /* while the frame is still being handled, its end sends this */
        err = s.owed[k].frame_open ? ESP_OK : owed_send_locked(k);
        if (err != ESP_OK) {
            err = ESP_OK; /* kept: the tick sends it */
        }
    }
    unlock();
    return err;
}

/* ------------------------------------------- called by the stream task */

void espos_sk_put_admit(bool admit)
{
    ensure_init();
    lock();
    s.puts_closed = !admit;
    unlock();
}

void espos_sk_inbound_revoke(void)
{
    ensure_init();
    lock();
    s.connected = false;
    unlock();
}

void espos_sk_inbound_set_connected(bool connected)
{
    ensure_init();
    lock();
    s.connected = connected;
    /* What the server can do is learned again from each connection's hello. */
    s.server_ids = false;
    if (!connected) {
        for (size_t i = 0; i < s.n_subs; i++) {
            s.subs[i].sent = false;
        }
        s.n_unsub = 0;
        s.resync = false;
        /* answers owed on this connection can no longer be sent */
        for (int i = 0; i < MAX_OWED; i++) {
            owed_free_locked(i);
        }
        late_clear_locked();
        s.raw_inflight = false;
        s.frame_slot = false;
        s.dirty = s.n_subs > 0;
        for (size_t i = 0; s.handlers && i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
            s.handlers[i].announced = false;
            s.withdraws[i].inflight = false;
        }
        /* pending PUTs cannot complete any more */
        for (size_t i = 0; i < MAX_PUTS; i++) {
            if (s.puts[i].used) {
                put_t p = s.puts[i];
                s.puts[i].used = false;
                s.puts_failed++;
                unlock();
                if (p.cb) {
                    p.cb(p.id, "FAILED", 0, "stream closed", p.arg);
                }
                lock();
            }
        }
        for (size_t i = 0; i < s.raw_n; i++) {
            free(s.raw[(s.raw_head + i) % RAW_RING]);
        }
        s.raw_n = 0;
    }
    unlock();
}

/* Marks every subscription to pattern as sent. */
static void mark_sent_locked(const char *pattern)
{
    for (size_t i = 0; i < s.n_subs; i++) {
        if (strcmp(s.subs[i].pattern, pattern) == 0) {
            s.subs[i].sent = true;
        }
    }
}

/* The next supportsPut meta delta owed to the server, one path per call.
 * After the subscriptions, so a handler registered at boot is announced on
 * every connection without holding up what the device asked to receive. */
static char *take_put_meta_locked(void)
{
    if (!s.connected || !s.handlers) {
        return NULL;
    }
    /* Withdrawals first: a path unregistered and registered again while its
     * false is in flight must end on true. */
    for (size_t i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        put_withdraw_t *w = &s.withdraws[i];
        if (w->used && !w->inflight) {
            char *out = espos_sk_supports_put_frame(w->path, false);
            if (out) {
                w->inflight = true;
            }
            return out; /* NULL: still owed, the next call tries again */
        }
    }
    for (size_t i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        put_handler_t *h = &s.handlers[i];
        if (h->used && !h->announced) {
            char *out = espos_sk_supports_put_frame(h->path, true);
            if (out) {
                h->announced = true;
                h->told = true;
            }
            return out;
        }
    }
    return NULL;
}

/* Build the subscribe and unsubscribe frames for what changed, one frame per
 * call. Returns a malloc'ed frame or NULL. Call repeatedly until NULL.
 *
 * Every pattern goes out in a subscribe of its own, named by a subscriptionId
 * that is the pattern itself, so that a server which knows ids
 * (signalk-server#3288, first released in 2.39.0) can end it alone. A
 * server that does not know them ignores the id. Unsubscribes go out before
 * subscribes, so a pattern ended and taken again reaches the server in that
 * order and its id is free when the new subscribe arrives. */
char *espos_sk_inbound_take_frame(void)
{
    ensure_init();
    lock();
    /* Asked again on the same connection: the frame before went out. */
    for (size_t i = 0; s.withdraws && i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        if (s.withdraws[i].inflight) {
            s.withdraws[i].used = false;
            s.withdraws[i].inflight = false;
        }
    }
    s.raw_inflight = false;
    char *out = NULL;
    if (s.raw_n) {
        out = s.raw[s.raw_head];
        s.raw_head = (s.raw_head + 1) % RAW_RING;
        s.raw_n--;
        s.raw_inflight = true;
        late_send_locked();
        unlock();
        return out;
    }
    if (s.n_unsub && s.server_ids && !s.resync) {
        /* signalk-server#3288 ends the subscriptions a plain list of ids
         * names, and nothing else. */
        const size_t n_ids = s.n_unsub < UNSUB_PER_FRAME ? s.n_unsub : UNSUB_PER_FRAME;
        size_t cap = sizeof("{\"unsubscribe\":[]}");
        for (size_t i = 0; i < n_ids; i++) {
            cap += strlen(s.pending_unsub[i]) + 3; /* quotes and comma */
        }
        out = malloc(cap);
        if (out) {
            int n = snprintf(out, cap, "{\"unsubscribe\":[");
            for (size_t i = 0; i < n_ids; i++) {
                n += snprintf(out + n, cap - n, "%s\"%s\"", i ? "," : "", s.pending_unsub[i]);
            }
            snprintf(out + n, cap - n, "]}");
            s.n_unsub -= n_ids;
            memmove(s.pending_unsub, s.pending_unsub + n_ids, s.n_unsub * sizeof(s.pending_unsub[0]));
            unlock();
            return out;
        }
        /* Ended all at once instead, in a short frame: a list that cannot
         * be built must not hold back the frames queued behind it, such as
         * a PUT handler's withdrawal before the device sleeps. */
        s.resync = true;
    }
    if (s.resync || (s.n_unsub && !s.server_ids)) {
        /* Every server without ids -- signalk-server 2.38 among them --
         * accepts no unsubscribe but unsubscribe-all and closes the
         * connection on any other. So end everything and subscribe again
         * what is still wanted. The server then replays the current values
         * (and meta) of those paths, which their callbacks see a second
         * time. Until the hello has been read the server counts as one
         * without ids. */
        out = strdup("{\"context\":\"*\",\"unsubscribe\":[{\"path\":\"*\"}]}");
        if (out) {
            for (size_t i = 0; i < s.n_subs; i++) {
                s.subs[i].sent = false;
            }
            s.n_unsub = 0;
            s.resync = false;
            s.dirty = s.n_subs > 0;
            ESP_LOGI(TAG, "ended every subscription on the server; subscribing %u again", (unsigned)s.n_subs);
        }
        unlock();
        return out;
    }
    while (s.dirty) {
        size_t first = s.n_subs;
        for (size_t i = 0; i < s.n_subs; i++) {
            if (!s.subs[i].sent) {
                first = i;
                break;
            }
        }
        if (first == s.n_subs) {
            s.dirty = false;
            break;
        }
        const char *pattern = s.subs[first].pattern;
        /* One subscribe per pattern, at the shortest period asked for. A
         * pattern the server already sends is left as it is: a second
         * subscribe under its id would be refused, or without ids doubled. */
        bool live = false;
        uint32_t period = UINT32_MAX;
        for (size_t i = 0; i < s.n_subs; i++) {
            if (strcmp(s.subs[i].pattern, pattern) == 0) {
                if (s.subs[i].sent) {
                    live = true;
                } else if (s.subs[i].period_ms < period) {
                    period = s.subs[i].period_ms;
                }
            }
        }
        if (live) {
            mark_sent_locked(pattern);
            continue;
        }
        size_t cap = 2 * ESPOS_SK_PATH_MAX + 160;
        out = malloc(cap);
        if (!out) {
            break; /* still dirty: the next call tries again */
        }
        snprintf(out, cap,
                 "{\"context\":\"vessels.self\",\"subscriptionId\":\"%s\",\"subscribe\":[{\"path\":\"%s\",\"period\":%u,"
                 "\"format\":\"delta\",\"policy\":\"instant\",\"minPeriod\":%u}]}",
                 pattern, pattern, (unsigned)period, (unsigned)period);
        mark_sent_locked(pattern);
        break; /* still dirty: the next call sends the next pattern */
    }
    if (!out) {
        out = take_put_meta_locked();
    }
    unlock();
    return out;
}

static bool dispatch(const espos_sk_update_t *u, void *arg)
{
    (void)arg;
    /* Collect the matching handles under the lock, call them without it.
     * One slot per table entry, so no match is ever left out. Only the
     * stream task dispatches, so one buffer serves every call; it is read
     * under the lock because the first subscribe sets it from another task. */
    size_t n = 0;
    lock();
    int *hit = s.hit;
    for (size_t i = 0; hit && i < s.n_subs; i++) {
        if (espos_sk_path_matches(s.subs[i].pattern, u->path)) {
            hit[n++] = s.subs[i].handle;
        }
    }
    if (n) {
        s.received++;
    }
    for (size_t i = 0; i < n; i++) {
        /* Look the handle up again: an earlier callback, or another task,
         * may have unsubscribed it since it was collected, and a caller
         * whose espos_sk_unsubscribe() has returned gets no further call.
         * Still under the lock taken for the previous step. */
        espos_sk_sub_cb_t cb = NULL;
        void *cb_arg = NULL;
        for (size_t j = 0; j < s.n_subs; j++) {
            if (s.subs[j].handle == hit[i]) {
                cb = s.subs[j].cb;
                cb_arg = s.subs[j].arg;
                break;
            }
        }
        if (!cb) {
            continue;
        }
        s.cb_handle = hit[i];
        s.cb_task = xTaskGetCurrentTaskHandle();
        unlock();
        cb(u, cb_arg);
        lock();
        for (struct cb_waiter **pp = &s.cb_waiters; *pp;) {
            struct cb_waiter *w = *pp;
            if (w->handle == s.cb_handle) {
                *pp = w->next;
                xSemaphoreGive(w->done);
            } else {
                pp = &w->next;
            }
        }
        s.cb_handle = 0;
        s.cb_task = NULL;
    }
    unlock();
    return true;
}

/* One item of an inbound PUT. Runs on the stream task, inside the parse.
 * signalk-server's handlePut writes exactly one path per request, but a
 * frame may carry several, all under one requestId; the request gets one
 * answer once every path has run (answer_frame). */
/* The request being handled, for espos_sk_put_defer(). Handlers run one
 * at a time on the stream task, and only that task may defer: any other
 * gets NULL, so no other task ever reads these, which need no lock. */
static const char *s_put_request_id;
static espos_sk_put_token_t s_put_token; /* this handler's deferral */
/* Set once any item of the frame being parsed deferred: the items of one
 * frame share its requestId, and only one worker may own its answer. */
static espos_sk_put_token_t s_frame_token;
/* The first failure among the frame's paths, answered once all have run;
 * 0 while none failed. */
static int s_frame_fail_code;
static char s_frame_fail_msg[64];
/* espos_sk_put_admit() as the frame's first path found it: all paths of a
 * frame are taken or none, whatever happens to admission meanwhile. */
static enum { FRAME_ADMIT_UNDECIDED,
              FRAME_ADMITTED,
              FRAME_REFUSED } s_frame_admit;
static _Atomic(TaskHandle_t) s_put_task;

espos_sk_put_token_t espos_sk_put_defer(void)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (!self || atomic_load(&s_put_task) != self || !s_put_request_id) {
        return 0;
    }
    if (s_put_token) {
        return s_put_token;
    }
    if (s_frame_token || s_frame_fail_code) {
        return 0; /* another path owns the answer, or the request failed */
    }
    /* PENDING goes out now, before the handler hands the work on, so the
     * final answer can never overtake it. Only with a slot kept for that
     * answer too, so frames from other tasks cannot crowd it out. */
    if (strlen(s_put_request_id) >= OWED_ID_MAX) {
        return 0;
    }
    char *pending = espos_sk_put_response_frame(s_put_request_id, "PENDING", 202, NULL);
    if (!pending) {
        return 0;
    }
    lock();
    int slot = -1;
    for (int i = 0; i < MAX_OWED && slot < 0; i++) {
        slot = s.owed[i].used ? -1 : i;
    }
    bool queued = slot >= 0 && !owed_has_id_locked(s_put_request_id) && s.connected &&
                  owed_count_locked() - s.frame_slot < MAX_HELD &&
                  s.raw_n + owed_count_locked() - s.frame_slot + 2 <= RAW_RING;
    if (queued) {
        s.frame_slot = false; /* the deferred answer keeps its own */
        queued = enqueue_raw_locked(pending) == ESP_OK;
    }
    espos_sk_put_token_t token = 0;
    if (queued) {
        if (++s.next_token == 0) {
            s.next_token = 1;
        }
        token = s.next_token;
        owed_free_locked(slot);
        s.owed[slot].used = true;
        s.owed[slot].token = token;
        s.owed[slot].frame_open = true;
        snprintf(s.owed[slot].id, sizeof(s.owed[slot].id), "%s", s_put_request_id);
        s.owed[slot].since_ms = s.now_ms;
        s.owed[slot].deferred_at = xTaskGetTickCount();
    }
    unlock();
    if (!queued) {
        free(pending);
        return 0;
    }
    s_put_token = token;
    s_frame_token = token;
    return token;
}

static void frame_fail(int code, const char *msg)
{
    /* Decided now, answered once every path ran: a worker asking
     * espos_sk_put_live() meanwhile must already see it given up. One lock
     * for both, so the request fails at a single instant: a worker that saw
     * it live had its answer taken before the failure, never after. */
    lock();
    if (!s_frame_fail_code) {
        s_frame_fail_code = code;
        snprintf(s_frame_fail_msg, sizeof(s_frame_fail_msg), "%s", msg);
        int k = owed_find_locked(s_frame_token);
        if (k >= 0 && !s.owed[k].fail_code) {
            s.owed[k].fail_code = code;
            copy_msg(s.owed[k].fail_msg, sizeof(s.owed[k].fail_msg), msg);
        }
    }
    unlock();
}

static bool dispatch_put(const espos_sk_update_t *u, void *arg)
{
    bool *answered = arg;
    espos_sk_put_handler_t cb = NULL;
    void *cb_arg = NULL;
    lock();
    s.puts_in++;
    if (u->request_id && !s_frame_token && !s.frame_slot && owed_count_locked() < MAX_HELD &&
        s.raw_n + owed_count_locked() < RAW_RING) {
        s.frame_slot = true;
    }
    /* A frame with nothing held for its answer could change the device
     * and then fail to say so; the client would retry a change already
     * made. Not acting makes it a 503, sent once the queue has room. */
    bool can_answer = !u->request_id || s_frame_token || s.frame_slot;
    if (!can_answer) {
        s.puts_rejected++;
    }
    for (size_t i = 0; s.handlers && i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        if (s.handlers[i].used && strcmp(s.handlers[i].path, u->path) == 0) {
            cb = s.handlers[i].cb;
            cb_arg = s.handlers[i].arg;
            break;
        }
    }
    if (s_frame_admit == FRAME_ADMIT_UNDECIDED) {
        s_frame_admit = s.puts_closed ? FRAME_REFUSED : FRAME_ADMITTED;
    }
    bool closed = s_frame_admit == FRAME_REFUSED;
    unlock();

    if (!can_answer) {
        ESP_LOGW(TAG, "PUT %s: no room to answer, not applied", u->path);
        frame_fail(503, "device busy, not applied");
        *answered = true;
        return true;
    }
    if (closed) {
        frame_fail(503, "device going to sleep, not applied");
        *answered = true;
        return true;
    }

    if (!cb) {
        /* No handler: 405, the same answer signalk-server gives for a path
         * nothing can act on (src/put.ts). Answering is what matters -- an
         * ignored request leaves the client waiting the full 60 s. */
        lock();
        s.puts_rejected++;
        unlock();
        ESP_LOGW(TAG, "PUT %s: no handler", u->path);
        if (u->request_id) {
            frame_fail(405, "PUT not supported for this path");
            *answered = true;
        }
        return true;
    }

    s_put_request_id = u->request_id;
    s_put_token = 0;
    atomic_store(&s_put_task, xTaskGetCurrentTaskHandle());
    esp_err_t err = cb(u->path, u->value_json ? u->value_json : "null", cb_arg);
    atomic_store(&s_put_task, NULL);
    s_put_request_id = NULL;
    bool deferred = s_put_token != 0;
    if (!u->request_id) {
        return true;   /* nothing to answer to */
    }
    *answered = true;
    if (err == ESPOS_SK_PUT_PENDING) {
        /* espos_sk_put_defer() already told the server to keep waiting,
         * and its worker owns the answer from here. */
        if (!deferred) {
            /* Without espos_sk_put_defer() nobody holds the id to answer
             * with: a bare PENDING would leave the client waiting 60 s. */
            ESP_LOGE(TAG, "PUT %s: handler returned PENDING without espos_sk_put_defer()", u->path);
            lock();
            s.puts_rejected++;
            unlock();
            frame_fail(502, "handler did not defer");
        }
        return true;
    }
    if (deferred) {
        /* The id is out and the worker may answer: a second answer from
         * here would contradict it. The kept slot waits for that answer or
         * expires with the request. */
        ESP_LOGE(TAG, "PUT %s: handler deferred, then returned %s; leaving the answer to its worker", u->path,
                 esp_err_to_name(err));
        return true;
    }
    if (err == ESP_ERR_INVALID_ARG) {
        frame_fail(400, "invalid value");
    } else if (err != ESP_OK) {
        lock();
        s.puts_rejected++;
        unlock();
        frame_fail(502, esp_err_to_name(err));
    }
    return true;
}

/* The one answer to a PUT frame, once every path has run: the first
 * failure if any path failed (taking the place of a deferred answer, which
 * is then dropped), else 200, else nothing while a worker owes it.
 *
 * Every terminal answer is state COMPLETED with an HTTP-style code:
 * signalk-server drops a reply whose state is anything but COMPLETED,
 * PENDING or null (isWsRequestReply in src/interfaces/ws.ts), so a
 * "FAILED" state would read as no answer at all. */
/* An answer whose frame could not be built (no memory), kept in an owed
 * slot with no token so the tick builds and sends it later. It takes over
 * the slot the frame kept, else needs a free reservation. */
static esp_err_t keep_unbuilt_locked(const char *request_id, bool kept, int code, const char *msg)
{
    if (!s.connected) {
        return ESP_ERR_INVALID_STATE;
    }
    int k = -1;
    for (int i = 0; i < MAX_OWED && k < 0; i++) {
        k = s.owed[i].used ? -1 : i;
    }
    if (!*request_id) {
        return ESP_ERR_INVALID_ARG; /* no response frame can carry it */
    }
    if (k < 0 || strlen(request_id) >= OWED_ID_MAX || (!kept && owed_count_locked() >= MAX_HELD)) {
        return ESP_ERR_NO_MEM;
    }
    owed_free_locked(k);
    s.owed[k].used = true;
    s.owed[k].answered = true;
    s.owed[k].ready = true;
    s.owed[k].code = code;
    copy_msg(s.owed[k].msg, sizeof(s.owed[k].msg), msg);
    snprintf(s.owed[k].id, sizeof(s.owed[k].id), "%s", request_id);
    s.owed[k].since_ms = s.now_ms;
    s.owed[k].deferred_at = xTaskGetTickCount();
    return ESP_OK;
}

static void answer_frame(const char *request_id)
{
    esp_err_t err = ESP_OK;
    if (s_frame_token) {
        lock();
        int k = owed_find_locked(s_frame_token);
        if (k >= 0) {
            s.owed[k].frame_open = false;
            if (s_frame_fail_code) {
                s.owed[k].fail_code = s_frame_fail_code;
                copy_msg(s.owed[k].fail_msg, sizeof(s.owed[k].fail_msg), s_frame_fail_msg);
            }
            /* a failure answers now; the worker's answer only once it came */
            if (s.owed[k].fail_code || s.owed[k].answered) {
                err = owed_send_locked(k);
            }
        }
        unlock();
    } else {
        char *frame = s_frame_fail_code
                          ? espos_sk_put_response_frame(request_id, "COMPLETED", s_frame_fail_code, s_frame_fail_msg)
                          : espos_sk_put_response_frame(request_id, "COMPLETED", 200, NULL);
        lock();
        bool kept = s.frame_slot;
        s.frame_slot = false;
        if (!frame) {
            /* The handler has acted: keep the answer and build it again
             * from the tick, as for a deferred one, or the client retries
             * a change already made. */
            err = keep_unbuilt_locked(request_id, kept, s_frame_fail_code ? s_frame_fail_code : 200,
                                      s_frame_fail_code ? s_frame_fail_msg : NULL);
        } else if (!s.connected) {
            err = ESP_ERR_INVALID_STATE;
        } else {
            err = enqueue_answer_locked(frame, kept);
        }
        if (err != ESP_OK && s.connected) {
            /* The handler acted and its only answer is gone: a flush
             * waiting on this stream must not report every answer sent. */
            s.answers_lost++;
        }
        unlock();
        if (err != ESP_OK) {
            free(frame);
        }
    }
    if (err != ESP_OK) {
        /* Only when even the room kept for late answers is used up; the
         * client sees any change on the stream. */
        ESP_LOGW(TAG, "PUT %s: answer not queued (%s)", request_id, esp_err_to_name(err));
    }
}

/* Routes one parsed item to the delta dispatcher or the PUT dispatcher. */
static bool route_item(const espos_sk_update_t *u, void *arg)
{
    if (u->request_id) {
        return dispatch_put(u, arg);
    }
    return dispatch(u, NULL);
}

bool espos_sk_inbound_handle_frame(const char *json, size_t len, char *err_out, size_t err_size)
{
    ensure_init();
    espos_sk_frame_t info;
    lock();
    s.frames++;
    unlock();
    /* One callback for both kinds of item-carrying frame. request_id is set
     * only on a PUT item (see espos_sk_parse.h), which is exactly the
     * question "does this item owe an answer?". */
    bool answered = false;
    s_frame_token = 0;
    s_frame_fail_code = 0;
    s_frame_admit = FRAME_ADMIT_UNDECIDED;
    espos_sk_frame_parse(json, len, &info, route_item, &answered);
    if (answered && info.request_id) {
        answer_frame(info.request_id);
    }
    s_frame_token = 0;
    s_frame_fail_code = 0;
    lock();
    s.frame_slot = false;
    unlock();
    bool is_error = false;
    switch (info.kind) {
    case ESPOS_SK_FRAME_HELLO: {
        /* signalk-server#3288 announces nothing, so its version decides:
         * 2.39.0 is the first release with it, the 2.38.x ones were cut
         * without. A build of its master from before the version bump still
         * says 2.38 and gets unsubscribe-all, which works there too. */
        bool ids = espos_sk_frame_hello_at_least(&info, "signalk-server", 2, 39);
        lock();
        s.server_ids = ids;
        unlock();
        ESP_LOGI(TAG, "server %s", ids ? "ends single subscriptions by id" : "ends subscriptions only all at once; an unsubscribe resubscribes the rest");
        break;
    }
    case ESPOS_SK_FRAME_PUT:
        /* A PUT whose items were all unusable (no path, or no value) still
         * gets an answer: silence costs the client a 60 s timeout, and a
         * malformed request is the case where a clear code helps most. */
        if (!answered && info.request_id) {
            respond(info.request_id, "COMPLETED", 400, "no usable path/value in the request");
        }
        break;
    case ESPOS_SK_FRAME_RESPONSE: {
        put_t p = { 0 };
        bool found = false;
        lock();
        for (size_t i = 0; i < MAX_PUTS; i++) {
            if (s.puts[i].used && info.request_id && strcmp(s.puts[i].id, info.request_id) == 0) {
                p = s.puts[i];
                if (info.state && strcmp(info.state, "PENDING") == 0) {
                    s.puts[i].pending = true;
                    s.puts[i].sent_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
                } else {
                    s.puts[i].used = false;
                    if (info.status_code >= 400 || (info.state && strcmp(info.state, "FAILED") == 0)) {
                        s.puts_failed++;
                    } else {
                        s.puts_sent++;
                    }
                }
                found = true;
                break;
            }
        }
        unlock();
        if (found && p.cb) {
            p.cb(p.id, info.state ? info.state : "", info.status_code, info.message ? info.message : "", p.arg);
        } else if (!found) {
            ESP_LOGD(TAG, "response for unknown request %s", info.request_id ? info.request_id : "?");
        }
        break;
    }
    case ESPOS_SK_FRAME_ERROR:
        is_error = true;
        if (err_out) {
            snprintf(err_out, err_size, "%s", info.error ? info.error : "server error");
        }
        break;
    default:
        break;
    }
    espos_sk_frame_free(&info);
    return !is_error;
}

void espos_sk_inbound_tick(uint32_t now_ms)
{
    ensure_init();
    lock();
    s.now_ms = now_ms;
    for (size_t i = 0; i < MAX_OWED; i++) {
        if (s.owed[i].used && (int32_t)(now_ms - (s.owed[i].since_ms + OWED_TTL_MS)) >= 0) {
            if (s.owed[i].answered || s.owed[i].fail_code) {
                ESP_LOGW(TAG, "PUT %s: answer dropped, it could not be sent in time", s.owed[i].id);
                s.answers_lost++;
            } else {
                ESP_LOGW(TAG, "deferred PUT %s never answered", s.owed[i].id);
            }
            owed_free_locked((int)i);
        } else if (s.owed[i].used && s.owed[i].ready && s.connected) {
            (void)owed_send_locked((int)i);
        }
    }
    if (s.connected) {
        late_send_locked();
    }
    for (size_t i = 0; i < MAX_PUTS; i++) {
        uint32_t wait = s.puts[i].pending ? PUT_PENDING_TIMEOUT_MS : PUT_TIMEOUT_MS;
        if (s.puts[i].used && (int32_t)(now_ms - (s.puts[i].sent_ms + wait)) >= 0) {
            put_t p = s.puts[i];
            s.puts[i].used = false;
            s.puts_failed++;
            unlock();
            ESP_LOGW(TAG, "PUT %s timed out", p.id);
            if (p.cb) {
                p.cb(p.id, "TIMEOUT", 0, "no response", p.arg);
            }
            lock();
        }
    }
    unlock();
}

void espos_sk_inbound_stats(espos_sk_ws_status_t *st)
{
    ensure_init();
    lock();
    st->received = s.received;
    st->frames = s.frames;
    st->subs = s.n_subs;
    size_t pend = 0;
    for (size_t i = 0; i < MAX_PUTS; i++) {
        pend += s.puts[i].used;
    }
    st->puts_pending = pend;
    st->puts_sent = s.puts_sent;
    st->puts_failed = s.puts_failed;
    st->puts_in = s.puts_in;
    st->puts_rejected = s.puts_rejected;
    unlock();
}
