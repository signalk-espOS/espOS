/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * JSON export/import and the merged JSON Schema for espos_config, using cJSON.
 */
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"

#include "espos_config.h"
#include "espos_config_priv.h"

static const char *TAG = "espos_config";

/* Shortest decimal that round-trips to the same float, parsed back as a
 * double, so cJSON prints "0.1" rather than the double expansion of the float
 * bit pattern (0.10000000149011612) or a padded "0.100000001". */
static double float_for_json(float f)
{
    char buf[32];
    for (int prec = 6; prec <= 9; prec++) {
        snprintf(buf, sizeof(buf), "%.*g", prec, (double)f);
        if (strtof(buf, NULL) == f) {
            break;
        }
    }
    return strtod(buf, NULL);
}

static cJSON *value_to_json(const espos_cfg_key_t *key, const espos_cfg_value_t *v, bool is_set,
                            bool include_secrets)
{
    switch (key->type) {
    case ESPOS_CFG_TYPE_BOOL:
        return cJSON_CreateBool(v->v.b);
    case ESPOS_CFG_TYPE_INT:
        return cJSON_CreateNumber((double)v->v.i);
    case ESPOS_CFG_TYPE_FLOAT:
        return cJSON_CreateNumber(float_for_json(v->v.f));
    case ESPOS_CFG_TYPE_STRING:
        if ((key->flags & ESPOS_CFG_FLAG_SECRET) && !include_secrets && v->v.s[0] != '\0') {
            return cJSON_CreateString(ESPOS_CONFIG_SECRET_SENTINEL);
        }
        return cJSON_CreateString(v->v.s);
    case ESPOS_CFG_TYPE_BLOB: {
        if ((key->flags & ESPOS_CFG_FLAG_SECRET) && !include_secrets && v->v.blob.len > 0) {
            return cJSON_CreateString(ESPOS_CONFIG_SECRET_SENTINEL);
        }
        size_t need = espos_b64_encoded_len(v->v.blob.len);
        char *b64 = malloc(need);
        if (!b64) {
            return NULL;
        }
        espos_b64_encode(v->v.blob.p, v->v.blob.len, b64, need);
        cJSON *j = cJSON_CreateString(b64);
        free(b64);
        return j;
    }
    }
    (void)is_set;
    return NULL;
}

static cJSON *export_ns(const espos_cfg_ns_t *nd, bool include_secrets)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        return NULL;
    }
    /* Size scratch buffers for the largest string/blob in this namespace. */
    size_t smax = 0, bmax = 0;
    for (size_t i = 0; i < nd->key_count; i++) {
        const espos_cfg_key_t *k = &nd->keys[i];
        if (k->type == ESPOS_CFG_TYPE_STRING && k->max_len + 1 > smax) {
            smax = k->max_len + 1;
        } else if (k->type == ESPOS_CFG_TYPE_BLOB && k->max_len > bmax) {
            bmax = k->max_len;
        }
    }
    char *sbuf = smax ? malloc(smax) : NULL;
    uint8_t *bbuf = bmax ? malloc(bmax) : NULL;
    if ((smax && !sbuf) || (bmax && !bbuf)) {
        free(sbuf);
        free(bbuf);
        cJSON_Delete(obj);
        return NULL;
    }
    for (size_t i = 0; i < nd->key_count; i++) {
        const espos_cfg_key_t *k = &nd->keys[i];
        espos_cfg_value_t v;
        size_t blen = 0;
        bool is_set = false;
        /* A key the store cannot read is exported as its default, unset. */
        esp_err_t rerr = espos_config_read_effective(nd, k, &v, sbuf, bbuf, &blen, &is_set);
        if (rerr != ESP_OK) {
            ESP_LOGW(TAG, "export: reading %s.%s failed (%s); exported as the default", nd->name, k->name,
                     esp_err_to_name(rerr));
            is_set = false;
        }
        cJSON *jv = value_to_json(k, &v, is_set, include_secrets);
        if (!jv || !cJSON_AddItemToObject(obj, k->name, jv)) {
            cJSON_Delete(jv);
            free(sbuf);
            free(bbuf);
            cJSON_Delete(obj);
            return NULL;
        }
    }
    free(sbuf);
    free(bbuf);
    return obj;
}

