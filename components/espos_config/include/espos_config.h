/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * espos_config — NVS-backed, schema-described configuration store.
 *
 * Every value lives in an NVS namespace under a short key. What namespaces
 * and keys exist, their types, defaults and limits, is declared once in a
 * config descriptor (JSON) per component and turned into the tables in
 * espos_config_desc.h at build time. Use the generated espos_cfg_keys.h
 * constants rather than string literals.
 *
 * Reads never fail on missing or corrupt values: they fall back to the
 * compiled-in default. Writes are validated against the descriptor first and
 * committed per key; a JSON import validates the whole document before it
 * writes anything.
 *
 * Thread-safe: all calls take an internal mutex. Change callbacks run on the
 * caller's task with the mutex NOT held.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "espos_config_desc.h"
#include "espos_config_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Sentinel returned in place of secret values on export; ignored on import. */
#define ESPOS_CONFIG_SECRET_SENTINEL "********"

/* ---------------------------------------------------------------- lifecycle */

/**
 * Initialise the store. Opens every declared namespace, then runs schema
 * migrations (see espos_config_register_migration) and stamps the current
 * version. Must be called before any other function.
 *
 * The first call draws this boot's id (see espos_config_revision) with the
 * bootloader's entropy source switched on for a moment, so call it before
 * the application starts the ADC: espos_init() does, before anything else.
 *
 * @param backend  NULL for the NVS backend, or an injected backend (tests).
 * @param backend_ctx  passed through to the backend.
 */
esp_err_t espos_config_init(const espos_config_backend_t *backend, void *backend_ctx);

/** true once espos_config_init() has succeeded (until deinit). The order
 * guard the other components use: espos_httpd_start() refuses to run before
 * the store is up, because every handler it registers reads from it. */
bool espos_config_is_ready(void);

/** Close namespaces and release resources (tests). */
void espos_config_deinit(void);

/** true if the backend had to wipe storage during init (values are defaults). */
bool espos_config_storage_was_reset(void);

/**
 * Erase the whole store. Does NOT reboot; the caller should call esp_restart()
 * promptly since the in-RAM state no longer matches storage.
 */
esp_err_t espos_config_factory_reset(void);

/* --------------------------------------------------------------- migrations */

/**
 * Migration step callback: move namespace `ns` from `from_version` to
 * `from_version + 1` using the raw accessors below. Return ESP_OK on success;
 * anything else aborts the chain (the stored version stays at from_version and
 * a warning is logged; reads still work via defaults on type mismatch).
 * Only the espos_config_migrate_* accessors may be used inside; the public
 * getters/setters return ESP_ERR_INVALID_STATE (the store is not up yet).
 */
typedef struct espos_config_migrate_ctx espos_config_migrate_ctx_t;
typedef esp_err_t (*espos_config_migrate_fn_t)(espos_config_migrate_ctx_t *ctx, void *arg);

/**
 * Register a migration for `ns` from `from_version` → `from_version + 1`.
 * Call before espos_config_init(). Steps without a registered function are
 * treated as additive (no-op) — new keys simply read their defaults.
 * @return ESP_ERR_NO_MEM if the table is full, ESP_ERR_INVALID_ARG if ns is
 *         unknown or from_version >= current version.
 */
esp_err_t espos_config_register_migration(const char *ns, uint16_t from_version,
                                          espos_config_migrate_fn_t fn, void *arg);

/* Raw accessors usable only inside a migration callback (no validation,
 * arbitrary types — a migration may read a key in its OLD type). */
esp_err_t espos_config_migrate_get(espos_config_migrate_ctx_t *ctx, const char *key,
                                   espos_cfg_type_t type, void *buf, size_t *len);
esp_err_t espos_config_migrate_set(espos_config_migrate_ctx_t *ctx, const char *key,
                                   espos_cfg_type_t type, const void *buf, size_t len);
esp_err_t espos_config_migrate_erase(espos_config_migrate_ctx_t *ctx, const char *key);
uint16_t espos_config_migrate_from_version(const espos_config_migrate_ctx_t *ctx);

/** Stored schema version of a namespace (0 = never stamped). */
esp_err_t espos_config_get_version(const char *ns, uint16_t *stored, uint16_t *current);

/* ---------------------------------------------------------------- accessors */

