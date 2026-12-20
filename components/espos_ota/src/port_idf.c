/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "esp_app_desc.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_image_format.h"
#include "esp_partition.h"
#include "esp_secure_boot.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espos_net.h"
#include "espos_ota_manifest.h"
#include "ota_port.h"

static const char *TAG = "espos_ota";

static const char *state_name(esp_ota_img_states_t s)
{
    switch (s) {
    case ESP_OTA_IMG_NEW: return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
    case ESP_OTA_IMG_VALID: return "valid";
    case ESP_OTA_IMG_INVALID: return "invalid";
    case ESP_OTA_IMG_ABORTED: return "aborted";
    default: return "undefined";
    }
}

void espos_ota_port_info(espos_ota_port_info_t *out)
{
    memset(out, 0, sizeof(*out));
    const esp_app_desc_t *d = esp_app_get_description();
    snprintf(out->version, sizeof(out->version), "%s", d->version);
    snprintf(out->project, sizeof(out->project), "%s", d->project_name);
    snprintf(out->idf, sizeof(out->idf), "%s", d->idf_ver);
    snprintf(out->date, sizeof(out->date), "%s", d->date);
    snprintf(out->time, sizeof(out->time), "%s", d->time);
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next == run) {
        /* The safeboot app: its one OTA slot is the one it runs from, and the
         * slot that takes part in an update is the recovery's. */
        next = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    }
    if (run) {
        snprintf(out->slot, sizeof(out->slot), "%s", run->label);
        esp_ota_img_states_t st;
        if (esp_ota_get_state_partition(run, &st) == ESP_OK) {
            snprintf(out->state, sizeof(out->state), "%s", state_name(st));
            out->pending_verify = st == ESP_OTA_IMG_PENDING_VERIFY;
        } else {
            snprintf(out->state, sizeof(out->state), "undefined");
        }
    }
    if (next) {
        snprintf(out->other_slot, sizeof(out->other_slot), "%s", next->label);
        esp_app_desc_t od;
        if (esp_ota_get_partition_description(next, &od) == ESP_OK) {
            snprintf(out->other_version, sizeof(out->other_version), "%s", od.version);
        }
        esp_ota_img_states_t st;
        if (esp_ota_get_state_partition(next, &st) == ESP_OK && (st == ESP_OTA_IMG_INVALID || st == ESP_OTA_IMG_ABORTED)) {
            out->rolled_back = true;
        }
    }
}

