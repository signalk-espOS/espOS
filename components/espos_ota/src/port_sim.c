/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host stand-in: downloads really happen (esp_http_client works on linux)
 * but nothing is written; the "flash" state is a few variables driven by
 * environment variables so the harness can test the policy:
 *   ESPOS_SIM_OTA_PENDING=1     boot as PENDING_VERIFY (rollback armed)
 *   ESPOS_SIM_OTA_PROJECT=name  project name the sim image "is" (default espos)
 *   ESPOS_SIM_OTA_KEY_FP=hex    signing-key fingerprint the sim image reports (16 hex)
 *   ESPOS_SIM_OTA_LAYOUT=name   ab (default), safeboot_app, safeboot_recovery or single
 *   ESPOS_SIM_OTA_APP=name      safeboot: project of the image in ota_0 ("" = none bootable)
 *   ESPOS_SIM_OTA_RECOVERY_KEY=bad  safeboot: the recovery is signed with another key
 *   ESPOS_SIM_OTA_APP_STATE=invalid safeboot: the bootloader gave up on the app in ota_0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_http_client.h"
#include "esp_log.h"

#include "espos_ota_manifest.h"
#include "ota_port.h"

static const char *TAG = "espos_ota";
static bool s_pending = false, s_init = false, s_rolled_back = false, s_invalidated = false;
static int s_reboots;
/* Process time of the last simulated reboot: a booted image's confirmation
 * window starts there, as uptime does on a device. */
static uint32_t s_booted_at;
static uint32_t process_s(void);
static espos_ota_layout_t s_layout = ESPOS_OTA_LAYOUT_AB;
/* A rejected signature is found only after the image was written, so in the
 * recovery it leaves ota_0 without a bootable app, as on a device; failures
 * before the first write (status, project, format) leave it alone. */
static bool s_app_overwritten;
/* Safeboot: ota_0 is whole but marked invalid, as after a rollback. */
static bool s_app_invalid;

static void init(void)
{
    if (s_init) {
        return;
    }
    s_init = true;
    const char *p = getenv("ESPOS_SIM_OTA_PENDING");
    s_pending = p && *p == '1';
    const char *l = getenv("ESPOS_SIM_OTA_LAYOUT");
    if (l && strcmp(l, "safeboot_app") == 0) {
        s_layout = ESPOS_OTA_LAYOUT_APP;
    } else if (l && strcmp(l, "safeboot_recovery") == 0) {
        s_layout = ESPOS_OTA_LAYOUT_RECOVERY;
    } else if (l && strcmp(l, "single") == 0) {
        s_layout = ESPOS_OTA_LAYOUT_SINGLE;
    }
    const char *as = getenv("ESPOS_SIM_OTA_APP_STATE");
    s_app_invalid = as && strcmp(as, "invalid") == 0;
}

void espos_ota_port_info(espos_ota_port_info_t *out)
{
    init();
    memset(out, 0, sizeof(*out));
    const char *v = getenv("ESPOS_SIM_OTA_VERSION");
    snprintf(out->version, sizeof(out->version), "%s", v && *v ? v : "0.6.0");
    const char *pn = getenv("ESPOS_SIM_OTA_PROJECT");
    snprintf(out->project, sizeof(out->project), "%s", pn && *pn ? pn : "espos");
    snprintf(out->idf, sizeof(out->idf), "sim");
    snprintf(out->slot, sizeof(out->slot), "%s", s_layout == ESPOS_OTA_LAYOUT_RECOVERY ? "factory" : "ota_0");
    const char *other = "";
    if (s_layout == ESPOS_OTA_LAYOUT_AB) {
        other = "ota_1";
    } else if (s_layout == ESPOS_OTA_LAYOUT_RECOVERY) {
        other = "ota_0";
    }
    snprintf(out->other_slot, sizeof(out->other_slot), "%s", other);
    snprintf(out->state, sizeof(out->state), "%s", s_invalidated ? "invalid" : s_pending ? "pending_verify"
                                                                                         : "valid");
    out->pending_verify = s_pending && !s_invalidated;
    out->rolled_back = s_rolled_back;
}

esp_err_t espos_ota_port_key_fp(char out[17])
{
    out[0] = '\0';
    const char *fp = getenv("ESPOS_SIM_OTA_KEY_FP");
    if (!fp || strlen(fp) != 16 || strspn(fp, "0123456789abcdef") != 16) {
        return ESP_ERR_NOT_FOUND;   /* only ever what the chip could report */
    }
    memcpy(out, fp, 17);
    return ESP_OK;
}

/* The sim "image format": first line "ESPOS-IMAGE <project> <version>".
 * On a refusal the client is closed and cleaned up. */
