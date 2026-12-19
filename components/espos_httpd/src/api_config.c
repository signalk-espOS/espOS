/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * /api/v1/config and /api/v1/config/schema
 */
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "espos_config.h"
#include "espos_config_desc.h"
#include "espos_httpd.h"
#include "espos_httpd_priv.h"

static const char *TAG = "espos_httpd";

static esp_err_t config_get(httpd_req_t *req)
{
    char ns[24] = { 0 };
    const char *only = NULL;
    bool want_rev = false;
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen > 0) {
        char q[128];
        if (qlen >= sizeof(q)) {
            return espos_httpd_send_error(req, "414 URI Too Long", "uri_too_long", "query string too long");
        }
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
            esp_err_t qerr = httpd_query_key_value(q, "ns", ns, sizeof(ns));
            if (qerr == ESP_OK) {
                only = ns;
            } else if (qerr != ESP_ERR_NOT_FOUND) {
                /* present but longer than any namespace can be */
                return espos_httpd_send_error(req, "404 Not Found", "unknown_namespace", "no such namespace");
            }
            char rv[4];
            want_rev = httpd_query_key_value(q, "rev", rv, sizeof(rv)) == ESP_OK && strcmp(rv, "1") == 0;
        }
    }
    /* Taken before the read: a write in between makes a later "_expect"
     * fail when it need not, never pass when it should not. */
    char rev[ESPOS_CONFIG_REVISION_LEN] = { 0 };
    if (want_rev && espos_config_revision(rev, sizeof(rev)) != ESP_OK) {
        return espos_httpd_send_error(req, "500 Internal Server Error", "export_failed", "no revision");
    }
    char *json = NULL;
    esp_err_t err = espos_config_export_json(only, false, &json);
    if (err == ESP_ERR_NOT_FOUND) {
        return espos_httpd_send_error(req, "404 Not Found", "unknown_namespace", "no such namespace");
    }
    if (err != ESP_OK || !json) {
        return espos_httpd_send_error(req, "500 Internal Server Error", "export_failed", esp_err_to_name(err));
    }
    if (want_rev && json[0] == '{') {
        /* {"_rev":"…", then the namespaces; "{}" has none to follow. */
        size_t n = strlen(json);
        char *with = malloc(n + sizeof(rev) + 16);
        if (!with) {
            free(json);
            return espos_httpd_send_error(req, "500 Internal Server Error", "export_failed", "out of memory");
        }
        bool empty = json[1] == '}';
        snprintf(with, n + sizeof(rev) + 16, "{\"_rev\":\"%s\"%s%s", rev, empty ? "" : ",", json + 1);
        free(json);
        json = with;
    }
    err = espos_httpd_send_json(req, NULL, json);
    free(json);
    return err;
}

/* ?mode=fit applies what this firmware accepts and lists the rest, for a
 * file another firmware wrote; ?dry_run=1 reports without writing. Returns
 * false after sending a 400 for a query it cannot read. */
static bool put_opts(httpd_req_t *req, espos_config_import_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0) {
        return true;
    }
    char q[64];
    if (qlen >= sizeof(q) || httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        espos_httpd_send_error(req, "400 Bad Request", "bad_request", "query string too long");
        return false;
    }
    char v[8];
    esp_err_t e = httpd_query_key_value(q, "mode", v, sizeof(v));
    if (e == ESP_OK && strcmp(v, "fit") == 0) {
        o->ignore_unknown = true;
        o->skip_invalid = true;
    } else if (e != ESP_ERR_NOT_FOUND && !(e == ESP_OK && strcmp(v, "strict") == 0)) {
        espos_httpd_send_error(req, "400 Bad Request", "bad_request", "mode is strict or fit");
        return false;
    }
    e = httpd_query_key_value(q, "dry_run", v, sizeof(v));
    if (e == ESP_OK && (strcmp(v, "1") == 0 || strcmp(v, "true") == 0)) {
        o->dry_run = true;
    } else if (e != ESP_ERR_NOT_FOUND && !(e == ESP_OK && (strcmp(v, "0") == 0 || strcmp(v, "false") == 0))) {
        espos_httpd_send_error(req, "400 Bad Request", "bad_request", "dry_run is 1 or 0");
        return false;
    }
    return true;
}