esp_err_t espos_ota_port_key_fp(char out[17])
{
    out[0] = '\0';
#if CONFIG_SECURE_SIGNED_ON_UPDATE && (CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME || CONFIG_SECURE_SIGNED_APPS_ECDSA_V2_SCHEME) && \
    (!CONFIG_IDF_TARGET_ESP32 || CONFIG_ESP32_REV_MIN_FULL >= 300)
    esp_image_sig_public_key_digests_t d = { 0 };
    esp_err_t err = esp_secure_boot_get_signature_blocks_for_running_app(true, &d);
    if (err != ESP_OK) {
        return err;
    }
    if (d.num_digests == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    for (int i = 0; i < 8; i++) {
        snprintf(out + 2 * i, 3, "%02x", d.key_digests[0][i]);
    }
    return ESP_OK;
#else
    return ESP_ERR_NOT_FOUND;
#endif
}

static void http_cfg(esp_http_client_config_t *c, const char *url, bool allow_insecure)
{
    memset(c, 0, sizeof(*c));
    c->url = url;
    c->timeout_ms = 15000;
    c->keep_alive_enable = true;
    c->buffer_size = 2048;
    c->buffer_size_tx = 1024;
    c->user_agent = espos_net_user_agent();
    if (allow_insecure) {
        c->skip_cert_common_name_check = true;
        c->crt_bundle_attach = NULL;
    } else {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        c->crt_bundle_attach = esp_crt_bundle_attach;
#else
        /* No bundle in this build, so there is no trust anchor to verify an
         * https manifest or image against. Leaving this NULL would let esp-tls
         * connect with no verification at all, which is the one outcome an
         * update path must not have -- so the attach stays NULL and the caller
         * refuses the URL below rather than fetching it unverified. An http
         * URL still works, and so does https with ota.allow_insecure set,
         * which is an explicit choice someone made. */
        c->crt_bundle_attach = NULL;
#endif
    }
}

/* https without a way to verify the peer. Only reachable in a build with
 * MBEDTLS_CERTIFICATE_BUNDLE off, which is not the default: espos_sk's
 * ESPOS_SK_TLS selects it, and turning that off is what leaves espos_ota
 * without one. */
static bool unverifiable_https(const char *url, bool allow_insecure)
{
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    (void)url;
    (void)allow_insecure;
    return false;
#else
    return !allow_insecure && url && strncmp(url, "https://", 8) == 0;
#endif
}

esp_err_t espos_ota_port_install(const char *url, bool allow_insecure, const char *expect_project,
                                 const char *expect_version, espos_ota_progress_cb_t cb, void *arg, char *err_text, size_t err_size)
{
    if (unverifiable_https(url, allow_insecure)) {
        snprintf(err_text, err_size,
                 "https needs a certificate bundle this firmware was built without "
                 "(MBEDTLS_CERTIFICATE_BUNDLE); use http, or set ota.allow_insecure");
        return ESP_ERR_INVALID_STATE;
    }
    esp_http_client_config_t hc;
    http_cfg(&hc, url, allow_insecure);
    esp_https_ota_config_t oc = {
        .http_config = &hc,
    };
    esp_https_ota_handle_t h = NULL;
    esp_err_t err = esp_https_ota_begin(&oc, &h);
    if (err != ESP_OK) {
        snprintf(err_text, err_size, "connect failed: %s", esp_err_to_name(err));
        return err;
    }
    esp_app_desc_t desc;
    err = esp_https_ota_get_img_desc(h, &desc);
    if (err != ESP_OK) {
        snprintf(err_text, err_size, "not a firmware image: %s", esp_err_to_name(err));
        esp_https_ota_abort(h);
        return err;
    }
    if (expect_project && *expect_project && strcmp(desc.project_name, expect_project) != 0) {
        snprintf(err_text, err_size, "image is '%s', this device runs '%s'", desc.project_name, expect_project);
        esp_https_ota_abort(h);
        return ESP_ERR_INVALID_ARG;
    }
    if (expect_version && !espos_ota_version_same(desc.version, expect_version)) {
        snprintf(err_text, err_size, "image is version %s, not the confirmed %s", desc.version, expect_version);
        esp_https_ota_abort(h);
        return ESP_ERR_INVALID_VERSION;
    }
    ESP_LOGI(TAG, "downloading %s %s (%s)", desc.project_name, desc.version, url);
    int total = esp_https_ota_get_image_size(h);
    while (1) {
        err = esp_https_ota_perform(h);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        if (cb) {
            cb((size_t)esp_https_ota_get_image_len_read(h), total > 0 ? (size_t)total : 0, arg);
        }
        /* A scheduling point. esp_https_ota_perform() returns as soon as it
         * has written a chunk, so this loop never blocks while the link keeps
         * delivering, and the OTA task sits above IDLE at
         * tskIDLE_PRIORITY + 3.
         *
         * What this measurably fixes is the transport below it: on an
         * ESP32-P4 + ESP32-C6 (SDIO, esp_hosted 2.12.12) a download without
         * this yield floods
         *
         *   E H_SDIO_DRV: task still writing Rx data to queue!
         *
         * -- the hosted Rx double buffer overrunning and DROPPING packets
         * because its drain task is not scheduled. With the yield that message
         * does not appear at all.
         *
         * It is NOT on its own enough to keep the task watchdog quiet: with
         * only this change the same download still aborted on IDLE0, and what
         * closed that was parking the real-time audio pipeline
         * (espos_ota_quiesce_hook()). Both are needed; this one is cheap --
         * one tick per chunk, ~1 ms at the default 1 kHz, against a transfer
         * already bounded by the network. */
        vTaskDelay(1);
    }
    if (err != ESP_OK) {
        snprintf(err_text, err_size, "download failed: %s", esp_err_to_name(err));
        esp_https_ota_abort(h);
        return err;
    }
    if (!esp_https_ota_is_complete_data_received(h)) {
        snprintf(err_text, err_size, "incomplete image");
        esp_https_ota_abort(h);
        return ESP_ERR_INVALID_SIZE;
    }
    if (cb) {
        cb((size_t)esp_https_ota_get_image_len_read(h), (size_t)esp_https_ota_get_image_len_read(h), arg);
    }
    /* finish() validates the image (SHA-256, and the signature when
     * SECURE_SIGNED_ON_UPDATE is on) and sets the boot partition. */
    err = esp_https_ota_finish(h);
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            snprintf(err_text, err_size, "image rejected: bad signature or corrupt (%s)", esp_err_to_name(err));
        } else {
            snprintf(err_text, err_size, "finish failed: %s", esp_err_to_name(err));
        }
        return err;
    }
    ESP_LOGI(TAG, "image %s installed, boot partition switched", desc.version);
    return ESP_OK;
}