/* Reads: return ESP_OK with the stored value or the compiled-in default.
 * ESP_ERR_NOT_FOUND only if ns/key are not declared. Another error means the
 * store failed (NVS): *out then holds the default, as for a missing value.
 * ESP_ERR_NO_MEM from the getter's own buffer, or a type mismatch
 * (ESP_ERR_INVALID_ARG), leaves *out untouched. */
esp_err_t espos_config_get_bool(const char *ns, const char *key, bool *out);
esp_err_t espos_config_get_i32(const char *ns, const char *key, int32_t *out);
esp_err_t espos_config_get_float(const char *ns, const char *key, float *out);
/** Copies the string into buf (always NUL-terminated if buf_size > 0). *out_len,
 * if non-NULL, receives the full length (excluding NUL). If the value does not
 * fit, returns ESP_ERR_INVALID_SIZE and buf holds a truncated copy. */
esp_err_t espos_config_get_str(const char *ns, const char *key, char *buf, size_t buf_size,
                               size_t *out_len);
/** Blob: *len is buf size in, bytes out. buf==NULL → size query (ESP_OK, *len set).
 * An absent blob is ESP_OK with *len = 0. */
esp_err_t espos_config_get_blob(const char *ns, const char *key, void *buf, size_t *len);

/* Writes: validated against the descriptor. ESP_ERR_INVALID_ARG on type/range/
 * length/enum violation, ESP_ERR_NOT_FOUND on undeclared key. Change callbacks
 * fire only if the effective value actually changed. */
esp_err_t espos_config_set_bool(const char *ns, const char *key, bool v);
esp_err_t espos_config_set_i32(const char *ns, const char *key, int32_t v);
esp_err_t espos_config_set_float(const char *ns, const char *key, float v);
esp_err_t espos_config_set_str(const char *ns, const char *key, const char *v);
esp_err_t espos_config_set_blob(const char *ns, const char *key, const void *buf, size_t len);

/** The store's revision, "<boot>-<stamp>": a write stamp tagged with an id
 * this boot drew at random, since stamps start over at every boot. A client
 * that read the config after taking it can ask, in "_expect", that a key was
 * not changed since (espos_config_import_json_ex()). buf needs
 * ESPOS_CONFIG_REVISION_LEN bytes. */
#define ESPOS_CONFIG_REVISION_LEN 30
esp_err_t espos_config_revision(char *buf, size_t len);

/** A point in the store's write order, for espos_config_set_i32_unless_written().
 * 0 before init. 64 bits, so the count of writes never wraps. */
uint64_t espos_config_write_stamp(void);

/** Writes v only if nobody wrote the key since `since` (a stamp from
 * espos_config_write_stamp()), under the store's lock: a set, a reset, an
 * import or a factory reset after the stamp wins, whatever value it wrote,
 * even one equal to what was there or one written while reads failed.
 * *swapped says whether it was written. The store remembers when every key
 * was last written, however many other keys were written after it. A stamp
 * the store never handed out writes nothing and gives
 * ESP_ERR_INVALID_VERSION.
 * Validation and callbacks as for espos_config_set_i32(). */
esp_err_t espos_config_set_i32_unless_written(const char *ns, const char *key, uint64_t since, int32_t v,
                                              bool *swapped);

/** Erase a key so it reads its default again. */
esp_err_t espos_config_reset_key(const char *ns, const char *key);
/** Erase every key of a namespace (keeps the version stamp). */
esp_err_t espos_config_reset_ns(const char *ns);
/** true if the key currently has a stored (non-default) value. */
bool espos_config_is_set(const char *ns, const char *key);

/* --------------------------------------------------------------- descriptor */

const espos_cfg_ns_t *espos_config_find_ns(const char *ns);
const espos_cfg_key_t *espos_config_find_key(const espos_cfg_ns_t *ns, const char *key);

/* ---------------------------------------------------- runtime namespaces */

