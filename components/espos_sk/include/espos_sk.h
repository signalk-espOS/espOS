/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * espos_sk — SignalK server discovery and access-token management (M3);
 * WebSocket delta output and meta reconciliation follow in M4.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "espos_sk_token_sm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A boat network can carry more SignalK servers than you would guess: a
 * plotter, a spare Pi, a laptop running one for development, plus every
 * neighbouring vessel in the marina. Measured on one: 9 advertisements.
 * When the list is smaller than what is advertised, which entries survive
 * depends on mDNS answer order, which is not stable — so the server the
 * device is actually paired with can silently drop out. */
/* The compile-time cap. CONFIG_ESPOS_SK_MAX_SERVERS tunes the table the
 * implementation actually allocates; the cap stays a literal for the ABI. */
#define ESPOS_SK_MAX_SERVERS 12

typedef struct {
    char host[ESPOS_SK_HOST_MAX];   /* IPv4 dotted or hostname */
    uint16_t port;
    char self[ESPOS_SK_SELF_MAX];
    char name[48];                  /* mDNS instance name */
    char roles[32];
    char swname[24];
    char swvers[16];
    /* The server advertised itself as _signalk-https._tcp rather than
     * _signalk-http._tcp. signalk-server publishes one or the other depending
     * on its `ssl` setting (src/interfaces/rest.js), so this is the server
     * telling us its scheme -- which is what sk.scheme = auto reads. */
    bool tls;
    uint32_t seen_ms;
} espos_sk_discovered_t;

/** Start the SignalK task: loads config + persistent state, runs discovery
 * and the token machine, registers the /api/v1/sk endpoints. Needs espos_config,
 * espos_httpd and (on device) espos_wifi to be started. */
esp_err_t espos_sk_start(void);
esp_err_t espos_sk_stop(void);

/** Status document of docs/rest-api.md (malloc'ed JSON). */
esp_err_t espos_sk_status_json(char **out_json);
/** Discovered servers as JSON array document {"servers":[...]} (malloc'ed). */
esp_err_t espos_sk_servers_json(char **out_json);

/* Commands (thread-safe, queued to the SK task). */
esp_err_t espos_sk_discover_now(void);
esp_err_t espos_sk_request_now(void);            /* re-request access (from denied/error) */
esp_err_t espos_sk_set_token(const char *token); /* manual token paste */
esp_err_t espos_sk_forget_token(void);           /* drop token + pending, request again */
/** Report that some SK call was rejected with 401/403. Fails with
 *  ESP_ERR_TIMEOUT when the SK task's queue stays full, so a caller that
 *  reports only once can try again, and with ESP_ERR_INVALID_STATE before
 *  espos_sk_start(), when a retry helps only once the SK task runs. */
esp_err_t espos_sk_report_unauthorized(void);
/**
 * Report that the server's TLS certificate was refused: the token machine
 * enters `cert_error`, keeps the token (the credential is fine, the transport
 * is not) and retries on a flat 60 s. `reason` is the sentence an operator
 * reads; NULL for a generic one. Thread-safe, queued to the SK task.
 */
void espos_sk_report_cert_error(const char *reason);

/* ------------------------------------------------------------ deltas */

/** Publish a value for a SignalK path (vessels.self). Values are batched
 * (sk.batch_ms), buffered while offline and streamed over the WebSocket.
 * Thread-safe; never blocks. */
esp_err_t espos_sk_publish_number(const char *path, double value);
esp_err_t espos_sk_publish_string(const char *path, const char *value);
esp_err_t espos_sk_publish_bool(const char *path, bool value);
/** value_json is a complete JSON value (object, array, null, …). */
esp_err_t espos_sk_publish_json(const char *path, const char *value_json);

/**
 * Publish for another vessel: a dinghy logger relaying its own sounder to the
 * mothership's server, a sensor reporting for a boat it is not on.
 * `context` is a full SignalK context, usually espos_sk_vessel_context() or
 * "vessels.urn:mrn:signalk:mmsi:<mmsi>"; NULL is refused (ESP_ERR_INVALID_ARG)
 * rather than read as vessels.self. Batched, buffered and timestamped like the
 * calls above; a batch window sends one delta per context.
 *
 * For live data only. The server takes the newest delta it receives as the
 * vessel's current state whatever its timestamp (signalk-server
 * src/deltacache.ts), so data recorded hours ago belongs in a batch upload,
 * not here. A write-permission token may publish any context unless the
 * server's ACLs say otherwise.
 */