esp_err_t espos_ota_port_peek_version(const char *url, bool allow_insecure, char version[32], char *err_text,
                                      size_t err_size)
{
#if CONFIG_SECURE_SIGNED_ON_UPDATE && CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY
    /* The recovery fetches a handed-over https job unverified when it has no
     * bundle, as the signature decides what it writes; reading the version
     * the same way keeps such a job possible from an app without one. A
     * forged answer here gains nothing: the recovery checks the signature,
     * and one from 0.45 on the version again. esp-tls connects unverified
     * only in a build that allows it, as the recovery's does. */
    if (unverifiable_https(url, allow_insecure)) {
        allow_insecure = true;
    }
#endif
    if (unverifiable_https(url, allow_insecure)) {
        snprintf(err_text, err_size,
                 "https needs a certificate bundle this firmware was built without "
                 "(MBEDTLS_CERTIFICATE_BUNDLE); use http, or set ota.allow_insecure");
        return ESP_ERR_INVALID_STATE;
    }
    esp_http_client_config_t hc;
    http_cfg(&hc, url, allow_insecure);
    hc.keep_alive_enable = false;
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    if (!c) {
        snprintf(err_text, err_size, "no client");
        return ESP_ERR_NO_MEM;
    }
    /* Release assets are commonly served through a redirect (GitHub's to its
     * CDN), which esp_https_ota follows for the install; open/fetch_headers
     * alone do not. */
    int status = 0;
    for (int hop = 0;; hop++) {
        esp_err_t err = esp_http_client_open(c, 0);
        if (err != ESP_OK) {
            snprintf(err_text, err_size, "connect failed: %s", esp_err_to_name(err));
            esp_http_client_cleanup(c);
            return err;
        }
        (void)esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        bool redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
        if (!redirect || hop >= 5) {
            break;
        }
        (void)esp_http_client_flush_response(c, NULL);
        err = esp_http_client_set_redirection(c);
        esp_http_client_close(c);
        if (err != ESP_OK) {
            snprintf(err_text, err_size, "redirect failed: %s", esp_err_to_name(err));
            esp_http_client_cleanup(c);
            return err;
        }
    }
    /* The app description sits right after the image and first segment
     * headers, as esp_https_ota_get_img_desc() reads it. */
    uint8_t buf[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)];
    size_t n = 0;
    while (status == 200 && n < sizeof(buf)) {
        int r = esp_http_client_read(c, (char *)buf + n, (int)(sizeof(buf) - n));
        if (r <= 0) {
            break;
        }
        n += (size_t)r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (status != 200) {
        snprintf(err_text, err_size, "HTTP %d", status);
        return ESP_FAIL;
    }
    esp_app_desc_t desc;
    memcpy(&desc, buf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(desc));
    if (n < sizeof(buf) || buf[0] != ESP_IMAGE_HEADER_MAGIC || desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        snprintf(err_text, err_size, "not a firmware image");
        return ESP_ERR_INVALID_ARG;
    }
    desc.version[sizeof(desc.version) - 1] = '\0';
    snprintf(version, 32, "%s", desc.version);
    return ESP_OK;
}

esp_err_t espos_ota_port_fetch(const char *url, bool allow_insecure, size_t max, char **out, size_t *len, int *status)
{
    if (unverifiable_https(url, allow_insecure)) {
        /* No err_text here, unlike install(): the caller gets a status code and
         * this line. Same rule though -- an unverifiable https fetch does not
         * happen. */
        ESP_LOGE(TAG, "https needs a certificate bundle this firmware was built without "
                      "(MBEDTLS_CERTIFICATE_BUNDLE); use http, or set ota.allow_insecure");
        return ESP_ERR_INVALID_STATE;
    }
    esp_http_client_config_t hc;
    http_cfg(&hc, url, allow_insecure);
    hc.keep_alive_enable = false;
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    *out = NULL;
    *len = 0;
    *status = 0;
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        return err;
    }
    int64_t clen = esp_http_client_fetch_headers(c);
    *status = esp_http_client_get_status_code(c);
    if (*status != 200) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_FAIL;
    }
    size_t cap = clen > 0 && (size_t)clen < max ? (size_t)clen + 1 : 2048;
    char *buf = malloc(cap);
    if (!buf) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_ERR_NO_MEM;
    }
    size_t n = 0;
    while (1) {
        if (n + 1 >= cap) {
            if (cap >= max) {
                err = ESP_ERR_INVALID_SIZE;
                break;
            }
            size_t ncap = cap * 2 > max ? max : cap * 2;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                err = ESP_ERR_NO_MEM;
                break;
            }
            buf = nb;
            cap = ncap;
        }
        int r = esp_http_client_read(c, buf + n, (int)(cap - n - 1));
        if (r < 0) {
            err = ESP_FAIL;
            break;
        }
        if (r == 0) {
            break;
        }
        n += (size_t)r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (err != ESP_OK) {
        free(buf);
        return err;
    }
    buf[n] = '\0';
    *out = buf;
    *len = n;
    return ESP_OK;
}