static esp_err_t sim_check_header(esp_http_client_handle_t c, const char *head, const char *expect_project,
                                  const char *expect_version, char *err_text, size_t err_size)
{
    char proj[32] = "", ver[32] = "";
    esp_err_t err = ESP_OK;
    if (sscanf(head, "ESPOS-IMAGE %31s %31s", proj, ver) != 2) {
        snprintf(err_text, err_size, "not a firmware image");
        err = ESP_ERR_INVALID_ARG;
    } else if (expect_project && *expect_project && strcmp(proj, expect_project) != 0) {
        snprintf(err_text, err_size, "image is '%s', this device runs '%s'", proj, expect_project);
        err = ESP_ERR_INVALID_ARG;
    } else if (expect_version && !espos_ota_version_same(ver, expect_version)) {
        snprintf(err_text, err_size, "image is version %s, not the confirmed %s", ver, expect_version);
        err = ESP_ERR_INVALID_VERSION;
    } else if (strstr(head, "BADSIG")) {
        /* consume the rest, then fail like esp_https_ota_finish would */
        char buf[1024];
        while (esp_http_client_read(c, buf, sizeof(buf)) > 0) {}
        if (s_layout == ESPOS_OTA_LAYOUT_RECOVERY) {
            s_app_overwritten = true;
        }
        snprintf(err_text, err_size, "image rejected: bad signature or corrupt (ESP_ERR_OTA_VALIDATE_FAILED)");
        err = ESP_ERR_INVALID_CRC;   /* stands in for ESP_ERR_OTA_VALIDATE_FAILED */
    }
    if (err != ESP_OK) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
    return err;
}