esp_err_t espos_sk_publish_number_ctx(const char *context, const char *path, double value);
esp_err_t espos_sk_publish_string_ctx(const char *context, const char *path, const char *value);
esp_err_t espos_sk_publish_bool_ctx(const char *context, const char *path, bool value);
esp_err_t espos_sk_publish_json_ctx(const char *context, const char *path, const char *value_json);

/**
 * The _ctx calls with the time the value was measured, unix milliseconds, for
 * a value that waited on the device before it could be sent: a sample held
 * through a short dropout, a reading the sensor dated itself. 0 is the plain
 * _ctx call. The update carries this timestamp whatever `sk.timestamps` says
 * and whether or not the device knows the time; ESP_ERR_INVALID_ARG for one
 * before 2000 (uptime or unix seconds by mistake) or past the year 9999. Each path's values reach the server
 * in the order they were published; values of different paths may be
 * reordered.
 *
 * Still live data, as above: the server takes the last delta it receives as
 * the vessel's current state and every plugin receives it as it arrives, so a
 * replay should end before current values resume, and data recorded hours
 * ago still belongs in a batch upload. A dated delta is delivered no more
 * reliably than any other: there is no acknowledgement, and the offline ring
 * drops its oldest messages when full.
 */
esp_err_t espos_sk_publish_number_ctx_at(const char *context, const char *path, double value, int64_t at_ms);
esp_err_t espos_sk_publish_string_ctx_at(const char *context, const char *path, const char *value, int64_t at_ms);
esp_err_t espos_sk_publish_bool_ctx_at(const char *context, const char *path, bool value, int64_t at_ms);
esp_err_t espos_sk_publish_json_ctx_at(const char *context, const char *path, const char *value_json, int64_t at_ms);

/* espos_sk_pub_opts_t.flags. LIVE: send if the stream is up, drop if it is
 * not -- for periodic telemetry, whose next value supersedes this one. */
#define ESPOS_SK_PUB_LIVE (1u << 0)

/** Options for the _opts calls. A zeroed struct, or NULL, is no options. */
typedef struct {
    int64_t at_ms;  /* as the _at calls: unix ms the value was measured at; 0 = now */
    uint32_t flags; /* ESPOS_SK_PUB_*; an unknown flag is refused (ESP_ERR_INVALID_ARG) */
} espos_sk_pub_opts_t;

/**
 * Publish with options. `context` NULL is vessels.self here (the _ctx calls
 * refuse it because there it is most likely a bug); `opts` NULL is none.
 * Batched and timestamped like the calls above.
 *
 * With ESPOS_SK_PUB_LIVE the value is sent if the stream is up and dropped if
 * it is not: published while offline, or still in the batch window when the
 * stream drops. It is not replayed after a reconnect, and a dropped value
 * still returns ESP_OK -- "send if you can" -- counted in the status
 * document's `ws.live_dropped`, not in `ws.dropped`. The caller publishes
 * again on its next period; a slow publisher that wants its value on the
 * server soon after a reconnect restates it on
 * ESPOS_EVENT_SK_STREAM_CONNECTED. Within a batch window the newest value of a
 * path and timestamp (at_ms) wins, flag and all; values of one path with
 * different timestamps are separate updates. Messages already in the offline
 * buffer stay there.
 *
 * String and bool values go through the json call with espos_sk_json_string()
 * (espos_sk_delta.h) or "true"/"false".
 */
esp_err_t espos_sk_publish_json_opts(const char *context, const char *path, const char *value_json,
                                     const espos_sk_pub_opts_t *opts);
esp_err_t espos_sk_publish_number_opts(const char *context, const char *path, double value,
                                       const espos_sk_pub_opts_t *opts);