espos_ota_layout_t espos_ota_port_layout(void)
{
    espos_ota_slots_t sl = { 0 };
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        if (p->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) {
            sl.have_factory = true;
        } else if (p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN && p->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
            sl.ota_slots++;
        }
    }
    esp_partition_iterator_release(it);
    const esp_partition_t *run = esp_ota_get_running_partition();
    sl.running_factory = run && run->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY;
    return espos_ota_layout_of(&sl);
}

static const esp_partition_t *app_slot(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
}

/* The whole image, signature included, as esp_ota_set_boot_partition() will
 * check it: a readable header alone also passes for an image whose download
 * stopped halfway or whose signature was refused. Reads the full slot, about
 * a second for 2 MB, so callers ask once and keep the answer. */
static bool image_ok(const esp_partition_t *p)
{
    esp_partition_pos_t pos = { .offset = p->address, .size = p->size };
    esp_image_metadata_t md;
    return esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &md) == ESP_OK;
}

bool espos_ota_port_app_intact(void)
{
    const esp_partition_t *p = app_slot();
    return p && image_ok(p);
}

bool espos_ota_port_app_bootable(void)
{
    const esp_partition_t *p = app_slot();
    if (!p || !image_ok(p)) {
        return false;
    }
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(p, &st) != ESP_OK) {
        /* No otadata entry for the slot: an image flashed over USB, which
         * the bootloader boots without asking. */
        return true;
    }
    return st != ESP_OTA_IMG_INVALID && st != ESP_OTA_IMG_ABORTED;
}

void espos_ota_port_app_project(char out[32])
{
    out[0] = '\0';
    const esp_partition_t *p = app_slot();
    esp_app_desc_t d;
    if (p && esp_ota_get_partition_description(p, &d) == ESP_OK) {
        snprintf(out, 32, "%s", d.project_name);
    }
}

void espos_ota_port_app_id(char out[17])
{
    out[0] = '\0';
    const esp_partition_t *p = app_slot();
    esp_app_desc_t d;
    if (p && esp_ota_get_partition_description(p, &d) == ESP_OK) {
        for (int i = 0; i < 8; i++) {
            snprintf(out + 2 * i, 3, "%02x", d.app_elf_sha256[i]);
        }
    }
}

esp_err_t espos_ota_port_recovery_ok(void)
{
    const esp_partition_t *f = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    esp_app_desc_t d;
    if (!f || esp_ota_get_partition_description(f, &d) != ESP_OK) {
        /* No app at all, as after `idf.py flash` or a USB flash of the app
         * alone: a different fault from a key that does not match. */
        return ESP_ERR_NOT_FOUND;
    }
    /* With signed updates this checks the recovery's signature against the
     * key the running app trusts. A recovery signed with another key would
     * erase ota_0 and then refuse every image this app's key signed. */
    return image_ok(f) ? ESP_OK : ESP_ERR_INVALID_VERSION;
}

esp_err_t espos_ota_port_boot_recovery(void)
{
    const esp_partition_t *f = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    /* For the factory slot this erases otadata, which is how the bootloader
     * is told to start factory; nothing in ota_0 is touched yet. */
    esp_err_t err = esp_ota_set_boot_partition(f);
    if (err != ESP_OK) {
        return err;
    }
    esp_restart();
    return ESP_OK;
}

esp_err_t espos_ota_port_boot_app(void)
{
    const esp_partition_t *p = app_slot();
    if (!p) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = esp_ota_set_boot_partition(p);
    if (err != ESP_OK) {
        return err;
    }
    esp_restart();
    return ESP_OK;
}

esp_err_t espos_ota_port_mark_valid(void)
{
    return esp_ota_mark_app_valid_cancel_rollback();
}

esp_err_t espos_ota_port_mark_invalid_and_reboot(void)
{
    return esp_ota_mark_app_invalid_rollback_and_reboot();
}

void espos_ota_port_reboot(void)
{
    esp_restart();
}

uint32_t espos_ota_port_uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

uint32_t espos_ota_port_since_boot_s(void)
{
    return espos_ota_port_uptime_s();
}