esp_err_t espos_config_export_json(const char *only_ns, bool include_secrets, char **out_json)
{
    if (!out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;
    if (!espos_config_is_inited()) {
        return ESP_ERR_INVALID_STATE;
    }
    const espos_cfg_ns_t *single = NULL;
    if (only_ns) {
        single = espos_config_find_ns(only_ns);
        if (!single) {
            return ESP_ERR_NOT_FOUND;
        }
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    /* One consistent snapshot: hold the store lock across all namespaces.
     * The iteration covers the runtime table too, so a node's settings export
     * and import exactly like a compiled namespace's. */
    espos_config_lock();
    size_t total = espos_config_ns_total_locked();
    for (size_t i = 0; i < total; i++) {
        const espos_cfg_ns_t *nd = espos_config_ns_at_locked(i);
        if (!nd || (single && nd != single)) {
            continue;
        }
        cJSON *o = export_ns(nd, include_secrets);
        if (!o || !cJSON_AddItemToObject(root, nd->name, o)) {
            espos_config_unlock();
            cJSON_Delete(o);
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
    }
    espos_config_unlock();
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) {
        return ESP_ERR_NO_MEM;
    }
    *out_json = txt;
    return ESP_OK;
}

/* ------------------------------------------------------------------ import */

static void set_error(espos_config_import_result_t *r, const char *ns, const char *key, const char *msg)
{
    if (!r) {
        return;
    }
    if (key) {
        snprintf(r->error_path, sizeof(r->error_path), "%s.%s", ns, key);
    } else {
        snprintf(r->error_path, sizeof(r->error_path), "%s", ns ? ns : "");
    }
    snprintf(r->error_msg, sizeof(r->error_msg), "%s", msg);
}

typedef struct {
    char path[40];
    char msg[80];
} problem_t;

/* Every problem in a document, not just the first: someone restoring a file
 * from another firmware needs the whole list to decide what to do about it.
 * Bounded, because a 16 KiB body can hold thousands of bad keys. */
typedef struct {
    problem_t *v;
    size_t n;
    size_t cap;
    size_t more; /* not listed: past the cap, or no memory to list them */
} problems_t;

static void problem_add(problems_t *p, const char *ns, const char *key, const char *msg)
{
    if (p->n >= ESPOS_CONFIG_IMPORT_MAX_PROBLEMS) {
        p->more++;
        return;
    }
    if (p->n == p->cap) {
        size_t cap = p->cap ? p->cap * 2 : 8;
        if (cap > ESPOS_CONFIG_IMPORT_MAX_PROBLEMS) {
            cap = ESPOS_CONFIG_IMPORT_MAX_PROBLEMS;
        }
        problem_t *v = realloc(p->v, cap * sizeof(*v));
        if (!v) {
            p->more++;
            return;
        }
        p->v = v;
        p->cap = cap;
    }
    problem_t *e = &p->v[p->n++];
    if (key) {
        snprintf(e->path, sizeof(e->path), "%s.%s", ns, key);
    } else {
        snprintf(e->path, sizeof(e->path), "%s", ns);
    }
    snprintf(e->msg, sizeof(e->msg), "%s", msg);
}

static bool add_problems(cJSON *root, const char *name, const char *more_name, const problems_t *p)
{
    cJSON *arr = cJSON_AddArrayToObject(root, name);
    if (!arr) {
        return false;
    }
    for (size_t i = 0; i < p->n; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(arr, o)) {
            cJSON_Delete(o);
            return false;
        }
        if (!cJSON_AddStringToObject(o, "path", p->v[i].path) || !cJSON_AddStringToObject(o, "message", p->v[i].msg)) {
            return false;
        }
    }
    if (p->more && !cJSON_AddNumberToObject(root, more_name, (double)p->more)) {
        return false;
    }
    return true;
}

/* The key's default: what an export shows for an unset secret, so writing it
 * back tells nothing a client did not know. */
static bool is_default_value(const espos_cfg_key_t *key, const espos_cfg_value_t *v)
{
    switch (key->type) {
    case ESPOS_CFG_TYPE_BOOL: return v->v.b == key->def.b;
    case ESPOS_CFG_TYPE_INT: return v->v.i == key->def.i;
    case ESPOS_CFG_TYPE_FLOAT: return memcmp(&v->v.f, &key->def.f, sizeof(float)) == 0;
    case ESPOS_CFG_TYPE_STRING: return strcmp(v->v.s ? v->v.s : "", key->def.s ? key->def.s : "") == 0;
    case ESPOS_CFG_TYPE_BLOB: return v->v.blob.len == 0;
    }
    return false;
}

static bool reported_secret_write(const espos_config_plan_entry_t *e)
{
    return !e->expect && !e->reset && (e->key->flags & ESPOS_CFG_FLAG_SECRET) && !is_default_value(e->key, &e->val);
}

/* A secret written with a value other than its default is reported as
 * changed whether or not it held that value already: otherwise "changed" (a
 * dry run's above all) tells a client whether its guess is the stored
 * secret. Only the report: what was notified stays what changed.
 * changed_idx is ascending and has room for every plan entry; the merged
 * list keeps plan order. */
static size_t report_secret_writes(const espos_config_plan_entry_t *plan, size_t nplan, size_t *changed_idx,
                                   size_t nchanged, bool *restart)
{
    size_t extra = 0;
    for (size_t i = 0, j = 0; i < nplan; i++) {
        if (j < nchanged && changed_idx[j] == i) {
            j++;
        } else if (reported_secret_write(&plan[i])) {
            extra++;
        }
    }
    size_t w = nchanged + extra;
    size_t j = nchanged;
    for (size_t i = nplan; i-- > 0 && w > 0;) {
        if (j > 0 && changed_idx[j - 1] == i) {
            changed_idx[--w] = i;
            j--;
        } else if (reported_secret_write(&plan[i])) {
            changed_idx[--w] = i;
            if (plan[i].key->flags & ESPOS_CFG_FLAG_RESTART_REQUIRED) {
                *restart = true;
            }
        }
    }
    return nchanged + extra;
}

static char *make_report(bool ok, bool dry_run, const espos_config_import_result_t *r,
                         const espos_config_plan_entry_t *plan, const size_t *changed_idx, size_t nchanged,
                         const problems_t *skipped, const problems_t *errors)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    bool built = true;
    if (ok) {
        cJSON *arr = cJSON_AddArrayToObject(root, "changed");
        built = arr != NULL;
        for (size_t i = 0; built && i < nchanged; i++) {
            char path[40];
            snprintf(path, sizeof(path), "%s.%s", plan[changed_idx[i]].ns->name, plan[changed_idx[i]].key->name);
            built = cJSON_AddItemToArray(arr, cJSON_CreateString(path));
        }
        built = built && add_problems(root, "skipped", "skipped_more", skipped) &&
                cJSON_AddBoolToObject(root, "restart_required", r->restart_required);
        if (built && dry_run) {
            built = cJSON_AddBoolToObject(root, "dry_run", true) != NULL;
        }
    } else {
        built = cJSON_AddStringToObject(root, "error", "validation") &&
                cJSON_AddStringToObject(root, "path", r->error_path) &&
                cJSON_AddStringToObject(root, "message", r->error_msg);
        if (built && errors) {
            built = add_problems(root, "errors", "errors_more", errors);
        }
    }
    /* A report missing part of its list would read as "nothing else was
     * wrong", so a short one is no report: the caller sends its fallback. */
    char *txt = built ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    return txt;
}

