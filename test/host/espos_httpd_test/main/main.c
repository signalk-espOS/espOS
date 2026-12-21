/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host harness: config store on emulated NVS + real REST server. The port
 * comes from ESPOS_TEST_PORT (default 18080). run_test.py drives it.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_private/partition_linux.h"
#include "nvs_flash.h"

#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_config_backend.h"
#include "espos_httpd.h"
#include "espos_httpd_sse.h"
#include "espos_net.h"
#include "espos_wifi.h"
#include "espos_wifi_priv.h"
#include "espos_sk.h"
#include "espos_ota.h"
#include "espos_power.h"

static const char *TAG = "harness";
static volatile sig_atomic_t s_terminate;

static void on_sigterm(int sig)
{
    (void)sig;
    s_terminate = 1;
}

/* Remove the emulated-flash temp file. Runs on esp_restart() (shutdown
 * handler) and on SIGTERM from the runner. */
static void cleanup_flash_file(void)
{
    esp_partition_get_file_mmap_ctrl_input()->remove_dump = true;
    esp_partition_file_munmap();
}

static void on_change(const char *ns, const char *key, void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "config changed: %s.%s", ns, key);
}

/* ---- M7 probe: subscribe to a few families and expose what arrives ---- */
#include "freertos/semphr.h"
#include "espos_httpd.h"
#include "espos_sk_parse.h"
#include "espos_sk_http.h"
#include "cJSON.h"

typedef struct {
    char path[96];
    char value[256];
    char meta[256];
    char src[32];
} rx_t;
static rx_t s_rx[64];
static size_t s_rx_n, s_rx_total;
static SemaphoreHandle_t s_rx_lock;
static char s_put_result[256] = "";

static void on_update(const espos_sk_update_t *u, void *arg)
{
    (void)arg;
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    s_rx_total++;
    if (s_rx_n < 64) {
        rx_t *r = &s_rx[s_rx_n++];
        snprintf(r->path, sizeof(r->path), "%s", u->path);
        snprintf(r->value, sizeof(r->value), "%s", u->value_json ? u->value_json : "");
        snprintf(r->meta, sizeof(r->meta), "%s", u->meta_json ? u->meta_json : "");
        snprintf(r->src, sizeof(r->src), "%s", u->source ? u->source : "");
    }
    xSemaphoreGive(s_rx_lock);
}

static esp_err_t rx_get(httpd_req_t *req)
{
    char *out = malloc(64 * 700 + 64);
    if (!out) {
        return espos_httpd_send_error(req, "500 Internal Server Error", "no_mem", "");
    }
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    int n = snprintf(out, 64, "{\"count\":%u,\"items\":[", (unsigned)s_rx_total);
    for (size_t i = 0; i < s_rx_n; i++) {
        n += snprintf(out + n, 700, "%s{\"path\":\"%s\",\"value\":%s,\"meta\":%s,\"source\":\"%s\"}", i ? "," : "",
                      s_rx[i].path, s_rx[i].value[0] ? s_rx[i].value : "null", s_rx[i].meta[0] ? s_rx[i].meta : "null", s_rx[i].src);
    }
    snprintf(out + n, 8, "]}");
    xSemaphoreGive(s_rx_lock);
    esp_err_t r = espos_httpd_send_json(req, NULL, out);
    free(out);
    return r;
}

static esp_err_t rx_clear(httpd_req_t *req)
{
    xSemaphoreTake(s_rx_lock, portMAX_DELAY);
    s_rx_n = 0;
    s_rx_total = 0;
    xSemaphoreGive(s_rx_lock);
    return espos_httpd_send_json(req, NULL, "{\"status\":\"cleared\"}");
}

static int s_sub_handles[8];
static int s_sub_n;

/* POST {"pattern":"navigation.*","period_ms":500} → subscribe; {"unsubscribe":<handle>} */
static esp_err_t sub_post(httpd_req_t *req)
{
    char *body = NULL;
    size_t len = 0;
    if (espos_httpd_read_body(req, &body, &len) != ESP_OK) {
        return ESP_FAIL;
    }
    cJSON *j = cJSON_ParseWithLength(body, len);
    free(body);
    const cJSON *pat = cJSON_GetObjectItem(j, "pattern");
    const cJSON *per = cJSON_GetObjectItem(j, "period_ms");
    const cJSON *un = cJSON_GetObjectItem(j, "unsubscribe");
    char out[64];
    if (cJSON_IsNumber(un)) {
        esp_err_t e = espos_sk_unsubscribe(un->valueint);
        snprintf(out, sizeof(out), "{\"result\":\"%s\"}", esp_err_to_name(e));
    } else if (cJSON_IsString(pat)) {
        int h = espos_sk_subscribe(pat->valuestring, cJSON_IsNumber(per) ? (uint32_t)per->valuedouble : 0, on_update, NULL);
        if (h > 0 && s_sub_n < 8) {
            s_sub_handles[s_sub_n++] = h;
        }
        snprintf(out, sizeof(out), "{\"handle\":%d}", h);
    } else {
        cJSON_Delete(j);
        return espos_httpd_send_error(req, "400 Bad Request", "validation", "pattern or unsubscribe");
    }
    cJSON_Delete(j);
    return espos_httpd_send_json(req, NULL, out);
}

