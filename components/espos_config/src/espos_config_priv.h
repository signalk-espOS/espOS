/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "espos_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A decoded value in RAM, produced by the JSON layer or the typed setters. */
typedef struct {
    espos_cfg_type_t type;
    union {
        bool b;
        int32_t i;
        float f;
        const char *s;      /* NUL-terminated */
        struct {
            const uint8_t *p;
            size_t len;
        } blob;
    } v;
} espos_cfg_value_t;

/* Validate `val` against `key`. On failure writes a short reason into msg. */
bool espos_config_validate(const espos_cfg_key_t *key, const espos_cfg_value_t *val,
                           char *msg, size_t msg_size);

/* Batch write plan used by JSON import (all-or-nothing after validation). */
typedef struct {
    const espos_cfg_ns_t *ns;
    const espos_cfg_key_t *key;
    bool reset;               /* true → erase key (null in JSON) */
    /* A precondition, not a write: the key's effective value must equal val
     * (its default when reset), or nothing in the plan is written. */
    bool expect;
    /* With expect: instead of a value, the key's effective value must not
     * have changed since `since` (a secret, whose value a precondition must
     * not test). */
    bool unchanged;
    uint64_t since;
    espos_cfg_value_t val;    /* used if !reset; strings/blobs point into caller memory */
} espos_config_plan_entry_t;

/* A revision from espos_config_revision() back to its write stamp. One from
 * an earlier boot gives 0, which every key has been written since. false:
 * not a revision at all. */
bool espos_config_revision_parse(const char *rev, uint64_t *since);
/* A revision this store handed out: this boot's, and not later than its
 * current one. Stays true once true, as the stamp only grows. */
bool espos_config_revision_issued(const char *rev);

/* Apply a validated plan under one lock. Fills changed[] with entries whose
 * effective value changed (indexes into plan) and returns their count.
 * Every expect entry is checked first, under the same lock: one that does
 * not hold returns ESP_ERR_INVALID_VERSION with its index in *conflict_idx
 * and writes nothing. */
esp_err_t espos_config_apply_plan(const espos_config_plan_entry_t *plan, size_t n,
                                  size_t *changed_idx, size_t *changed_count,
                                  bool *restart_required, size_t *conflict_idx);

/* What espos_config_apply_plan() would report, writing nothing: the dry run
 * of an import. Same arguments and lock discipline. */
esp_err_t espos_config_preview_plan(const espos_config_plan_entry_t *plan, size_t n,
                                    size_t *changed_idx, size_t *changed_count,
                                    bool *restart_required, size_t *conflict_idx);

/* Store lock, for callers that read several keys as one snapshot. */
void espos_config_lock(void);
void espos_config_unlock(void);
bool espos_config_is_inited(void);

/* Iteration over both descriptor tables, static first then runtime, so
 * export/import/schema see one flat list. `i` past the end returns NULL, and
 * the count can change between calls — a caller that needs a stable view
 * holds espos_config_lock() across the loop and uses the _locked variants. */
const espos_cfg_ns_t *espos_config_ns_at(size_t i);
size_t espos_config_ns_total(void);
/* Same, but the caller already holds the store lock. */
const espos_cfg_ns_t *espos_config_ns_at_locked(size_t i);
size_t espos_config_ns_total_locked(void);

/* Register/unregister counter. The schema ETag is derived from it, so a
 * browser sees a new document the moment a node's settings appear. */
uint32_t espos_config_generation(void);

/* Read the effective value into caller buffers (used by export). Lock held.
 * For STRING: sbuf must hold key->max_len + 1 bytes. For BLOB: bbuf must hold
 * key->max_len bytes, *blen receives the length. Fails for a declared key only
 * when the store itself fails or the namespace is not open; *out then holds
 * the default, as it does for a missing or invalid value. */
esp_err_t espos_config_read_effective(const espos_cfg_ns_t *ns, const espos_cfg_key_t *key,
                                      espos_cfg_value_t *out, char *sbuf, uint8_t *bbuf,
                                      size_t *blen, bool *is_set);

/* base64 helpers (RFC 4648, no line breaks). */
size_t espos_b64_encoded_len(size_t n);            /* incl. NUL */
size_t espos_b64_encode(const uint8_t *in, size_t n, char *out, size_t out_size); /* returns chars written excl. NUL, 0 on overflow */
/* Decodes into out; returns ESP_OK and *out_len, ESP_ERR_INVALID_ARG on bad input,
 * ESP_ERR_INVALID_SIZE if out is too small. Accepts optional '=' padding. */
esp_err_t espos_b64_decode(const char *in, size_t in_len, uint8_t *out, size_t out_size, size_t *out_len);

#ifdef __cplusplus
}
#endif