esp_err_t espos_ota_port_install(const char *url, bool allow_insecure, const char *expect_project,
                                 const char *expect_version, espos_ota_progress_cb_t cb, void *arg, char *err_text, size_t err_size)
{
    (void)allow_insecure;
    esp_http_client_config_t hc = { .url = url, .timeout_ms = 10000, .buffer_size = 2048 };
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    if (!c) {
        snprintf(err_text, err_size, "no client");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        snprintf(err_text, err_size, "connect failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(c);
        return err;
    }
    int64_t clen = esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        snprintf(err_text, err_size, "HTTP %d", status);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_FAIL;
    }
    char buf[1024];
    char head[128];
    size_t hlen = 0;
    size_t got = 0;
    bool checked = false;
    while (1) {
        int r = esp_http_client_read(c, buf, sizeof(buf));
        if (r < 0) {
            snprintf(err_text, err_size, "download failed");
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
            return ESP_FAIL;
        }
        if (r == 0) {
            break;
        }
        if (!checked) {
            /* The header may span reads: gather it up to its newline. */
            size_t take = (size_t)r < sizeof(head) - 1 - hlen ? (size_t)r : sizeof(head) - 1 - hlen;
            memcpy(head + hlen, buf, take);
            hlen += take;
            head[hlen] = '\0';
            if (strchr(head, '\n') || hlen == sizeof(head) - 1) {
                checked = true;
                err = sim_check_header(c, head, expect_project, expect_version, err_text, err_size);
                if (err != ESP_OK) {
                    return err;
                }
            }
        }
        got += (size_t)r;
        if (cb) {
            cb(got, clen > 0 ? (size_t)clen : 0, arg);
        }
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);   /* let the harness observe progress */
    }
    if (!checked) {
        head[hlen] = '\0';
        err = sim_check_header(c, head, expect_project, expect_version, err_text, err_size);
        if (err != ESP_OK) {
            return err;
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (clen > 0 && got != (size_t)clen) {
        snprintf(err_text, err_size, "incomplete image");
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_LOGI(TAG, "sim: image installed (%u bytes), boot partition switched", (unsigned)got);
    s_app_overwritten = false;
    s_app_invalid = false;   /* a fresh image, not yet judged by the bootloader */
    return ESP_OK;
}

esp_err_t espos_ota_port_peek_version(const char *url, bool allow_insecure, char version[32], char *err_text,
                                      size_t err_size)
{
    (void)allow_insecure;
    esp_http_client_config_t hc = { .url = url, .timeout_ms = 10000, .buffer_size = 2048 };
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    if (!c) {
        snprintf(err_text, err_size, "no client");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        snprintf(err_text, err_size, "connect failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(c);
        return err;
    }
    (void)esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    char head[128];
    size_t n = 0;
    while (status == 200 && n < sizeof(head) - 1 && !memchr(head, '\n', n)) {
        int r = esp_http_client_read(c, head + n, (int)(sizeof(head) - 1 - n));
        if (r <= 0) {
            break;
        }
        n += (size_t)r;
    }
    head[n] = '\0';
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (status != 200) {
        snprintf(err_text, err_size, "HTTP %d", status);
        return ESP_FAIL;
    }
    char proj[32], ver[32];
    if (sscanf(head, "ESPOS-IMAGE %31s %31s", proj, ver) != 2) {
        snprintf(err_text, err_size, "not a firmware image");
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(version, 32, "%s", ver);
    return ESP_OK;
}

esp_err_t espos_ota_port_fetch(const char *url, bool allow_insecure, size_t max, char **out, size_t *len, int *status)
{
    (void)allow_insecure;
    esp_http_client_config_t hc = { .url = url, .timeout_ms = 10000, .buffer_size = 2048 };
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    *out = NULL;
    *len = 0;
    *status = 0;
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        return err;
    }
    esp_http_client_fetch_headers(c);
    *status = esp_http_client_get_status_code(c);
    if (*status != 200) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_FAIL;
    }
    char *buf = malloc(max);
    size_t n = 0;
    while (buf && n + 1 < max) {
        int r = esp_http_client_read(c, buf + n, (int)(max - n - 1));
        if (r <= 0) {
            break;
        }
        n += (size_t)r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    buf[n] = '\0';
    *out = buf;
    *len = n;
    return ESP_OK;
}

espos_ota_layout_t espos_ota_port_layout(void)
{
    init();
    return s_layout;
}

bool espos_ota_port_app_bootable(void)
{
    init();
    return espos_ota_port_app_intact() && !s_app_invalid;
}

bool espos_ota_port_app_intact(void)
{
    const char *a = getenv("ESPOS_SIM_OTA_APP");
    return a && *a && !s_app_overwritten;
}

void espos_ota_port_app_project(char out[32])
{
    const char *a = getenv("ESPOS_SIM_OTA_APP");
    snprintf(out, 32, "%s", a ? a : "");
}

void espos_ota_port_app_id(char out[17])
{
    const char *a = getenv("ESPOS_SIM_OTA_APP");
    snprintf(out, 17, "%s", a && a[0] ? "51a0c0ffee51a0c0" : "");
}

esp_err_t espos_ota_port_recovery_ok(void)
{
    const char *k = getenv("ESPOS_SIM_OTA_RECOVERY_KEY");
    return k && strcmp(k, "bad") == 0 ? ESP_ERR_INVALID_VERSION : ESP_OK;
}

esp_err_t espos_ota_port_boot_recovery(void)
{
    init();
    if (s_layout != ESPOS_OTA_LAYOUT_APP) {
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGW(TAG, "sim: booting the recovery (reboot #%d)", ++s_reboots);
    s_booted_at = process_s();
    s_layout = ESPOS_OTA_LAYOUT_RECOVERY;
    return ESP_OK;
}

esp_err_t espos_ota_port_boot_app(void)
{
    init();
    if (s_layout != ESPOS_OTA_LAYOUT_RECOVERY) {
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGW(TAG, "sim: booting the app (reboot #%d)", ++s_reboots);
    s_booted_at = process_s();
    s_layout = ESPOS_OTA_LAYOUT_APP;
    if (s_app_invalid) {
        /* Booted again by hand: it starts over unconfirmed, as on a device. */
        s_app_invalid = false;
        s_invalidated = false;
        s_pending = true;
    }
    return ESP_OK;
}

esp_err_t espos_ota_port_mark_valid(void)
{
    init();
    ESP_LOGI(TAG, "sim: image marked valid");
    s_pending = false;
    return ESP_OK;
}

esp_err_t espos_ota_port_mark_invalid_and_reboot(void)
{
    init();
    ESP_LOGW(TAG, "sim: image marked invalid, rolling back (reboot #%d)", ++s_reboots);
    s_booted_at = process_s();
    s_invalidated = true;
    s_rolled_back = true;
    if (s_layout == ESPOS_OTA_LAYOUT_APP) {
        /* No older app: the bootloader starts the recovery. */
        s_layout = ESPOS_OTA_LAYOUT_RECOVERY;
        s_app_invalid = true;
        s_invalidated = false;
        s_pending = false;
    }
    return ESP_OK;
}

void espos_ota_port_reboot(void)
{
    ESP_LOGW(TAG, "sim: reboot #%d requested", ++s_reboots);
    s_booted_at = process_s();
}

static uint32_t process_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    static time_t base = -1;
    if (base < 0) {
        base = ts.tv_sec;
    }
    return (uint32_t)(ts.tv_sec - base);
}

uint32_t espos_ota_port_uptime_s(void)
{
    return process_s();
}

uint32_t espos_ota_port_since_boot_s(void)
{
    return process_s() - s_booted_at;
}