static esp_err_t config_put(httpd_req_t *req)
{
    if (!espos_httpd_require_json(req)) {
        return ESP_OK;
    }
    espos_config_import_opts_t opts;
    if (!put_opts(req, &opts)) {
        return ESP_OK;
    }
    if (espos_httpd_restart_pending()) {
        return espos_httpd_send_error(req, "503 Service Unavailable", "restarting", "device is restarting");
    }
    char *body = NULL;
    size_t len = 0;
    esp_err_t err = espos_httpd_read_body(req, &body, &len);
    if (err != ESP_OK) {
        return ESP_FAIL;
    }
    espos_config_import_result_t res;
    char *report = NULL;
    err = espos_config_import_json_ex(body, len, &opts, &res, &report);
    free(body);
    if (err == ESP_OK) {
        if (!opts.dry_run) {
            ESP_LOGI(TAG, "config updated: %u key(s) changed%s", (unsigned)res.changed,
                     res.restart_required ? " (restart required)" : "");
        }
        if (report) {
            err = espos_httpd_send_json(req, NULL, report);
        } else if (opts.dry_run || opts.ignore_unknown || opts.skip_invalid) {
            /* Out of memory for the report alone. A preview or a list of
             * skipped keys that reads as empty would be a lie. */
            err = espos_httpd_send_error(req, "500 Internal Server Error", "no_mem",
                                         opts.dry_run ? "no memory for the report"
                                                      : "applied, but no memory for the report");
        } else {
            err = espos_httpd_send_json(req, NULL, "{\"changed\":[],\"skipped\":[],\"restart_required\":false}");
        }
    } else if (err == ESP_ERR_INVALID_VERSION) {
        /* A "_expect" precondition no longer holds: another client changed
         * the setting since this one read it, and nothing was written. */
        ESP_LOGW(TAG, "config refused: %s %s", res.error_path, res.error_msg);
        err = espos_httpd_send_json(req, "409 Conflict",
                                    report ? report : "{\"error\":\"conflict\",\"path\":\"\",\"message\":\"has changed\"}");
    } else if (err == ESP_ERR_INVALID_ARG) {
        ESP_LOGW(TAG, "config rejected: %s: %s", res.error_path, res.error_msg);
        err = espos_httpd_send_json(req, "400 Bad Request",
                                    report ? report : "{\"error\":\"validation\",\"path\":\"\",\"message\":\"invalid\"}");
    } else {
        err = espos_httpd_send_error(req, "500 Internal Server Error", opts.dry_run ? "read_failed" : "write_failed",
                                     esp_err_to_name(err));
    }
    free(report);
    return err;
}

static esp_err_t schema_get(httpd_req_t *req)
{
    /* Not espos_cfg_schema_json any more: a graph node that registered its
     * own namespace has a section in the document too, and the ETag moves
     * with it so a browser holding the previous schema revalidates instead of
     * rendering a form without the node's settings. */
    char raw[ESPOS_CFG_ETAG_MAX];
    espos_config_schema_etag(raw);
    char etag[ESPOS_CFG_ETAG_MAX + 4];
    snprintf(etag, sizeof(etag), "\"%s\"", raw);
    char inm[sizeof(etag)];
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK &&
        strcmp(inm, etag) == 0) {
        httpd_resp_set_status(req, "304 Not Modified");
        httpd_resp_set_hdr(req, "ETag", etag);
        return httpd_resp_send(req, NULL, 0);
    }
    if (espos_config_runtime_ns_count() == 0) {
        /* No runtime namespace: the document is the compiled text, so send
         * it straight from flash. A heap copy needs one contiguous block the
         * size of the schema (tens of KB), which a classic ESP32 without
         * PSRAM often does not have. */
        httpd_resp_set_type(req, "application/schema+json");
        httpd_resp_set_hdr(req, "ETag", etag);
        httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
        return httpd_resp_send(req, espos_cfg_schema_json, (ssize_t)espos_cfg_schema_json_len);
    }
    char *json = NULL;
    esp_err_t err = espos_config_schema_json(&json, NULL);
    if (err != ESP_OK || !json) {
        free(json);
        return espos_httpd_send_error(req, "500 Internal Server Error", "schema_failed",
                                      esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "application/schema+json");
    httpd_resp_set_hdr(req, "ETag", etag);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

esp_err_t espos_httpd_register_config_api(void)
{
    static const httpd_uri_t uris[] = {
        { .uri = "/api/v1/config/schema", .method = HTTP_GET, .handler = schema_get },
        { .uri = "/api/v1/config", .method = HTTP_GET, .handler = config_get },
        { .uri = "/api/v1/config", .method = HTTP_PUT, .handler = config_put },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        esp_err_t err = espos_httpd_register_ex(&uris[i], ESPOS_HTTPD_PROTECTED);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