static void on_put_result(const char *request_id, const char *state, int status_code, const char *message, void *arg)
{
    (void)arg;
    snprintf(s_put_result, sizeof(s_put_result), "{\"request_id\":\"%s\",\"state\":\"%s\",\"status_code\":%d,\"message\":\"%s\"}",
             request_id, state, status_code, message);
}

/* POST {"path":..,"value":<json>} → espos_sk_put; {"raw": "<frame>"} → send_raw */
static esp_err_t put_post(httpd_req_t *req)
{
    char *body = NULL;
    size_t len = 0;
    if (espos_httpd_read_body(req, &body, &len) != ESP_OK) {
        return ESP_FAIL;
    }
    cJSON *j = cJSON_ParseWithLength(body, len);
    free(body);
    const cJSON *path = cJSON_GetObjectItem(j, "path");
    const cJSON *val = cJSON_GetObjectItem(j, "value");
    const cJSON *raw = cJSON_GetObjectItem(j, "raw");
    esp_err_t e;
    if (cJSON_IsString(raw)) {
        e = espos_sk_send_raw(raw->valuestring);
    } else if (cJSON_IsString(path) && val) {
        char *v = cJSON_PrintUnformatted(val);
        s_put_result[0] = '\0';
        e = espos_sk_put(path->valuestring, v, on_put_result, NULL);
        free(v);
    } else {
        cJSON_Delete(j);
        return espos_httpd_send_error(req, "400 Bad Request", "validation", "path+value or raw");
    }
    cJSON_Delete(j);
    char out[64];
    snprintf(out, sizeof(out), "{\"result\":\"%s\"}", esp_err_to_name(e));
    return espos_httpd_send_json(req, e == ESP_OK ? NULL : "409 Conflict", out);
}

static esp_err_t put_result_get(httpd_req_t *req)
{
    return espos_httpd_send_json(req, NULL, s_put_result[0] ? s_put_result : "null");
}

/* ---- HTTP helper probe: espos_sk_http_* against MockSignalK ----
 *
 * POST {"op":"get"|"put"|"post"|"delete","path":"/signalk"[,"json":"{…}","max_body":N,"timeout_ms":N,"no_auth":true,"no_report":true]}
 *      → {"err":"ESP_OK","status":200,"len":123,"truncated":false,"body":"…"}
 * POST {"op":"value"|"meta","path":"navigation.speedOverGround"} → {"err":…,"json":<value or null>}
 * POST {"op":"url"|"ws_url","path":"/x"}                          → {"err":…,"url":"…"}
 *
 * Blocks the httpd task for the whole request, which is fine in a harness
 * and exactly what espos_sk_http.h tells an application not to do. */