static char *make_conflict_report(const espos_config_import_result_t *r)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    bool built = cJSON_AddStringToObject(root, "error", "conflict") &&
                 cJSON_AddStringToObject(root, "path", r->error_path) &&
                 cJSON_AddStringToObject(root, "message", r->error_msg);
    char *txt = built ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    return txt;
}

/* Decode one JSON value into a plan entry. Blob bytes are malloc'ed into
 * *blob_store (caller frees). Returns false with msg on failure. */
static bool decode_value(const espos_cfg_key_t *k, const cJSON *jv, espos_cfg_value_t *out,
                         uint8_t **blob_store, char *msg, size_t msg_size)
{
    memset(out, 0, sizeof(*out));
    out->type = k->type;
    switch (k->type) {
    case ESPOS_CFG_TYPE_BOOL:
        if (!cJSON_IsBool(jv)) {
            snprintf(msg, msg_size, "expected boolean");
            return false;
        }
        out->v.b = cJSON_IsTrue(jv);
        break;
    case ESPOS_CFG_TYPE_INT: {
        if (!cJSON_IsNumber(jv)) {
            snprintf(msg, msg_size, "expected integer");
            return false;
        }
        double d = cJSON_GetNumberValue(jv);
        /* range check first (NaN fails both comparisons), then integrality */
        if (!(d >= -2147483648.0 && d <= 2147483647.0) || d != floor(d)) {
            snprintf(msg, msg_size, "expected 32-bit integer");
            return false;
        }
        out->v.i = (int32_t)d;
        break;
    }
    case ESPOS_CFG_TYPE_FLOAT:
        if (!cJSON_IsNumber(jv)) {
            snprintf(msg, msg_size, "expected number");
            return false;
        }
        out->v.f = (float)cJSON_GetNumberValue(jv);
        break;
    case ESPOS_CFG_TYPE_STRING:
        if (!cJSON_IsString(jv) || !jv->valuestring) {
            snprintf(msg, msg_size, "expected string");
            return false;
        }
        out->v.s = jv->valuestring;
        break;
    case ESPOS_CFG_TYPE_BLOB: {
        if (!cJSON_IsString(jv) || !jv->valuestring) {
            snprintf(msg, msg_size, "expected base64 string");
            return false;
        }
        size_t in_len = strlen(jv->valuestring);
        size_t cap = (in_len / 4 + 1) * 3;
        uint8_t *buf = malloc(cap ? cap : 1);
        if (!buf) {
            snprintf(msg, msg_size, "out of memory");
            return false;
        }
        size_t n = 0;
        if (espos_b64_decode(jv->valuestring, in_len, buf, cap, &n) != ESP_OK) {
            free(buf);
            snprintf(msg, msg_size, "invalid base64");
            return false;
        }
        *blob_store = buf;
        out->v.blob.p = buf;
        out->v.blob.len = n;
        break;
    }
    }
    return espos_config_validate(k, out, msg, msg_size);
}