/**
 * Refuse new values with ESP_ERR_NO_MEM when the outbound ring is full instead
 * of dropping its oldest message. Off by default, because the ring is the
 * offline buffer and keeping the newest is right for live data. Turn it on
 * while forwarding a backlog the caller cannot afford to lose -- a publish
 * that closes the window against a full ring is then refused, so the caller
 * paces itself instead of losing the head of the backlog -- and off again for
 * live values.
 *
 * Only a publish that closes the window is refused. While the window is still
 * open, publishes return ESP_OK and the values stay pending, then go out (or
 * are refused together) when a later publish, the batch timer, or a flush
 * closes it -- so ESP_OK is not a promise the value reached the ring. A window
 * too large for the ring is sent with the ordinary drop behaviour rather than
 * refused forever. The reliable path is still a replay that ends before
 * current values resume, or a batch upload for a backlog that must arrive
 * complete.
 */
esp_err_t espos_sk_set_no_drop(bool on);

/**
 * This device's own vessel, "vessels.urn:mrn:signalk:uuid:<uuid>": for a
 * device that is a vessel of its own (a dinghy, a tender) rather than a part
 * of the boat whose server it talks to. The UUID is generated on the first
 * espos_sk_start() and kept in NVS, so it survives reboots and OTA; erasing
 * NVS makes a new vessel. NULL before espos_sk_start() or when NVS cannot hold
 * it. Also in the status document as `vessel_context`.
 */
const char *espos_sk_vessel_context(void);

/**
 * Raise or clear a SignalK notification under notifications.espos.LABEL.KEY (the device label and the condition key).
 *
 * For conditions the device knows about and an operator would want to see:
 * memory pressure, an overheating chip, a service the firmware depends on
 * having gone away. These otherwise surface as a device that has quietly
 * stopped doing its job, which is indistinguishable from a hardware fault
 * from the outside and is the expensive kind of problem to diagnose.
 *
 * Notifications are level-triggered and idempotent: raising the same state and
 * message twice sends one delta, so a caller may poll and re-raise freely.
 * Passing ESPOS_SK_ALERT_NORMAL clears the condition.
 *
 * `key` is a short stable identifier ("lowMemory", "wakeService"), not a
 * sentence -- it becomes part of the path, and the path is what a rule or a
 * dashboard keys on. `message` is the human-readable half and may change
 * without re-notifying.
 *
 * Thread-safe; never blocks. Buffered like any other delta while offline.
 */
typedef enum {
    ESPOS_SK_ALERT_NORMAL = 0,  /* condition cleared */
    ESPOS_SK_ALERT_WARN,
    ESPOS_SK_ALERT_ALARM,
} espos_sk_alert_t;

esp_err_t espos_sk_notify(const char *key, espos_sk_alert_t state, const char *message);

/**
 * Declare metadata for a NON-standard path (never for spec paths — the
 * server knows those). meta_json is the full meta object, e.g.
 * {"units":"Hz","description":"…"}. period_ms > 0 adds "timeout" (in
 * seconds, 2.5× the period) as the one field the device really owns.
 * Reconciled on every (re)connect: GET the server's meta, PUT only if it
 * is empty — server-side edits win. Up to ESPOS_SK_MAX_META entries.
 */
/* The compile-time cap. CONFIG_ESPOS_SK_MAX_META tunes the table the
 * implementation actually allocates; this is the number the API promises and
 * stays a literal, because a public header that reads a CONFIG_ token gives
 * two firmwares built from one header different ABIs. */
#define ESPOS_SK_MAX_META 32
esp_err_t espos_sk_declare_meta(const char *path, const char *meta_json, uint32_t period_ms);

/* ------------------------------------------------------- inbound (M7) */

#include "espos_sk_parse.h"

/**
 * Subscribe to values (and meta) of vessels.self paths. `pattern` is an
 * exact path or a family: "notifications.*", "environment.*", "*".
 * period_ms is the server-side rate hint (0 = 1000). cb runs on the stream
 * task with strings valid only during the call — copy, do not block, do
 * not call espos_sk_* that could wait on the stream. Meta arrives as items
 * with meta_json set (stream opened with sendMeta=all). Subscriptions
 * survive reconnects and are (re)sent after every hello. Returns a
 * handle > 0, or <0 (-ESP_ERR_NO_MEM style) when the table is full.
 *
 * Once espos_sk_unsubscribe() returns, cb is not called again for that
 * handle; a call already running on the stream task is waited for. From
 * inside a callback it returns without waiting. So a callback must never
 * wait on a task that may unsubscribe, or the two deadlock.
 */