/**
 * Add a namespace that no build-time descriptor declares.
 *
 * A graph node built at run time — Linear("cal", …) with its own multiplier
 * and offset — has no CMake of its own to register a descriptor from, yet its
 * settings must be editable in the web UI and survive a reboot like any
 * other. It builds an espos_cfg_ns_t (typically a static ParamSet inside the
 * node class) and registers it here; from that moment the namespace behaves
 * exactly like a compiled one: typed access, validation, export/import, and a
 * section in the JSON Schema.
 *
 * Ownership: the descriptor, its key array, every string it points at and any
 * enum/column table must outlive the registration. Nothing is copied — a
 * table on the stack, or one freed while registered, is a use-after-free.
 * Static storage in the registering node is the intended shape.
 *
 * `ns->name` must be a valid NVS namespace: 1..15 characters of
 * [a-z0-9_], not already taken by a static or runtime namespace. Use
 * espos_config_flow_ns_name() to build one from a node id.
 *
 * Calling this after espos_config_init() is the normal case (the graph is
 * built once the store is up); before init works too, and the namespace is
 * opened along with the static ones. Every failure is logged with the
 * offending name and raises the `flowConfig` health condition, because a node
 * whose settings silently do not appear is far worse than a loud error.
 *
 * @return ESP_OK,
 *         ESP_ERR_INVALID_ARG   malformed descriptor or name,
 *         ESP_ERR_INVALID_STATE name already registered,
 *         ESP_ERR_NO_MEM        table full (CONFIG_ESPOS_CONFIG_MAX_RUNTIME_NS),
 *         or a backend error if the namespace could not be opened.
 * Thread-safe; may be called from any task.
 */
esp_err_t espos_config_register_ns(const espos_cfg_ns_t *ns);

/**
 * Remove a runtime namespace. Stored values are left in NVS untouched (the
 * node may come back on the next boot) — use espos_config_reset_ns() first to
 * discard them. Only namespaces added by espos_config_register_ns() can be
 * removed; a compiled one returns ESP_ERR_INVALID_ARG.
 *
 * The caller must ensure no other task is reading that namespace: after this
 * returns, the descriptor memory may be freed.
 */
esp_err_t espos_config_unregister_ns(const char *ns);

/** How many runtime namespaces are registered right now. */
size_t espos_config_runtime_ns_count(void);

/**
 * Build the NVS namespace name for a flow node id: "f_" + id.
 * @param id   node id, 1..ESPOS_CFG_RUNTIME_ID_MAX characters of [a-z0-9_]
 *             (the NVS 15-character limit minus the prefix).
 * @param out  receives the name; needs ESPOS_CFG_NS_NAME_MAX + 1 bytes.
 * @return ESP_ERR_INVALID_ARG if the id is empty, too long, or has a
 *         character NVS/the schema cannot carry.
 */
esp_err_t espos_config_flow_ns_name(const char *id, char *out, size_t out_size);

/* -------------------------------------------------------------- schema */

/**
 * The JSON Schema of the whole configuration document, static namespaces and
 * runtime ones merged.
 *
 * With no runtime namespace registered this is byte-for-byte the compiled
 * espos_cfg_schema_json and the compiled ETag, so the common case costs one
 * strdup and nothing else changes downstream.
 *
 * @param out   receives a malloc'ed NUL-terminated document; caller frees.
 * @param etag  receives the ETag text (no quotes), or NULL if not wanted.
 *              Needs ESPOS_CFG_ETAG_MAX bytes. It changes whenever a
 *              namespace is registered or unregistered, so a browser holding
 *              the old schema revalidates instead of rendering a stale form.
 */
#define ESPOS_CFG_ETAG_MAX 24
esp_err_t espos_config_schema_json(char **out, char etag[ESPOS_CFG_ETAG_MAX]);

/** Just the current ETag text (no quotes), for callers that only compare. */
void espos_config_schema_etag(char etag[ESPOS_CFG_ETAG_MAX]);

/* -------------------------------------------------------------- change feed */

typedef void (*espos_config_change_cb_t)(const char *ns, const char *key, void *arg);
/** Called after each committed change (per key), on the writer's task, with
 * the store lock released (a callback may read or write config). Small
 * fixed table. A callback that is already in flight on another task may
 * still complete after espos_config_unsubscribe() returns. */
esp_err_t espos_config_subscribe(espos_config_change_cb_t cb, void *arg);
esp_err_t espos_config_unsubscribe(espos_config_change_cb_t cb, void *arg);

/* ------------------------------------------------------------------- JSON */