/* JSON may carry U+0000 (raw, or as the \u0000 escape) but our values and
 * key names are C strings; refuse rather than silently truncate. Scans only
 * the parsed span so a NUL after the document stays tolerated. */
static bool json_has_nul(const char *p, const char *end)
{
    if (memchr(p, 0, (size_t)(end - p))) {
        return true;
    }
    for (; p + 1 < end; p++) {
        if (*p != '\\') {
            continue;
        }
        if (p[1] == 'u' && p + 5 < end && p[2] == '0' && p[3] == '0' && p[4] == '0' && p[5] == '0') {
            return true;
        }
        p++; /* skip the escaped char so "\\u0000" (a literal backslash) is not matched */
    }
    return false;
}

/* Duplicate keys in one document: the last one wins (cJSON keeps both), so a
 * key's earlier plan entry goes once a later one has decoded. Only then: in
 * skip_invalid mode a later value that fails is skipped, and must not take
 * the earlier valid one with it. `pending` says plan[*nplan] holds the new
 * entry, which moves down with the rest. */
static void drop_earlier(espos_config_plan_entry_t *plan, uint8_t **blobs, size_t *nplan, bool pending,
                         const espos_cfg_ns_t *nd, const espos_cfg_key_t *kd, bool expect)
{
    size_t total = *nplan + (pending ? 1 : 0);
    for (size_t i = 0; i < *nplan; i++) {
        if (plan[i].ns == nd && plan[i].key == kd && plan[i].expect == expect) {
            free(blobs[i]);
            memmove(&plan[i], &plan[i + 1], (total - i - 1) * sizeof(*plan));
            memmove(&blobs[i], &blobs[i + 1], (total - i - 1) * sizeof(*blobs));
            blobs[total - 1] = NULL;
            memset(&plan[total - 1], 0, sizeof(*plan));
            (*nplan)--;
            return;
        }
    }
}