typedef void (*espos_sk_sub_cb_t)(const espos_sk_update_t *u, void *arg);
/* The compile-time ceiling. CONFIG_ESPOS_SK_MAX_SUBS (48 by default) sets
 * the table the device actually allocates, at most this; the ceiling stays a
 * literal for the ABI. */
#define ESPOS_SK_MAX_SUBS 128
int espos_sk_subscribe(const char *pattern, uint32_t period_ms, espos_sk_sub_cb_t cb, void *arg);
esp_err_t espos_sk_unsubscribe(int handle);
/* How many handles this build holds (CONFIG_ESPOS_SK_MAX_SUBS), so an app can
 * tell its users the budget instead of assuming ESPOS_SK_MAX_SUBS. */
size_t espos_sk_max_subs(void);

/**
 * PUT a value (JSON text) to a vessels.self path over the stream. cb (may
 * be NULL) gets the server's response — state COMPLETED/FAILED with
 * statusCode — or state "TIMEOUT" after 10 s without an answer. A PENDING
 * answer (the device behind the path is still at work) is passed on and
 * extends the wait to about 65 s from then, as signalk-server itself waits
 * 60 s for that device. Queued if the stream is
 * momentarily busy; ESP_ERR_INVALID_STATE when not connected, ESP_ERR_NO_MEM
 * when 8 requests are already in flight or the stream's queue of 16 frames
 * is full. Slots held for answers to PUTs from the server come on top of
 * those 16.
 */
typedef void (*espos_sk_put_cb_t)(const char *request_id, const char *state, int status_code, const char *message, void *arg);
esp_err_t espos_sk_put(const char *path, const char *value_json, espos_sk_put_cb_t cb, void *arg);

/** Send an arbitrary text frame on the stream (e.g. an inbound delta the
 * server should ingest as-is). ESP_ERR_INVALID_STATE when not connected,
 * ESP_ERR_NO_MEM when the queue of 16 frames is full (as for espos_sk_put). */
esp_err_t espos_sk_send_raw(const char *json);

/* -------------------------------------------------- inbound PUT (control) */

/**
 * Handle a PUT the SERVER sends to this device: how a phone operates a
 * switch. The counterpart of espos_sk_put(), which goes the other way.
 *
 * The server only routes a PUT to a device it has seen publish that path,
 * so a controllable path must be published at least once (any
 * espos_sk_publish_*) before a request can arrive -- signalk-server keys
 * its route on the (path, $source) pairs it has observed on this
 * connection.
 *
 * `value_json` is the requested value as JSON text ("true", "0.5",
 * "\"auto\"", "null"). Return:
 *   ESP_OK              applied -- answered COMPLETED 200,
 *   ESP_ERR_INVALID_ARG the value made no sense -- COMPLETED 400,
 *   anything else       COMPLETED 502.
 * Answer later instead with espos_sk_put_defer(), returning
 * ESPOS_SK_PUT_PENDING, and calling espos_sk_put_complete() with its token
 * when the work is done; the server waits 60 s.
 *
 * cb runs on the stream task: copy what you need, do not block, and do not
 * call back into espos_sk_* calls that wait on the stream. Publishing the
 * new value is the normal thing to do and is safe (it never blocks).
 *
 * A path with no handler is answered COMPLETED 405, which is what
 * signalk-server itself replies for an unhandled path (src/put.ts) and what
 * a client expects.
 *
 * A registered path is announced with meta {"supportsPut":true} on every
 * connection, and an unregistered one with false: clients offer a control
 * only where that flag is set, and the server sets it only for plugins.
 */
typedef esp_err_t (*espos_sk_put_handler_t)(const char *path, const char *value_json, void *arg);

/** Returned by a handler that called espos_sk_put_defer() and will answer
 * later via espos_sk_put_complete(); without the defer it is answered 502. */
#define ESPOS_SK_PUT_PENDING 1

/** One deferred PUT answer, from espos_sk_put_defer(); 0 is none. */
typedef uint32_t espos_sk_put_token_t;