static esp_err_t http_probe_post(httpd_req_t *req)
{
    char *body = NULL;
    size_t len = 0;
    if (espos_httpd_read_body(req, &body, &len) != ESP_OK) {
        return ESP_FAIL;
    }
    cJSON *j = cJSON_ParseWithLength(body, len);
    free(body);
    const cJSON *op = cJSON_GetObjectItem(j, "op");
    const cJSON *path = cJSON_GetObjectItem(j, "path");
    if (!cJSON_IsString(op) || !cJSON_IsString(path)) {
        cJSON_Delete(j);
        return espos_httpd_send_error(req, "400 Bad Request", "validation", "op and path");
    }
    const char *o = op->valuestring;
    const char *p = path->valuestring;
    cJSON *out = cJSON_CreateObject();
    if (strcmp(o, "url") == 0 || strcmp(o, "ws_url") == 0) {
        char url[ESPOS_SK_URL_MAX];
        esp_err_t e = strcmp(o, "url") == 0 ? espos_sk_url(p, url, sizeof(url)) : espos_sk_ws_url(p, url, sizeof(url));
        cJSON_AddStringToObject(out, "err", esp_err_to_name(e));
        cJSON_AddStringToObject(out, "url", e == ESP_OK ? url : "");
    } else if (strcmp(o, "value") == 0 || strcmp(o, "meta") == 0) {
        char *js = NULL;
        esp_err_t e = strcmp(o, "value") == 0 ? espos_sk_get_value(p, &js) : espos_sk_get_meta(p, &js);
        cJSON_AddStringToObject(out, "err", esp_err_to_name(e));
        if (js) {
            cJSON_AddRawToObject(out, "json", js);
        } else {
            cJSON_AddNullToObject(out, "json");
        }
        free(js);
    } else {
        const cJSON *json = cJSON_GetObjectItem(j, "json");
        const cJSON *mb = cJSON_GetObjectItem(j, "max_body");
        const cJSON *tm = cJSON_GetObjectItem(j, "timeout_ms");
        espos_sk_http_opts_t opts = {
            .max_body = cJSON_IsNumber(mb) ? (size_t)mb->valuedouble : 0,
            .timeout_ms = cJSON_IsNumber(tm) ? (uint32_t)tm->valuedouble : 0,
            .no_auth = cJSON_IsTrue(cJSON_GetObjectItem(j, "no_auth")),
            .no_report_unauthorized = cJSON_IsTrue(cJSON_GetObjectItem(j, "no_report")),
        };
        const char *jb = cJSON_IsString(json) ? json->valuestring : NULL;
        espos_sk_http_resp_t r;
        esp_err_t e;
        if (strcmp(o, "get") == 0) {
            e = espos_sk_http_get(p, &opts, &r);
        } else if (strcmp(o, "put") == 0) {
            e = espos_sk_http_put(p, jb, &opts, &r);
        } else if (strcmp(o, "post") == 0) {
            e = espos_sk_http_post(p, jb, &opts, &r);
        } else if (strcmp(o, "delete") == 0) {
            e = espos_sk_http_delete(p, &opts, &r);
        } else {
            cJSON_Delete(out);
            cJSON_Delete(j);
            return espos_httpd_send_error(req, "400 Bad Request", "validation", "op");
        }
        cJSON_AddStringToObject(out, "err", esp_err_to_name(e));
        cJSON_AddNumberToObject(out, "status", r.status);
        cJSON_AddNumberToObject(out, "len", (double)r.len);
        cJSON_AddBoolToObject(out, "truncated", r.truncated);
        cJSON_AddStringToObject(out, "body", r.body ? r.body : "");
        espos_sk_http_resp_free(&r);
    }
    cJSON_Delete(j);
    char *txt = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!txt) {
        return espos_httpd_send_error(req, "500 Internal Server Error", "no_mem", "");
    }
    esp_err_t rc = espos_httpd_send_json(req, NULL, txt);
    free(txt);
    return rc;
}

/* The on-connect table is a fixed array, and overflowing it used to be
 * invisible: the component that missed a slot still answered its REST
 * endpoint and still published later changes, so only the snapshot a fresh
 * SSE client gets was missing. Found on a BLE gateway, where six components
 * competed for four slots and the BLE hello was the one that lost. These
 * register more callbacks than the old ceiling to prove the limit is now a
 * configured number rather than a hard-coded 4, and that going past it is
 * reported rather than swallowed. */
static void sse_probe_cb(int client, void *arg)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "{\"n\":%d}", (int)(intptr_t)arg);
    espos_httpd_sse_send(client, "probe", buf);
}

static int s_sse_cb_registered;
static int s_sse_cb_rejected;

static void harness_sse_probe_init(void)
{
    /* Fill whatever espOS's own components left, plus one, so the last one
     * must be refused and must say so rather than looking like a heap
     * problem. This runs last on purpose: it is the position a consumer
     * firmware's own publisher is in, which is exactly where the BLE gateway
     * lost its slot. */
    for (int i = 0; i < CONFIG_ESPOS_HTTPD_SSE_MAX_CONNECT_CBS + 1; i++) {
        esp_err_t err = espos_httpd_sse_on_connect(sse_probe_cb, (void *)(intptr_t)i);
        if (err == ESP_OK) {
            s_sse_cb_registered++;
        } else {
            s_sse_cb_rejected++;
        }
    }
}

static esp_err_t sse_probe_get(httpd_req_t *req)
{
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"limit\":%d,\"registered\":%d,\"rejected\":%d}",
             CONFIG_ESPOS_HTTPD_SSE_MAX_CONNECT_CBS, s_sse_cb_registered, s_sse_cb_rejected);
    return espos_httpd_send_json(req, NULL, buf);
}