esp_err_t espos_config_import_json_ex(const char *json, size_t json_len, const espos_config_import_opts_t *opts,
                                      espos_config_import_result_t *result, char **out_report_json)
{
    static const espos_config_import_opts_t strict = { 0 };
    if (!opts) {
        opts = &strict;
    }
    espos_config_import_result_t local = { 0 };
    if (!result) {
        result = &local;
    }
    memset(result, 0, sizeof(*result));
    if (out_report_json) {
        *out_report_json = NULL;
    }
    if (!json) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(json, json_len, &end, false);
    if (root && json_has_nul(json, end)) {
        cJSON_Delete(root);
        root = NULL;
    }
    if (root) {
        /* Only whitespace may follow the document. */
        for (const char *p = end; p < json + json_len; p++) {
            if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '\0') {
                cJSON_Delete(root);
                root = NULL;
                break;
            }
        }
    }
    if (!root) {
        set_error(result, "", NULL, "malformed JSON");
        if (out_report_json) {
            *out_report_json = make_report(false, false, result, NULL, NULL, 0, NULL, NULL);
        }
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    espos_config_plan_entry_t *plan = NULL;
    uint8_t **blobs = NULL;
    size_t *changed_idx = NULL;
    size_t nplan = 0;
    size_t leaves = 0;
    problems_t skipped = { 0 };
    problems_t errors = { 0 };

    if (!cJSON_IsObject(root)) {
        set_error(result, "", NULL, "expected object of namespaces");
        err = ESP_ERR_INVALID_ARG;
        goto out;
    }

    /* Upper bound on plan size: every JSON leaf. */
    for (cJSON *jns = root->child; jns; jns = jns->next) {
        bool exp = jns->string && strcmp(jns->string, "_expect") == 0;
        for (cJSON *jk = jns->child; cJSON_IsObject(jns) && jk; jk = jk->next) {
            leaves++;
            for (cJSON *jx = jk->child; exp && cJSON_IsObject(jk) && jx; jx = jx->next) {
                leaves++;
            }
        }
    }
    plan = calloc(leaves ? leaves : 1, sizeof(*plan));
    blobs = calloc(leaves ? leaves : 1, sizeof(*blobs));
    changed_idx = calloc(leaves ? leaves : 1, sizeof(*changed_idx));
    if (!plan || !blobs || !changed_idx) {
        err = ESP_ERR_NO_MEM;
        goto out;
    }

/* A problem the options let through is listed as skipped; any other refuses
 * the document, but checking goes on so the report names all of them. */
#define PROBLEM(skip, ns, key, msg)                    \
    do {                                               \
        if (skip) {                                    \
            problem_add(&skipped, (ns), (key), (msg)); \
        } else {                                       \
            if (errors.n == 0 && errors.more == 0) {   \
                set_error(result, (ns), (key), (msg)); \
            }                                          \
            problem_add(&errors, (ns), (key), (msg));  \
        }                                              \
    } while (0)

    bool stale_rev = false;
    /* Pass 1: validate everything, build the plan. Nothing is written yet. */
    for (cJSON *jns = root->child; jns; jns = jns->next) {
        const char *nsname = jns->string ? jns->string : "";
        if (strcmp(nsname, "_meta") == 0 || strcmp(nsname, "_rev") == 0) {
            continue; /* the file's origin; the revision GET /config?rev=1 adds */
        }
        if (strcmp(nsname, "_expect") == 0) {
            /* Preconditions are never skipped, whatever the mode: one left
             * out would let the write go through unchecked. */
            if (!cJSON_IsObject(jns)) {
                PROBLEM(false, nsname, NULL, "expected object of namespaces");
                continue;
            }
            /* Read first: a secret before it in the object needs it too. */
            bool have_rev = false;
            uint64_t since = 0;
            cJSON *jrev = cJSON_GetObjectItemCaseSensitive(jns, "_rev");
            if (jrev) {
                have_rev = cJSON_IsString(jrev) && espos_config_revision_parse(jrev->valuestring, &since);
                if (!have_rev) {
                    PROBLEM(false, "_expect._rev", NULL, "not a revision");
                } else if (!stale_rev) {
                    stale_rev = !espos_config_revision_issued(jrev->valuestring);
                }
            }
            for (cJSON *jx = jns->child; jx; jx = jx->next) {
                if (jx == jrev) {
                    continue;
                }
                char xns[40];
                snprintf(xns, sizeof(xns), "_expect.%s", jx->string ? jx->string : "");
                const espos_cfg_ns_t *nd = espos_config_find_ns(jx->string ? jx->string : "");
                if (!nd) {
                    PROBLEM(false, xns, NULL, "unknown namespace");
                    continue;
                }
                if (!cJSON_IsObject(jx)) {
                    PROBLEM(false, xns, NULL, "expected object of keys");
                    continue;
                }
                for (cJSON *jk = jx->child; jk; jk = jk->next) {
                    const char *kname = jk->string ? jk->string : "";
                    const espos_cfg_key_t *kd = espos_config_find_key(nd, kname);
                    if (!kd) {
                        PROBLEM(false, xns, kname, "unknown key");
                        continue;
                    }
                    espos_config_plan_entry_t *e = &plan[nplan];
                    if (kd->flags & ESPOS_CFG_FLAG_SECRET) {
                        /* An answer to "is it this?" would read the secret
                         * out one guess at a time: only "not written since"
                         * can be asked. */
                        if (!cJSON_IsString(jk) || strcmp(jk->valuestring, ESPOS_CONFIG_SECRET_SENTINEL) != 0) {
                            PROBLEM(false, xns, kname, "a secret cannot be a precondition");
                            continue;
                        }
                        if (!have_rev) {
                            PROBLEM(false, xns, kname, "an unchanged secret needs _expect._rev");
                            continue;
                        }
                        e->unchanged = true;
                        e->since = since;
                        e->ns = nd;
                        e->key = kd;
                        e->expect = true;
                        drop_earlier(plan, blobs, &nplan, true, nd, kd, true);
                        nplan++;
                        continue;
                    }
                    if (cJSON_IsNull(jk)) {
                        e->reset = true;
                    } else {
                        char msg[80];
                        if (!decode_value(kd, jk, &e->val, &blobs[nplan], msg, sizeof(msg))) {
                            free(blobs[nplan]);
                            blobs[nplan] = NULL;
                            memset(e, 0, sizeof(*e));
                            PROBLEM(false, xns, kname, msg);
                            continue;
                        }
                    }
                    e->ns = nd;
                    e->key = kd;
                    e->expect = true;
                    drop_earlier(plan, blobs, &nplan, true, nd, kd, true);
                    nplan++;
                }
            }
            continue;
        }
        const espos_cfg_ns_t *nd = espos_config_find_ns(nsname);
        if (!nd) {
            PROBLEM(opts->ignore_unknown, nsname, NULL, "unknown namespace");
            continue;
        }
        if (!cJSON_IsObject(jns)) {
            PROBLEM(opts->skip_invalid, nsname, NULL, "expected object of keys");
            continue;
        }
        for (cJSON *jk = jns->child; jk; jk = jk->next) {
            const char *kname = jk->string ? jk->string : "";
            const espos_cfg_key_t *kd = espos_config_find_key(nd, kname);
            if (!kd) {
                PROBLEM(opts->ignore_unknown, nsname, kname, "unknown key");
                continue;
            }
            if (kd->flags & ESPOS_CFG_FLAG_READ_ONLY) {
                /* Left untouched, like a secret echoed back as the sentinel.
                 * Rejecting instead would break the ordinary round trip: an
                 * export contains every key, and re-importing that file is
                 * exactly what "restore my settings" does. */
                continue;
            }
            espos_config_plan_entry_t *e = &plan[nplan];
            e->ns = nd;
            e->key = kd;
            if (cJSON_IsNull(jk)) {
                e->reset = true;
                drop_earlier(plan, blobs, &nplan, true, nd, kd, false);
                nplan++;
                continue;
            }
            if ((kd->flags & ESPOS_CFG_FLAG_SECRET) && cJSON_IsString(jk) && jk->valuestring &&
                strcmp(jk->valuestring, ESPOS_CONFIG_SECRET_SENTINEL) == 0) {
                memset(e, 0, sizeof(*e));
                drop_earlier(plan, blobs, &nplan, false, nd, kd, false);
                continue; /* redacted value echoed back: leave untouched */
            }
            char msg[80];
            if (!decode_value(kd, jk, &e->val, &blobs[nplan], msg, sizeof(msg))) {
                /* A blob that decoded but failed validation left its bytes
                 * in this slot, which the next key reuses. */
                free(blobs[nplan]);
                blobs[nplan] = NULL;
                memset(e, 0, sizeof(*e));
                PROBLEM(opts->skip_invalid, nsname, kname, msg);
                continue;
            }
            drop_earlier(plan, blobs, &nplan, true, nd, kd, false);
            nplan++;
        }
    }
#undef PROBLEM

    if (errors.n || errors.more) {
        err = ESP_ERR_INVALID_ARG;
        goto out;
    }
    /* A revision from another boot, or one never handed out, holds for
     * nothing, with or without a secret to check against it. */
    if (stale_rev) {
        err = ESP_ERR_INVALID_VERSION;
        set_error(result, "_expect", "_rev", "has changed");
        if (out_report_json) {
            *out_report_json = make_conflict_report(result);
        }
        goto out;
    }

    /* Pass 2: apply under one lock, or only work out what would change. */
    {
        size_t nchanged = 0;
        bool restart = false;
        size_t conflict = 0;
        err = opts->dry_run ? espos_config_preview_plan(plan, nplan, changed_idx, &nchanged, &restart, &conflict)
                            : espos_config_apply_plan(plan, nplan, changed_idx, &nchanged, &restart, &conflict);
        if (err == ESP_OK) {
            nchanged = report_secret_writes(plan, nplan, changed_idx, nchanged, &restart);
        }
        result->changed = nchanged;
        result->restart_required = restart;
        if (err == ESP_ERR_INVALID_VERSION) {
            set_error(result, plan[conflict].ns->name, plan[conflict].key->name, "has changed");
            if (out_report_json) {
                *out_report_json = make_conflict_report(result);
            }
        } else if (err != ESP_OK) {
            set_error(result, "", NULL, opts->dry_run ? "storage read failed" : "storage write failed");
            ESP_LOGE(TAG, "import: %s (%s)", opts->dry_run ? "dry run failed" : "partial write failure",
                     esp_err_to_name(err));
        } else if (out_report_json) {
            *out_report_json = make_report(true, opts->dry_run, result, plan, changed_idx, nchanged, &skipped, NULL);
        }
    }

out:
    if (err == ESP_ERR_INVALID_ARG && out_report_json && !*out_report_json) {
        *out_report_json =
            make_report(false, false, result, NULL, NULL, 0, NULL, (errors.n || errors.more) ? &errors : NULL);
    }
    if (blobs) {
        for (size_t i = 0; i < leaves; i++) {
            free(blobs[i]);
        }
    }
    free(blobs);
    free(plan);
    free(changed_idx);
    free(skipped.v);
    free(errors.v);
    cJSON_Delete(root);
    return err;
}