/**
 * Serialise the effective configuration:  {"ns": {"key": value, ...}, ...}
 * Blobs are base64 strings. Secret values become ESPOS_CONFIG_SECRET_SENTINEL
 * unless include_secrets. `only_ns` restricts to one namespace (NULL = all).
 * The returned string is malloc'ed; caller frees.
 */
esp_err_t espos_config_export_json(const char *only_ns, bool include_secrets, char **out_json);

typedef struct {
    /* Keys whose effective value changed, and every secret written with a
     * value other than its default: whether it held that value already is
     * not told. */
    size_t changed;
    bool restart_required;   /* at least one changed key is flagged restart_required */
    /* On validation failure: the first offending "ns.key" and a reason. */
    char error_path[40];
    char error_msg[96];
} espos_config_import_result_t;

/**
 * Apply a JSON document of the same shape as the export. Semantics:
 *   - namespaces/keys not present are left untouched
 *   - a key set to null is reset to its default
 *   - a secret whose value is the sentinel is left untouched
 *   - the whole document is validated first; on any error nothing is written
 *     and ESP_ERR_INVALID_ARG is returned with result->error_* filled in
 *   - unknown namespaces/keys are errors (unless `ignore_unknown`)
 * `out_report_json` (optional) receives a malloc'ed JSON report of the form
 *   {"changed":["ns.key",...],"restart_required":false}
 * on success, or {"error":"validation","path":"ns.key","message":"..."} on
 * ESP_ERR_INVALID_ARG. Caller frees.
 */
esp_err_t espos_config_import_json(const char *json, size_t json_len, bool ignore_unknown,
                                   espos_config_import_result_t *result, char **out_report_json);

/** How espos_config_import_json_ex() treats a document that does not fit. */
typedef struct {
    /** Skip namespaces and keys this firmware does not declare instead of
     *  refusing the document. */
    bool ignore_unknown;
    /** Skip a value this firmware refuses (type, enum, range, length) instead
     *  of refusing the document; the key keeps its current value. */
    bool skip_invalid;
    /** Check and report as an import would, but write nothing. `changed`
     *  lists what the import would change. */
    bool dry_run;
} espos_config_import_opts_t;

/** Most problems a report lists; past it, only their number is reported. */
#define ESPOS_CONFIG_IMPORT_MAX_PROBLEMS 64

/**
 * espos_config_import_json() with options, for restoring a file written by
 * another firmware: with ignore_unknown and skip_invalid it applies every
 * value that fits and lists the rest, so one stale key no longer costs the
 * whole restore.
 *
 * Every problem is collected, not just the first. The report is
 *   {"changed":[...],"skipped":[{"path":"ns.key","message":"..."}],
 *    "restart_required":false}
 * on success, with "skipped_more":N past ESPOS_CONFIG_IMPORT_MAX_PROBLEMS and
 * "dry_run":true for a dry run. A refused document gives
 *   {"error":"validation","path":"...","message":"...","errors":[...]}
 * where path and message repeat the first entry of errors (and result->error_*).
 * A top-level "_meta" member is ignored in every mode: the web UI writes the
 * firmware a file came from there, and no namespace name can start with "_".
 * A top-level "_expect" member holds preconditions, shaped like the document
 * ({"wifi":{"ssid0":"Boat","bssid0":null}}, null for the default): each key's
 * current value must equal it, checked under the same lock as the write, or
 * nothing is written and ESP_ERR_INVALID_VERSION comes back with the report
 *   {"error":"conflict","path":"wifi.ssid0","message":"has changed"}.
 * Its unknown keys refuse the document in every mode, and so does a secret
 * key with a value, which a precondition would let a client guess at. A
 * secret can only be expected unchanged: "_expect":{"_rev":"<revision>",
 * "wifi":{"psk0":"********"}} holds while psk0 has not changed since that
 * revision (espos_config_revision()); a write of the value already there is
 * no change, a change and back is two. A revision from another boot, or
 * one later than the store's, never holds; any other is taken as given. A top-level "_rev", which GET /config?rev=1 adds, is ignored.
 * opts == NULL behaves as espos_config_import_json(..., false, ...).
 */
esp_err_t espos_config_import_json_ex(const char *json, size_t json_len, const espos_config_import_opts_t *opts,
                                      espos_config_import_result_t *result, char **out_report_json);

#ifdef __cplusplus
}
#endif