/* ---- Co-processor hook: the strong override of espos_httpd's weak stub ----
 *
 * On linux espos_wifi compiles its no-co-processor branch, so without this the
 * stub is all that links and hardware.coprocessor can never be seen on the
 * host. Defining the hook here covers the JSON shape and, more to the point,
 * that a strong definition in another component beats the weak one -- the
 * override espos_time's wallclock hook got wrong (#49).
 *
 * Silent until the runner sets a report, so a harness that never asks still
 * has no "hardware" object at all. The setter and the hook both run on the
 * httpd task, which serves one request at a time, so there is nothing to lock.
 *
 * POST {"version":"..","host_version":"..","target":"..","stale":bool} → report it
 * DELETE                                                               → report nothing */
static espos_httpd_coproc_t s_cp;
static bool s_cp_set;

bool espos_httpd_coprocessor_hook(espos_httpd_coproc_t *out)
{
    if (!out || !s_cp_set) {
        return false;
    }
    *out = s_cp;
    return true;
}

static void copy_field(char *dst, const cJSON *j, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(j, key);
    snprintf(dst, ESPOS_HTTPD_COPROC_STRING_MAX, "%s", cJSON_IsString(v) ? v->valuestring : "");
}

static esp_err_t coproc_post(httpd_req_t *req)
{
    char *body = NULL;
    size_t len = 0;
    if (espos_httpd_read_body(req, &body, &len) != ESP_OK) {
        return ESP_FAIL;
    }
    cJSON *j = cJSON_ParseWithLength(body, len);
    free(body);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        return espos_httpd_send_error(req, "400 Bad Request", "validation", "object");
    }
    copy_field(s_cp.version, j, "version");
    copy_field(s_cp.host_version, j, "host_version");
    copy_field(s_cp.target, j, "target");
    s_cp.stale = cJSON_IsTrue(cJSON_GetObjectItem(j, "stale"));
    s_cp_set = true;
    cJSON_Delete(j);
    return espos_httpd_send_json(req, NULL, "{\"status\":\"set\"}");
}

static esp_err_t coproc_clear(httpd_req_t *req)
{
    s_cp_set = false;
    return espos_httpd_send_json(req, NULL, "{\"status\":\"cleared\"}");
}

/* The NVS store, with reads of httpd.api_key failing on request, so a test
 * can see the auth reload keep the loaded key and retry (AuthTests). */
static espos_config_backend_t s_faulty_nvs;
static volatile bool s_fail_key_read;
static volatile bool s_fail_pin_read; /* wifi.bssid0, for WifiTests */

static esp_err_t faulty_get(void *ctx, espos_config_bh_t h, const char *key, espos_cfg_type_t type, void *buf,
                            size_t *len)
{
    if (s_fail_key_read && strcmp(key, ESPOS_CFG_HTTPD_API_KEY) == 0) {
        return ESP_FAIL;
    }
    if (s_fail_pin_read && strcmp(key, ESPOS_CFG_WIFI_BSSID0) == 0) {
        return ESP_FAIL;
    }
    return espos_config_backend_nvs()->get(ctx, h, key, type, buf, len);
}

/* `?pin`: wifi.bssid0 instead; the URI handler table is full. */
static esp_err_t fail_key_post(httpd_req_t *req)
{
    if (strstr(req->uri, "?pin")) {
        s_fail_pin_read = true;
        return espos_httpd_send_json(req, NULL, "{\"status\":\"failing\"}");
    }
    s_fail_key_read = true;
    return espos_httpd_send_json(req, NULL, "{\"status\":\"failing\"}");
}

static esp_err_t fail_key_clear(httpd_req_t *req)
{
    if (strstr(req->uri, "?pin")) {
        s_fail_pin_read = false;
        return espos_httpd_send_json(req, NULL, "{\"status\":\"cleared\"}");
    }
    s_fail_key_read = false;
    return espos_httpd_send_json(req, NULL, "{\"status\":\"cleared\"}");
}

/* port_sim.c's count of band scans; the hooks come from espos_wifi_priv.h. */
extern int espos_wifi_sim_band_scans;

/* Start the band check's scan, or end it, as the device port does from its
 * timer and its SCAN_DONE. GET answers how many scans the port started. */
static esp_err_t band_scan_post(httpd_req_t *req)
{
    char q[16] = { 0 };
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && strcmp(q, "end") == 0) {
        espos_wifi_band_scan_end();
    } else {
        espos_wifi_request_band(false);
    }
    return espos_httpd_send_json(req, NULL, "{\"status\":\"ok\"}");
}

static esp_err_t band_scan_get(httpd_req_t *req)
{
    char out[32];
    snprintf(out, sizeof(out), "{\"started\":%d}", espos_wifi_sim_band_scans);
    return espos_httpd_send_json(req, NULL, out);
}