esp_err_t espos_config_import_json(const char *json, size_t json_len, bool ignore_unknown,
                                   espos_config_import_result_t *result, char **out_report_json)
{
    const espos_config_import_opts_t opts = { .ignore_unknown = ignore_unknown };
    return espos_config_import_json_ex(json, json_len, &opts, result, out_report_json);
}

/* ------------------------------------------------------------------ schema */

/* One key's JSON Schema property, the runtime twin of build_schema() in
 * tools/espos_gen_config.py. The two must agree: the UI has one renderer, and
 * a node's multiplier field has to look exactly like a compiled one. */
static cJSON *key_to_schema(const espos_cfg_key_t *k)
{
    cJSON *p = cJSON_CreateObject();
    if (!p) {
        return NULL;
    }
    cJSON_AddStringToObject(p, "title", k->title ? k->title : k->name);
    if (k->description && k->description[0]) {
        cJSON_AddStringToObject(p, "description", k->description);
    }
    switch (k->type) {
    case ESPOS_CFG_TYPE_BOOL:
        cJSON_AddStringToObject(p, "type", "boolean");
        cJSON_AddBoolToObject(p, "default", k->def.b);
        break;
    case ESPOS_CFG_TYPE_INT:
        cJSON_AddStringToObject(p, "type", "integer");
        cJSON_AddNumberToObject(p, "default", (double)k->def.i);
        if (k->min.i != INT32_MIN) {
            cJSON_AddNumberToObject(p, "minimum", (double)k->min.i);
        }
        if (k->max.i != INT32_MAX) {
            cJSON_AddNumberToObject(p, "maximum", (double)k->max.i);
        }
        break;
    case ESPOS_CFG_TYPE_FLOAT:
        cJSON_AddStringToObject(p, "type", "number");
        cJSON_AddNumberToObject(p, "default", float_for_json(k->def.f));
        if (k->has_min) {
            cJSON_AddNumberToObject(p, "minimum", float_for_json(k->min.f));
        }
        if (k->has_max) {
            cJSON_AddNumberToObject(p, "maximum", float_for_json(k->max.f));
        }
        break;
    case ESPOS_CFG_TYPE_STRING:
        cJSON_AddStringToObject(p, "type", "string");
        cJSON_AddStringToObject(p, "default", k->def.s ? k->def.s : "");
        cJSON_AddNumberToObject(p, "maxLength", (double)k->max_len);
        if (k->enum_values && k->enum_count) {
            cJSON *e = cJSON_AddArrayToObject(p, "enum");
            for (size_t i = 0; e && i < k->enum_count; i++) {
                cJSON_AddItemToArray(e, cJSON_CreateString(k->enum_values[i]));
            }
        }
        break;
    case ESPOS_CFG_TYPE_BLOB:
        cJSON_AddStringToObject(p, "type", "string");
        cJSON_AddStringToObject(p, "contentEncoding", "base64");
        cJSON_AddStringToObject(p, "x-espos-type", "blob");
        cJSON_AddNumberToObject(p, "x-espos-maxBytes", (double)k->max_len);
        cJSON_AddStringToObject(p, "default", "");
        break;
    }
    if (k->unit && k->unit[0]) {
        cJSON_AddStringToObject(p, "x-espos-unit", k->unit);
    }
    if (k->flags & ESPOS_CFG_FLAG_SECRET) {
        cJSON_AddBoolToObject(p, "writeOnly", true);
        cJSON_AddStringToObject(p, "format", "password");
        cJSON_AddBoolToObject(p, "x-espos-secret", true);
    }
    if (k->flags & ESPOS_CFG_FLAG_RESTART_REQUIRED) {
        cJSON_AddBoolToObject(p, "x-espos-restartRequired", true);
    }
    if (k->flags & ESPOS_CFG_FLAG_READ_ONLY) {
        cJSON_AddBoolToObject(p, "readOnly", true);
    }
    if (k->display.group && k->display.group[0]) {
        cJSON_AddStringToObject(p, "x-espos-group", k->display.group);
    }
    if (k->display.display_mul != 0.0f && k->display.display_mul != 1.0f) {
        cJSON_AddNumberToObject(p, "x-espos-displayMultiplier", float_for_json(k->display.display_mul));
    }
    if (k->display.display_off != 0.0f) {
        cJSON_AddNumberToObject(p, "x-espos-displayOffset", float_for_json(k->display.display_off));
    }
    if (k->display.table_columns && k->display.table_column_count) {
        cJSON_AddStringToObject(p, "x-espos-format", "table");
        cJSON *c = cJSON_AddArrayToObject(p, "x-espos-columns");
        for (size_t i = 0; c && i < k->display.table_column_count; i++) {
            cJSON_AddItemToArray(c, cJSON_CreateString(k->display.table_columns[i]));
        }
    }
    return p;
}