/**
 * Defer the answer to the PUT whose handler is running: sends PENDING now
 * and returns a token for the task that does the work to pass to
 * espos_sk_put_complete(). The handler then returns ESPOS_SK_PUT_PENDING.
 * Because PENDING is queued before the work is handed on, the final answer
 * can never arrive ahead of it. Calling it again in the same handler
 * returns the same token.
 *
 * A token stops the answer, not the work: a worker whose token is spent
 * may still be acting on an older command, so serialize work on one
 * actuator (one task, latest command wins) rather than relying on it.
 * Just before the change itself, the worker can ask
 * espos_sk_put_live(): false means the request was given up (another path
 * failed, it expired, or the connection ended), and the change is better
 * left undone, answered or not.
 *
 * On a duty-cycled device (espos_power) the flush before sleep waits for
 * deferred answers only up to power.flush_ms, then sleeps anyway: work that
 * takes longer needs a longer flush_ms, or no deferral.
 *
 * After a successful defer the handler must return ESPOS_SK_PUT_PENDING;
 * any other result is logged and not sent, since the worker answers. An
 * answer not given within about 65 s (counted from the stream's last
 * tick before the defer) is given up (the server has stopped
 * waiting), as is every one owed when the connection ends.
 *
 * 0 outside a handler, on any other task, when another path of the same
 * request deferred or failed, or when PENDING could not be queued: answer
 * by returning the result then, as without deferring.
 *
 * A request gets one answer, once every path in it has run: the first
 * failure if a path failed (the deferred answer is then dropped), else the
 * deferred answer, else 200. Paths run in order, so a worker that answered
 * before a later path failed has acted, just as a handler that returned
 * ESP_OK before it; the client sees the failure for the request as a whole.
 * espos_sk_put_live() turns false the moment a later path fails.
 */
espos_sk_put_token_t espos_sk_put_defer(void);

/**
 * The final answer to a deferred PUT: COMPLETED with status_code (200 when
 * the work is done) and an optional message (at most 63 bytes are kept,
 * cut at a whole UTF-8 character). It goes out in the queue slot
 * kept for it; if it cannot be queued at once, espOS tries again itself.
 * ESP_ERR_NOT_FOUND when the request needs no answer any more: it was
 * answered (a token is spent once its answer is queued), another path
 * failed, it expired, or its connection is closing or ended.
 * ESP_ERR_INVALID_STATE when
 * this token was answered but that answer is still waiting to be queued.
 * Any task.
 */
esp_err_t espos_sk_put_complete(espos_sk_put_token_t token, int status_code, const char *message);

/**
 * True while a deferred PUT still waits for its worker's answer: not
 * answered yet, no other path of its request failed, its connection still
 * up and not closing, and less than about 60 s since the defer (when the server stops
 * waiting, a little before the answer itself expires). Any task. A check, not a lock: the request may be
 * given up right after it returns true, so a worker still serializes the
 * actuator itself.
 */
bool espos_sk_put_live(espos_sk_put_token_t token);

/**
 * Stop (false) or resume (true) taking PUTs from the server. While stopped,
 * a PUT is answered 503 without reaching its handler; requests a handler
 * already took, deferred ones included, are not affected (all paths of a
 * request are taken or none), and espos_sk_flush() still waits for them.
 * For a device about to sleep: espos_power stops PUTs before its flush, so
 * none can start in the last moments before the device goes dark, and
 * resumes them only if the platform refuses to sleep. A reconnect does not
 * resume them; a boot does. Any task.
 */
void espos_sk_put_admit(bool admit);

#define ESPOS_SK_MAX_PUT_HANDLERS 16
esp_err_t espos_sk_put_handler_register(const char *path, espos_sk_put_handler_t cb, void *arg);
/**
 * Stop answering PUTs to path and tell the server it is no longer writable.
 * Requests already deferred keep their tokens: the server still waits for
 * their answers, so a worker may still complete them. Unregistering is
 * therefore no barrier for the actuator. To hand the path to other code,
 * first unregister, so no new PUT reaches the old handler (one already
 * running on the stream task may still defer, so the handler itself must
 * stop handing work over), then stop or drain the old worker, and only then
 * give the actuator to the new owner. espos_sk_put_handler_register() over
 * an existing path swaps handlers at once and skips the first step, so
 * close the old handler's admission before replacing it.
 */
esp_err_t espos_sk_put_handler_unregister(const char *path);