static void harness_sk_inbound_init(void)
{
    s_rx_lock = xSemaphoreCreateMutex();
    harness_sse_probe_init();
    static const httpd_uri_t uris[] = {
        { .uri = "/__harness/sk/rx", .method = HTTP_GET, .handler = rx_get },
        { .uri = "/__harness/sk/rx", .method = HTTP_DELETE, .handler = rx_clear },
        { .uri = "/__harness/sk/sub", .method = HTTP_POST, .handler = sub_post },
        { .uri = "/__harness/sk/put", .method = HTTP_POST, .handler = put_post },
        { .uri = "/__harness/sk/put", .method = HTTP_GET, .handler = put_result_get },
        { .uri = "/__harness/sk/http", .method = HTTP_POST, .handler = http_probe_post },
        { .uri = "/__harness/sse/cbs", .method = HTTP_GET, .handler = sse_probe_get },
        { .uri = "/__harness/coproc", .method = HTTP_POST, .handler = coproc_post },
        { .uri = "/__harness/coproc", .method = HTTP_DELETE, .handler = coproc_clear },
        { .uri = "/__harness/wifi/band_scan", .method = HTTP_POST, .handler = band_scan_post },
        { .uri = "/__harness/wifi/band_scan", .method = HTTP_GET, .handler = band_scan_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ESP_ERROR_CHECK(espos_httpd_register(&uris[i]));
    }
    /* Public: while the key cannot be read, nothing protected answers. */
    static const httpd_uri_t fault_uris[] = {
        { .uri = "/__harness/config/fail_key", .method = HTTP_POST, .handler = fail_key_post },
        { .uri = "/__harness/config/fail_key", .method = HTTP_DELETE, .handler = fail_key_clear },
    };
    for (size_t i = 0; i < sizeof(fault_uris) / sizeof(fault_uris[0]); i++) {
        ESP_ERROR_CHECK(espos_httpd_register_ex(&fault_uris[i], ESPOS_HTTPD_PUBLIC));
    }
}

void app_main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0); /* the runner reads us through a pipe */
    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);
    /* A write to a socket whose peer went away raises SIGPIPE on Linux (no
     * such thing on lwIP); without this the harness dies silently the first
     * time an SSE client disconnects. */
    signal(SIGPIPE, SIG_IGN);
    esp_register_shutdown_handler(cleanup_flash_file);
    const char *port_env = getenv("ESPOS_TEST_PORT");
    int port = port_env ? atoi(port_env) : 18080;
    if (getenv("ESPOS_TEST_FRESH")) {
        (void)nvs_flash_erase_partition("nvs");
    }
    /* The key unreadable from the start: the server must come up closed. */
    s_fail_key_read = getenv("ESPOS_SIM_FAIL_KEY") != NULL;
    s_faulty_nvs = *espos_config_backend_nvs();
    s_faulty_nvs.get = faulty_get;
    ESP_ERROR_CHECK(espos_config_init(&s_faulty_nvs, NULL));
    ESP_ERROR_CHECK(espos_config_subscribe(on_change, NULL));
    /* The harness overrides the configured port so the runner can pick one. */
    ESP_ERROR_CHECK(espos_config_set_i32(ESPOS_CFG_NS_HTTPD, ESPOS_CFG_HTTPD_PORT, port));
    ESP_ERROR_CHECK(espos_httpd_start());
    ESP_ERROR_CHECK(espos_net_start());  /* the seam the simulated station reports into; hostname, id, /net */
    ESP_ERROR_CHECK(espos_wifi_start()); /* simulated driver on the host, see port_sim.c */
    ESP_ERROR_CHECK(espos_sk_start());   /* real HTTP; servers from ESPOS_SIM_SK_SERVERS */
    ESP_ERROR_CHECK(espos_ota_start());  /* sim port: downloads counted, no flash */
    ESP_ERROR_CHECK(espos_power_start()); /* sim port: never a timer wake, and a sleep is refused */
    harness_sk_inbound_init();           /* subscriptions, PUT and HTTP-helper probe endpoints */
    /* Announce readiness with a raw write loop: stdio gives up on EINTR
     * (which the simulator's tick signals can cause) and would silently drop
     * the line. */
    char ready[64];
    int n = snprintf(ready, sizeof(ready), "ESPOS_HARNESS_READY port=%d\n", port);
    fflush(stdout);
    for (int off = 0; off < n;) {
        ssize_t w = write(STDOUT_FILENO, ready + off, (size_t)(n - off));
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            break;
        }
        off += (int)w;
    }
    while (!s_terminate) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    cleanup_flash_file();
    exit(0);
}