static cJSON *ns_to_schema(const espos_cfg_ns_t *nd)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return NULL;
    }
    cJSON_AddStringToObject(o, "type", "object");
    cJSON_AddStringToObject(o, "title", nd->title ? nd->title : nd->name);
    if (nd->description && nd->description[0]) {
        cJSON_AddStringToObject(o, "description", nd->description);
    }
    cJSON_AddNumberToObject(o, "x-espos-version", (double)nd->version);
    /* Marks the section as one a node put there: the UI can offer to forget
     * its stored values when the node is gone, which it must never offer for
     * a built-in. */
    cJSON_AddBoolToObject(o, "x-espos-runtime", true);
    cJSON *props = cJSON_AddObjectToObject(o, "properties");
    if (!props) {
        cJSON_Delete(o);
        return NULL;
    }
    for (size_t i = 0; i < nd->key_count; i++) {
        cJSON *p = key_to_schema(&nd->keys[i]);
        if (!p || !cJSON_AddItemToObject(props, nd->keys[i].name, p)) {
            cJSON_Delete(p);
            cJSON_Delete(o);
            return NULL;
        }
    }
    cJSON_AddBoolToObject(o, "additionalProperties", false);
    return o;
}

/* Compiled etag, hashed together with the generation counter. The merged
 * document is not rehashed: what a client needs is a value that changes
 * whenever the schema could have changed, and register/unregister is the only
 * way a runtime namespace appears or goes.
 *
 * With nothing registered the document IS the compiled one, so the compiled
 * ETag is served unchanged and a browser that cached it keeps its 304 —
 * including on a device where nodes were registered and then all removed
 * again, which is exactly the state the compiled schema describes. */