/**
 * Answer a PUT request by its id, outside the deferral (which answers
 * through espos_sk_put_complete()). Every handler outcome is answered
 * automatically, so this is rarely needed.
 *
 * `state` is "COMPLETED" or "PENDING": signalk-server accepts nothing else
 * on this path (src/interfaces/ws.ts, isWsRequestReply) and silently drops
 * a reply carrying anything else, which reads as a request that timed out
 * 60 s later. A failure is COMPLETED with a 4xx/5xx statusCode, not a
 * "FAILED" state.
 *
 * An answer that finds the outgoing queue full is kept and sent once there
 * is room, after any answer kept before it (up to four, for about 65 s).
 *
 * Thread-safe; may be called from any task. ESP_ERR_INVALID_STATE when the
 * stream is not connected, ESP_ERR_NO_MEM when not even a kept answer fits.
 */
esp_err_t espos_sk_put_respond(const char *request_id, const char *state, int status_code, const char *message);

/**
 * Send everything buffered and wait until the stream has drained, up to
 * timeout_ms. The prerequisite for deep sleep: a delta published a
 * millisecond before esp_deep_sleep_start() is otherwise still sitting in
 * the batch buffer when the radio goes down.
 *
 * Returns ESP_OK when nothing is left to send (a supportsPut withdrawal owed
 * by espos_sk_put_handler_unregister(), queued control frames and every
 * PUT answer already given to espos_sk_put_respond() or
 * espos_sk_put_complete() included), ESP_ERR_TIMEOUT when the
 * deadline passed with data still pending, ESP_ERR_INVALID_STATE when the
 * stream is not connected (nothing can drain, so the caller should not
 * wait) or dropped while waiting (what had not gone out by then may be
 * lost), and ESP_FAIL when a PUT answer given meanwhile was dropped
 * unsent: after waiting about 65 s for room or memory, or at once when a
 * handler that answered synchronously found neither. A deferred PUT
 * counts as pending until its answer went out or it expired, its
 * worker's time included. Blocks the calling task; never call it from the
 * stream task or a subscription callback.
 *
 * A message being written counts as pending until the write returns, so
 * ESP_OK means every message was handed to the socket. It does not mean the
 * server acknowledged it: on a live link the TCP stack sends within
 * milliseconds, and a caller about to cut the radio should allow that.
 */
esp_err_t espos_sk_flush(uint32_t timeout_ms);

typedef struct {
    bool enabled;
    bool connected;
    uint32_t connected_s;
    uint32_t reconnects;      /* successful connections so far */
    uint32_t sent;            /* messages sent */
    uint32_t send_errors;
    uint32_t next_retry_s;    /* while disconnected */
    char last_error[64];
    size_t pending, buffered, buffered_bytes;
    uint32_t dropped;
    size_t meta_declared, meta_reconciled;
    uint32_t received;        /* value/meta items delivered to subscribers */
    uint32_t frames;          /* text frames read */
    size_t subs;              /* active subscriptions */
    size_t puts_pending;
    uint32_t puts_sent, puts_failed;
    uint32_t puts_in;         /* inbound PUT items received from the server */
    uint32_t puts_rejected;   /* of those, answered 405 (no handler) or 502 */
    uint32_t live_dropped;    /* ESPOS_SK_PUB_LIVE values dropped while the stream was down */
} espos_sk_ws_status_t;
esp_err_t espos_sk_ws_get_status(espos_sk_ws_status_t *out);

/** Copy the current usable token ("" if none). Thread-safe. */
esp_err_t espos_sk_get_token(char *buf, size_t size);
/** Copy the current server (host/port/self); ESP_ERR_NOT_FOUND if none. */
esp_err_t espos_sk_get_server(espos_sk_server_t *out);
const char *espos_sk_client_id(void);

/**
 * Name the device in the server's access-request list. The default
 * description is "<name> <hostname>" when sk.description is empty; without a
 * name it is "espOS <hostname>", which tells an operator approving five
 * requests nothing. espos_start() passes the application name. Takes effect
 * on the next configuration load (before espos_sk_start(), or a config
 * change). Copies at most 32 characters; ESP_ERR_INVALID_ARG on NULL.
 */
esp_err_t espos_sk_set_app_name(const char *name);

#ifdef __cplusplus
}
#endif