static void schema_etag(char out[ESPOS_CFG_ETAG_MAX])
{
    if (espos_config_runtime_ns_count() == 0) {
        snprintf(out, ESPOS_CFG_ETAG_MAX, "%s", espos_cfg_schema_etag);
        return;
    }
    uint32_t h = 5381;
    for (const char *p = espos_cfg_schema_etag; *p; p++) {
        h = h * 33u + (unsigned char)*p;
    }
    h = h * 33u + espos_config_generation();
    snprintf(out, ESPOS_CFG_ETAG_MAX, "%.8s-%08" PRIx32, espos_cfg_schema_etag, h);
}

void espos_config_schema_etag(char etag[ESPOS_CFG_ETAG_MAX])
{
    if (etag) {
        schema_etag(etag);
    }
}

esp_err_t espos_config_schema_json(char **out, char etag[ESPOS_CFG_ETAG_MAX])
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (etag) {
        schema_etag(etag);
    }
    /* Snapshot the runtime namespaces under the lock, then build outside it:
     * cJSON allocates, and holding the store lock across that would block
     * every getter for the length of a document build. The descriptors stay
     * valid because unregistering one is the caller's promise that nobody is
     * still using it. */
    espos_config_lock();
    size_t total = espos_config_ns_total_locked();
    size_t nrt = total > espos_cfg_namespace_count ? total - espos_cfg_namespace_count : 0;
    const espos_cfg_ns_t **rt = nrt ? calloc(nrt, sizeof(*rt)) : NULL;
    if (nrt && !rt) {
        espos_config_unlock();
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < nrt; i++) {
        rt[i] = espos_config_ns_at_locked(espos_cfg_namespace_count + i);
    }
    espos_config_unlock();

    if (nrt == 0) {
        /* The overwhelmingly common case: hand back the compiled text. */
        free(rt);
        char *copy = malloc(espos_cfg_schema_json_len + 1);
        if (!copy) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(copy, espos_cfg_schema_json, espos_cfg_schema_json_len + 1);
        *out = copy;
        return ESP_OK;
    }

    cJSON *root = cJSON_ParseWithLength(espos_cfg_schema_json, espos_cfg_schema_json_len);
    cJSON *props = root ? cJSON_GetObjectItemCaseSensitive(root, "properties") : NULL;
    if (!props || !cJSON_IsObject(props)) {
        cJSON_Delete(root);
        free(rt);
        ESP_LOGE(TAG, "compiled schema is not usable as a merge base");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < nrt; i++) {
        if (!rt[i]) {
            continue; /* unregistered between the snapshot and here */
        }
        cJSON *o = ns_to_schema(rt[i]);
        if (!o || !cJSON_AddItemToObject(props, rt[i]->name, o)) {
            cJSON_Delete(o);
            err = ESP_ERR_NO_MEM;
            break;
        }
    }
    free(rt);
    char *txt = err == ESP_OK ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return err;
    }
    if (!txt) {
        return ESP_ERR_NO_MEM;
    }
    *out = txt;
    return ESP_OK;
}
