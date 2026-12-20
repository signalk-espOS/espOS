/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * OTA task: manifest checks, installs, and the confirm/rollback policy for
 * a freshly booted image. One task, one command queue; blocking downloads
 * happen on this task so the HTTP server never stalls.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_event.h"
#include "espos_httpd.h"
#include "espos_httpd_sse.h"
#include "espos_net.h"
#include "espos_ota.h"
#include "espos_ota_manifest.h"
#include "ota_port.h"
#include "safeboot.h"
/* The one WiFi-specific question left here — "is there no station configured
 * at all?" — decides whether a portal-only device confirms a new image
 * after a grace period instead of rolling back. Optional: a build without
 * espos_wifi (Ethernet, H-series) has no such state and never takes that
 * shortcut. */
#if ESPOS_OTA_HAVE_WIFI
#include "espos_wifi.h"
#endif

static const char *TAG = "espos_ota";

#define CMD_CHECK         1
#define CMD_INSTALL_URL   2
#define CMD_INSTALL_AVAIL 3
#define CMD_CONFIRM       4
#define CMD_ROLLBACK      5
#define CMD_STOP          6

/* Sized in Kconfig ("espOS OTA"); the short names keep the code readable. */
#define MANIFEST_MAX       CONFIG_ESPOS_OTA_MANIFEST_MAX
#define BOOT_CHECK_DELAY_S CONFIG_ESPOS_OTA_BOOT_CHECK_DELAY_S  /* let WiFi come up before the first manifest fetch */
#define NO_STA_GRACE_S     CONFIG_ESPOS_OTA_NO_STA_GRACE_S      /* confirm without station config after this */

typedef struct {
    int cmd;
    char url[ESPOS_OTA_URL_MAX];
    char version[ESPOS_OTA_VERSION_MAX]; /* CMD_INSTALL_AVAIL with url: the build it expects */
} cmd_t;

static struct {
    SemaphoreHandle_t lock;
    QueueHandle_t q;
    TaskHandle_t task;
    espos_ota_state_t state;
    char last_error[96];
    espos_ota_build_t avail;
    bool have_avail;
    size_t received, total;
    uint32_t last_check_at;    /* uptime s, 0 = never */
    uint32_t next_check_at;
    bool ever_connected;
    bool confirmed_this_boot;
    bool rolling_back;      /* from a rollback's or recovery restart's check until its reboot */
    char key_fp[17];        /* "" until known, or when the image has no signature block */
    bool key_fp_done;       /* OTA task only */
    /* config snapshot */
    char manifest_url[168];
    /* What the last check actually fetched. With manifest_src = "signalk"
     * the configured URL is empty, so reporting it would show nothing where
     * a real URL was used -- and an operator reading /api/v1/ota to find out
     * where a device looks would be told "nowhere". */
    char manifest_eff[168];
    char manifest_src[12];
    char manifest_path[128];
    char channel[16];
    bool auto_check, auto_install, allow_insecure;
    int32_t check_h, confirm_tmo_s;
    bool cfg_dirty;
    bool server_selected; /* set on the event task, consumed by the OTA task after load_config() */
    /* OTA task only: the server root the last signalk check resolved, "" when
     * it found none, so the task can spot a selection whose event was lost. */
    bool checked_signalk;
    char checked_base[168];
    /* Safeboot (safeboot.h). Written by the OTA task under the lock, read by
     * the status document under it; the OTA task reads its own writes bare. */
    espos_ota_layout_t layout;
    char app_project[32];       /* recovery: the project ota_0 is for */
    espos_ota_handoff_t job;    /* recovery: the install handed over by the app */
    bool have_job;
    uint32_t next_try_at;
    uint32_t online_at;         /* recovery: last second the network was up, or the boot */
    bool app_bootable;          /* recovery: cached, the check reads the whole slot */
    bool stay;                  /* recovery: booting the app failed, stop trying */
    uint8_t offline_rollbacks;  /* recovery: the app's rollbacks for want of a network */
    bool app_intact;            /* recovery: cached like app_bootable */
} s;

static void lock(void) { xSemaphoreTake(s.lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s.lock); }

const char *espos_ota_state_name(espos_ota_state_t st)
{
    switch (st) {
    case ESPOS_OTA_IDLE: return "idle";
    case ESPOS_OTA_CHECKING: return "checking";
    case ESPOS_OTA_AVAILABLE: return "available";
    case ESPOS_OTA_DOWNLOADING: return "downloading";
    case ESPOS_OTA_VERIFYING: return "verifying";
    case ESPOS_OTA_READY: return "ready";
    case ESPOS_OTA_FAILED: return "failed";
    default: return "?";
    }
}

static void load_config(void)
{
    lock();
    espos_config_get_str(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_MANIFEST_URL, s.manifest_url, sizeof(s.manifest_url), NULL);
    espos_config_get_str(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_MANIFEST_SRC, s.manifest_src, sizeof(s.manifest_src), NULL);
    espos_config_get_str(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_MANIFEST_PATH, s.manifest_path, sizeof(s.manifest_path), NULL);
    espos_config_get_str(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_CHANNEL, s.channel, sizeof(s.channel), NULL);
    espos_config_get_bool(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_AUTO_CHECK, &s.auto_check);
    espos_config_get_bool(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_AUTO_INSTALL, &s.auto_install);
    espos_config_get_bool(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_ALLOW_INSECURE, &s.allow_insecure);
    espos_config_get_i32(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_CHECK_H, &s.check_h);
    espos_config_get_i32(ESPOS_CFG_NS_OTA, ESPOS_CFG_OTA_CONFIRM_TMO_S, &s.confirm_tmo_s);
    if (!s.channel[0]) {
        strcpy(s.channel, "stable");
    }
    s.cfg_dirty = false;
    unlock();
}

static void on_config(const char *ns, const char *key, void *arg)
{
    (void)key;
    (void)arg;
    if (strcmp(ns, ESPOS_CFG_NS_OTA) == 0) {
        s.cfg_dirty = true;
    }
}

/* With the signalk source a new server is a new manifest URL. Discovery
 * often finishes after the boot check, and waiting a full check_h for the
 * next try would skip a day, so the OTA task moves the next scheduled check
 * up to now. Only recorded here: the config snapshot may still be stale. */
static void on_server_selected(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    /* Never the OTA mutex here: load_config() holds it across config reads,
     * and this runs on the event loop task. */
    __atomic_store_n(&s.server_selected, true, __ATOMIC_RELEASE);
}

static void publish(void)
{
    char *j = espos_ota_status_json();
    if (j) {
        espos_httpd_sse_publish("ota", j);
        free(j);
    }
}

static void set_state(espos_ota_state_t st, const char *err)
{
    lock();
    s.state = st;
    if (err) {
        snprintf(s.last_error, sizeof(s.last_error), "%s", err);
    } else if (st != ESPOS_OTA_FAILED) {
        s.last_error[0] = '\0';
    }
    unlock();
    publish();
}

static void progress_cb(size_t received, size_t total, void *arg)
{
    (void)arg;
    bool notify = false;
    lock();
    /* publish every ~32 KiB or on completion, not on every chunk */
    if (received == total || received / 32768 != s.received / 32768) {
        notify = true;
    }
    s.received = received;
    s.total = total;
    unlock();
    if (notify) {
        publish();
    }
}

/* Quiesce anything that cannot miss a deadline while an image downloads.
 *
 * Draining a multi-megabyte image saturates the core the network stack runs
 * on. On a board that also runs a real-time consumer -- esp-sr's AFE on the
 * P4 cockpit panel feeds WakeNet at 16 kHz from two microphones -- that
 * consumer misses its deadline, the idle task is starved, and IDF's task
 * watchdog aborts the firmware MID-DOWNLOAD. Measured: 100% reproducible on a
 * 4.4 MB image, over both HTTPS and plain HTTP.
 *
 * Weak so espos_ota keeps no dependency on espos_voice (or on whatever else a
 * firmware wants to park): the component that owns the real-time work provides
 * the strong definition. A build with nothing to quiesce links these no-ops.
 *
 * Called from the OTA task around the download only; resume ALWAYS runs,
 * including on a failed install, so a failure cannot leave a device deaf.
 */
__attribute__((weak)) void espos_ota_quiesce_hook(void) {}
__attribute__((weak)) void espos_ota_resume_hook(void) {}

/*
 * Where to fetch the manifest from.
 *
 * With ota.manifest_src = "signalk" the URL is derived from whichever server
 * this device is already talking to, so a fresh device that finds its server
 * also finds its updates and nothing has to be typed per device -- and a
 * server that moves does not strand a fleet on a stale URL.
 *
 * espos_sk is an OPTIONAL dependency: a firmware can do OTA with no SignalK
 * at all, and hard-requiring it to offer this one convenience would be the
 * wrong trade. The weak symbol is what keeps that true; espos_sk provides the
 * strong one (src/sk_ota_url.c). Same shape as the wall-clock hook in
 * espos_httpd, and the same trap: the strong definition only wins if the
 * linker pulls that object in, which is why espos_sk builds WHOLE_ARCHIVE.
 */
__attribute__((weak)) esp_err_t espos_ota_server_url_hook(const char *path, char *out, size_t n)
{
    (void)path;
    (void)out;
    (void)n;
    return ESP_ERR_NOT_SUPPORTED;
}

/* The handoff record lives in its own NVS namespace, not in espos_config:
 * it is state between two firmwares, never a setting, and must not show up
 * in a config export or be restored by an import. */
#define HANDOFF_NS  "espos_ota_rc"
#define HANDOFF_JOB "job"
#define HANDOFF_APP "app"
/* Set by a recovery that boots the app back without installing anything:
 * that app had run before, and the boot partition switch re-armed its
 * rollback. Without the mark, an app that finds no network in confirm_tmo_s
 * would mark itself invalid, and the recovery would then never boot it. */
#define HANDOFF_BACK "back"
/* The URL the recovery last gave up on. The app does not install it again by
 * itself, or each automatic check would take the device off its app for the
 * whole retry schedule; an install by hand still does. */
#define HANDOFF_SKIP "skip"
/* How often in a row the app rolled itself back for want of a network
 * (espos_ota_recovery_retry_app). There is no older app on a safeboot table,
 * so such a rollback lands in the recovery, which boots the app again once it
 * is online itself. Cleared when the app confirms. */
#define HANDOFF_OFFLINE "offl"   /* espos_ota_offline_mark_t: 1 + the times the recovery booted it again */
/* The version the user confirmed for the job. A key of its own, so the job
 * record keeps the format every recovery reads; a job without one (from an
 * app before this key) installs without the check. It holds a copy of the job
 * it belongs to, so one left behind (a recovery before this key deletes only
 * the job) never attaches to a later job, even at the same URL. */
#define HANDOFF_EXPECT "expect"

typedef struct {
    char version[ESPOS_OTA_VERSION_MAX];
    espos_ota_handoff_t job;    /* as handed over; tries is not compared */
} handoff_expect_t;

static bool job_same(const espos_ota_handoff_t *a, const espos_ota_handoff_t *b)
{
    return a->version == b->version && a->allow_insecure == b->allow_insecure &&
           strcmp(a->project, b->project) == 0 && strcmp(a->build, b->build) == 0 &&
           strcmp(a->from, b->from) == 0 && strcmp(a->url, b->url) == 0;
}

/* expect NULL erases the key. */
static esp_err_t handoff_expect_store(const handoff_expect_t *expect)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(HANDOFF_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = expect ? nvs_set_blob(h, HANDOFF_EXPECT, expect, sizeof(*expect)) : nvs_erase_key(h, HANDOFF_EXPECT);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* The confirmed version for job, into out. ESP_ERR_NOT_FOUND when the job has
 * none (or the stored one belongs to another job); any other error means it
 * may have one that cannot be read, and must not install unchecked. */
static esp_err_t handoff_expect_load(const espos_ota_handoff_t *job, char out[ESPOS_OTA_VERSION_MAX])
{
    handoff_expect_t e;
    size_t len = sizeof(e);
    nvs_handle_t h;
    esp_err_t err = nvs_open(HANDOFF_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_blob(h, HANDOFF_EXPECT, &e, &len);
        nvs_close(h);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        return err;
    }
    if (len != sizeof(e) || !memchr(e.version, '\0', sizeof(e.version)) || !e.version[0] ||
        !espos_ota_handoff_valid(&e.job)) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!job_same(&e.job, job)) {
        return ESP_ERR_NOT_FOUND;
    }
    memcpy(out, e.version, sizeof(e.version));
    return ESP_OK;
}

/* ESP_ERR_NOT_FOUND only when there is no job record at all: one that cannot
 * be read or is not valid is an error, not proof the job is gone. */
static esp_err_t handoff_read(espos_ota_handoff_t *out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(HANDOFF_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t len = sizeof(*out);
        err = nvs_get_blob(h, HANDOFF_JOB, out, &len);
        nvs_close(h);
        if (err == ESP_OK && (len != sizeof(*out) || !espos_ota_handoff_valid(out))) {
            err = ESP_ERR_INVALID_VERSION;
        }
    }
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_ERR_NOT_FOUND : err;
}

static bool handoff_load(espos_ota_handoff_t *out)
{
    return handoff_read(out) == ESP_OK;
}

static esp_err_t handoff_store(const espos_ota_handoff_t *job)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(HANDOFF_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = job ? nvs_set_blob(h, HANDOFF_JOB, job, sizeof(*job)) : nvs_erase_key(h, HANDOFF_JOB);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* The confirmed version goes only once the job has: a job that survives must
 * still be checked against it. */
static esp_err_t handoff_clear(void)
{
    esp_err_t err = handoff_store(NULL);
    if (err != ESP_OK) {
        return err;
    }
    return handoff_expect_store(NULL);
}

/* The app records its project so a recovery that has no job (the app fell
 * back to it, or the record was lost) still knows which images belong in
 * ota_0. Written only when it changes: this runs on every boot. */
static void remember_app_project(const char *project)
{
    nvs_handle_t h;
    if (nvs_open(HANDOFF_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    char cur[32] = "";
    size_t len = sizeof(cur);
    if (nvs_get_str(h, HANDOFF_APP, cur, &len) != ESP_OK || strcmp(cur, project) != 0) {
        if (nvs_set_str(h, HANDOFF_APP, project) == ESP_OK) {
            (void)nvs_commit(h);
        }
    }
    nvs_close(h);
}

static void recall_app_project(char out[32])
{
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(HANDOFF_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = 32;
        if (nvs_get_str(h, HANDOFF_APP, out, &len) != ESP_OK) {
            out[0] = '\0';
        }
        nvs_close(h);
    }
}

/* The project updates are matched against. In the recovery that is the app's,
 * not the recovery's own: the recovery only ever installs the app. */
static void running_project(const espos_ota_port_info_t *info, char out[32])
{
    if (s.layout == ESPOS_OTA_LAYOUT_RECOVERY) {
        /* "" when no app was ever recorded (a board flashed with the
         * recovery alone): then any signed image is accepted. */
        snprintf(out, 32, "%s", s.app_project);
    } else {
        snprintf(out, 32, "%s", info->project);
    }
}

static esp_err_t set_back_mark(bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(HANDOFF_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = on ? nvs_set_u8(h, HANDOFF_BACK, 1) : nvs_erase_key(h, HANDOFF_BACK);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static bool take_back_mark(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(HANDOFF_NS, NVS_READONLY, &h) == ESP_OK) {
        (void)nvs_get_u8(h, HANDOFF_BACK, &v);
        nvs_close(h);
    }
    if (v) {
        (void)set_back_mark(false);
    }
    return v != 0;
}

/* The job leaves NVS before the reboot into the app, or a later fall back to
 * the recovery would install it again. If NVS refuses the erase, an
 * exhausted record still keeps it from running. */
/* Not a reason to stay off the app: an unrecorded skip costs a retry
 * schedule if auto_install is on, staying costs the app. */
static void remember_skip(const espos_ota_handoff_t *job)
{
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3 && err != ESP_OK; i++) {
        nvs_handle_t h;
        err = nvs_open(HANDOFF_NS, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, HANDOFF_SKIP, job, sizeof(*job));
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "recovery: cannot record the install given up on (%s)", esp_err_to_name(err));
    }
}

/* By URL and version both: a manifest may serve every release from one URL
 * (".../latest/download/fw.bin"), and a later release there must install. */
static bool is_skipped(const char *url, const char *version)
{
    espos_ota_handoff_t skip;
    size_t len = sizeof(skip);
    nvs_handle_t h;
    if (nvs_open(HANDOFF_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_get_blob(h, HANDOFF_SKIP, &skip, &len);
    nvs_close(h);
    return err == ESP_OK && len == sizeof(skip) && espos_ota_handoff_valid(&skip) && strcmp(skip.url, url) == 0 &&
           strcmp(skip.build, version) == 0;
}

static uint8_t offline_rollbacks_get(void)
{
    espos_ota_offline_mark_t m;
    size_t len = sizeof(m);
    nvs_handle_t h;
    if (nvs_open(HANDOFF_NS, NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    esp_err_t err = nvs_get_blob(h, HANDOFF_OFFLINE, &m, &len);
    nvs_close(h);
    char id[17];
    espos_ota_port_app_id(id);
    return err == ESP_OK ? espos_ota_offline_count(&m, len, id) : 0;
}

static esp_err_t offline_rollbacks_set(uint8_t v)
{
    char id[17];
    espos_ota_port_app_id(id);
    espos_ota_offline_mark_t m;
    espos_ota_offline_mark(&m, v, id);
    nvs_handle_t h;
    esp_err_t err = nvs_open(HANDOFF_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = v ? nvs_set_blob(h, HANDOFF_OFFLINE, &m, sizeof(m)) : nvs_erase_key(h, HANDOFF_OFFLINE);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void job_drop(void)
{
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3 && err != ESP_OK; i++) {
        err = handoff_clear();
    }
    /* Without a job there is nothing to mark spent, and s.job is not one. */
    if (err != ESP_OK && s.have_job) {
        espos_ota_handoff_t spent = s.job;
        spent.tries = ESPOS_OTA_HANDOFF_TRIES;
        err = handoff_store(&spent);
        ESP_LOGE(TAG, "recovery: cannot delete the job (%s)", err == ESP_OK ? "marked spent" : esp_err_to_name(err));
    }
    lock();
    s.have_job = false;
    unlock();
}

static void safeboot_init(void)
{
    /* A boot of its own on a device; the simulator gets here across its
     * "reboots" and must not carry the last image's confirmation over. */
    s.confirmed_this_boot = false;
    espos_ota_layout_t layout = espos_ota_port_layout();
    espos_ota_port_info_t info;
    espos_ota_port_info(&info);
    lock();
    s.layout = layout;
    unlock();
    if (layout == ESPOS_OTA_LAYOUT_APP) {
        remember_app_project(info.project);
        /* A running app has no hand-off pending. One left here (a reset
         * between storing it and switching to the recovery) would be
         * installed the next time the bootloader falls back to the recovery,
         * maybe months later. */
        bool back = take_back_mark();
        espos_ota_handoff_t stale;
        esp_err_t jerr = handoff_read(&stale);
        if (jerr == ESP_ERR_NOT_FOUND) {
            /* One a job write failed after, or an older recovery left when it
             * deleted only its job. */
            (void)handoff_expect_store(NULL);
        } else if (jerr == ESP_OK) {
            (void)handoff_clear();
            if (back && stale.tries == 0) {
                /* The recovery booted back without trying it, so it could not
                 * read the record: it is older than this firmware, and is
                 * never updated over the air. Said once and not retried, or
                 * every automatic check would reboot twice for nothing. */
                ESP_LOGE(TAG, "the recovery did not take the update to %s", stale.url);
                remember_skip(&stale);
                set_state(ESPOS_OTA_FAILED, "the recovery is too old for this firmware's updates: update over USB once");
            }
        }
        if (back && info.pending_verify) {
            ESP_LOGI(TAG, "booted back by the recovery without an update: keeping this image");
            if (espos_ota_port_mark_valid() == ESP_OK) {
                s.confirmed_this_boot = true;
                (void)offline_rollbacks_set(0);
            }
        }
        return;
    }
    if (layout != ESPOS_OTA_LAYOUT_RECOVERY) {
        return;
    }
    /* A mark the app never took (it failed before reading it) must not
     * confirm whatever this recovery installs next without its network test. */
    (void)take_back_mark();
    espos_ota_handoff_t job = { 0 };
    bool have_job = handoff_load(&job);
    char app[32] = "";
    if (have_job && job.project[0]) {
        snprintf(app, sizeof(app), "%s", job.project);
    } else {
        recall_app_project(app);
        if (!app[0]) {
            espos_ota_port_app_project(app);
        }
    }
    bool bootable = espos_ota_port_app_bootable();
    bool intact = bootable || espos_ota_port_app_intact();
    uint8_t offline = offline_rollbacks_get();
    lock();
    s.app_intact = intact;
    s.offline_rollbacks = offline;
    s.job = job;
    s.have_job = have_job;
    snprintf(s.app_project, sizeof(s.app_project), "%s", app);
    s.app_bootable = bootable;
    s.stay = false;
    /* Only the count survives a reset: wait out its delay again, or a flaky
     * supply would retry, and maybe erase the slot, on every boot. */
    s.next_try_at = espos_ota_port_uptime_s() + (have_job ? espos_ota_handoff_backoff_s(job.tries) : 0);
    s.online_at = espos_ota_port_uptime_s();
    unlock();
    ESP_LOGW(TAG, "recovery for '%s': %s", app[0] ? app : "?", have_job ? job.url : "no install handed over");
}

/* The app cannot write the slot it runs from: it hands the URL to the
 * recovery and boots it. Nothing is erased until the recovery has the
 * network and starts the download. */
static void hand_off(const char *url, const char *project, bool insecure, const char *expect_version)
{
    esp_err_t err = espos_ota_port_recovery_ok();
    if (err != ESP_OK) {
        set_state(ESPOS_OTA_FAILED, err == ESP_ERR_NOT_FOUND
                                        ? "no recovery in the factory slot"
                                        : "the recovery is not signed with this firmware's key: update over USB");
        return;
    }
    espos_ota_handoff_t job = { .version = ESPOS_OTA_HANDOFF_VERSION, .allow_insecure = insecure };
    snprintf(job.project, sizeof(job.project), "%s", project);
    snprintf(job.url, sizeof(job.url), "%s", url);
    espos_ota_port_app_id(job.from);
    if (expect_version) {
        /* A recovery flashed before the expectation key installs whatever
         * the URL serves when it gets there; checking here first leaves only
         * a change in the seconds until then, and a newer recovery checks
         * again before it writes. */
        char found[32];
        char e[96];
        err = espos_ota_port_peek_version(url, insecure, found, e, sizeof(e));
        if (err == ESP_OK && !espos_ota_version_same(found, expect_version)) {
            snprintf(e, sizeof(e), "image is version %s, not the confirmed %s", found, expect_version);
            err = ESP_ERR_INVALID_VERSION;
        }
        if (err != ESP_OK) {
            set_state(ESPOS_OTA_FAILED, e);
            return;
        }
    }
    lock();
    if (s.have_avail && strcmp(s.avail.url, url) == 0) {
        snprintf(job.build, sizeof(job.build), "%s", s.avail.version);
    }
    unlock();
    /* Before the job, which is what makes the recovery act. */
    handoff_expect_t ex = { 0 };
    if (expect_version) {
        snprintf(ex.version, sizeof(ex.version), "%s", expect_version);
        ex.job = job;
    }
    err = handoff_expect_store(expect_version ? &ex : NULL);
    if (err == ESP_OK) {
        err = handoff_store(&job);
    }
    if (err != ESP_OK) {
        char e[96];
        snprintf(e, sizeof(e), "cannot hand the update to the recovery: %s", esp_err_to_name(err));
        set_state(ESPOS_OTA_FAILED, e);
        return;
    }
    set_state(ESPOS_OTA_READY, NULL);
    ESP_LOGW(TAG, "update handed to the recovery, rebooting into it");
    vTaskDelay(pdMS_TO_TICKS(1500));    /* let the status/SSE reach the client */
    err = espos_ota_port_boot_recovery();
    if (err != ESP_OK) {
        (void)handoff_clear();
        char e[96];
        snprintf(e, sizeof(e), "cannot boot the recovery: %s", esp_err_to_name(err));
        set_state(ESPOS_OTA_FAILED, e);
        return;
    }
    /* Only the host simulator returns from here, and carries on as the
     * recovery it "booted". */
    safeboot_init();
    set_state(ESPOS_OTA_IDLE, NULL);
}

static void do_check(void)
{
    if (s.layout == ESPOS_OTA_LAYOUT_RECOVERY) {
        /* It compares against its own version, has no CA bundle for an https
         * manifest and no Signal K client for the signalk source; a failure
         * here would only hide the job's own error. */
        set_state(ESPOS_OTA_FAILED, "the recovery checks no manifest: install from a URL");
        return;
    }
    char url[168], channel[16], src[12], path[128];
    bool insecure, auto_install;
    lock();
    snprintf(url, sizeof(url), "%s", s.manifest_url);
    snprintf(src, sizeof(src), "%s", s.manifest_src);
    snprintf(path, sizeof(path), "%s", s.manifest_path);
    snprintf(channel, sizeof(channel), "%s", s.channel);
    insecure = s.allow_insecure;
    auto_install = s.auto_install;
    s.last_check_at = espos_ota_port_uptime_s();
    s.next_check_at = s.last_check_at + (uint32_t)s.check_h * 3600;
    unlock();

    if (strcmp(src, "signalk") == 0) {
        esp_err_t uerr = espos_ota_server_url_hook(path, url, sizeof(url));
        s.checked_signalk = true;
        if (espos_ota_server_url_hook("/", s.checked_base, sizeof(s.checked_base)) != ESP_OK) {
            s.checked_base[0] = '\0';
        }
        if (uerr == ESP_ERR_NOT_SUPPORTED) {
            /* Configured to ask a server this firmware cannot talk to. Said
             * plainly rather than falling back to manifest_url, which would
             * silently check the wrong place. */
            set_state(ESPOS_OTA_FAILED, "manifest source is signalk, but this firmware has no SignalK client");
            return;
        }
        if (uerr == ESP_ERR_NOT_FOUND) {
            /* No server selected yet -- ordinary at boot, before discovery
             * has run. Not an error state worth alarming about; the check
             * runs again once a server is selected (on_server_selected). */
            set_state(ESPOS_OTA_FAILED, "no SignalK server selected yet");
            return;
        }
        if (uerr != ESP_OK) {
            char msg[80];
            snprintf(msg, sizeof(msg), "cannot build the manifest URL from the server address (%s)",
                     esp_err_to_name(uerr));
            set_state(ESPOS_OTA_FAILED, msg);
            return;
        }
    }

    if (!url[0]) {
        set_state(ESPOS_OTA_FAILED, "no manifest URL configured");
        return;
    }
    /* Whatever we are about to fetch, that is what status should report. */
    lock();
    snprintf(s.manifest_eff, sizeof(s.manifest_eff), "%s", url);
    unlock();
    set_state(ESPOS_OTA_CHECKING, NULL);
    char *body = NULL;
    size_t len = 0;
    int status = 0;
    esp_err_t err = espos_ota_port_fetch(url, insecure, MANIFEST_MAX, &body, &len, &status);
    if (err != ESP_OK) {
        char e[96];
        if (status) {
            snprintf(e, sizeof(e), "manifest: HTTP %d", status);
        } else {
            snprintf(e, sizeof(e), "manifest: %s", esp_err_to_name(err));
        }
        set_state(ESPOS_OTA_FAILED, e);
        return;
    }
    espos_ota_port_info_t info;
    espos_ota_port_info(&info);
    espos_ota_build_t b;
    char project[32];
    running_project(&info, project);
    err = espos_ota_manifest_pick(body, len, url, project, CONFIG_IDF_TARGET, channel, info.version, &b);
    free(body);
    if (err == ESP_ERR_NOT_FOUND) {
        lock();
        s.have_avail = false;
        unlock();
        char e[96];
        snprintf(e, sizeof(e), "no build for %s/%s in the manifest", CONFIG_IDF_TARGET, channel);
        set_state(ESPOS_OTA_FAILED, e);
        return;
    }
    if (err != ESP_OK) {
        set_state(ESPOS_OTA_FAILED, "manifest: malformed");
        return;
    }
    lock();
    s.avail = b;
    s.have_avail = true;
    unlock();
    if (!b.newer) {
        ESP_LOGI(TAG, "manifest: %s is the newest for %s/%s, running %s", b.version, CONFIG_IDF_TARGET, channel, info.version);
        set_state(ESPOS_OTA_IDLE, NULL);
        return;
    }
    if (auto_install && s.layout == ESPOS_OTA_LAYOUT_APP && is_skipped(b.url, b.version)) {
        ESP_LOGW(TAG, "manifest: the recovery gave up on %s; install it by hand to try again", b.version);
        auto_install = false;
    }
    ESP_LOGI(TAG, "manifest: %s available (running %s)%s", b.version, info.version, auto_install ? ", installing" : "");
    set_state(ESPOS_OTA_AVAILABLE, NULL);
    espos_event_ota_t ev = { 0 };
    snprintf(ev.version, sizeof(ev.version), "%s", b.version);
    (void)espos_event_post(ESPOS_EVENT_OTA_AVAILABLE, &ev, sizeof(ev));
    /* Never in the recovery: an image that fell back to it would be offered
     * again as newer and installed again, a flash erase per round. */
    if (auto_install && s.layout != ESPOS_OTA_LAYOUT_RECOVERY) {
        cmd_t c = { .cmd = CMD_INSTALL_AVAIL };
        xQueueSend(s.q, &c, 0);
    }
}

/* espos_wifi is optional here (and requires nothing from us), so a weak
 * reference: NULL when it is not linked. */
extern bool espos_wifi_coproc_busy(void) __attribute__((weak));

/* A radio co-processor update ends in a restart, which would cut an install
 * short or land a rollback mid-flash. */
static bool coproc_busy(void)
{
    return espos_wifi_coproc_busy && espos_wifi_coproc_busy();
}

/* Both must arrive: espos_event_post() gives up after 50 ms on a full queue.
 * A dropped FINISHED leaves a subscriber that heard STARTED (the BLE gateway
 * suspends its scan, espos_sk holds its connections) waiting until the next
 * reboot, and a failed install does not reboot. A dropped STARTED lets them
 * run through the whole download. So retry: 100 posts, each waiting up to
 * 50 ms for room, 50 ms apart -- 5 to 10 s on a queue that stays full. A
 * FINISHED nobody was waiting for is a no-op. */
static void post_update_event(int32_t id)
{
    for (int i = 0; i < 100; i++) {
        if (espos_event_post(id, NULL, 0) == ESP_OK) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    /* Five to ten seconds of a full default event loop: the WiFi events queue
     * behind the same loop, so the device has bigger trouble than this. The
     * update goes ahead; what the subscribers do around it is best effort. */
    ESP_LOGW(TAG, "%s not delivered: the event loop stayed full",
             id == ESPOS_EVENT_UPDATE_STARTED ? "UPDATE_STARTED" : "UPDATE_FINISHED");
}

/* expect_version: the version the user confirmed, checked against the image
 * itself (NULL for none). A safeboot hand-off carries it to the recovery,
 * where job_retry marks the recovery's own attempt at the job: only that one
 * takes the job's confirmed version, not an install asked for by hand. */
static void do_install(const char *url, const char *expect_version, bool job_retry)
{
    bool insecure;
    espos_ota_port_info_t info;
    espos_ota_port_info(&info);
    char project[32];
    running_project(&info, project);
    lock();
    insecure = s.allow_insecure;
    s.received = 0;
    s.total = 0;
    unlock();
    if (s.layout == ESPOS_OTA_LAYOUT_SINGLE) {
        set_state(ESPOS_OTA_FAILED, "no slot to install into: this partition table updates over USB only");
        return;
    }
    if (s.layout == ESPOS_OTA_LAYOUT_APP) {
        /* Claimed before the check, as below: espos_wifi checks
         * espos_ota_busy() after claiming its own update. */
        set_state(ESPOS_OTA_DOWNLOADING, NULL);
        if (coproc_busy()) {
            set_state(ESPOS_OTA_FAILED, "a radio co-processor update is running");
            return;
        }
        hand_off(url, project, insecure, expect_version);
        return;
    }
    if (s.layout == ESPOS_OTA_LAYOUT_RECOVERY && !project[0]) {
        /* With no project to match, any image signed with this key would
         * pass, another firmware's included. */
        set_state(ESPOS_OTA_FAILED, "the recovery does not know which firmware belongs here: flash it over USB");
        return;
    }
    /* The recovery installs the handed-over job with the app's settings, which
     * may differ from the ones it reads itself. */
    char job_expect[ESPOS_OTA_VERSION_MAX];
    esp_err_t expect_err = ESP_ERR_NOT_FOUND;
    bool from_job = s.layout == ESPOS_OTA_LAYOUT_RECOVERY && s.have_job && strcmp(url, s.job.url) == 0;
    if (from_job) {
        insecure = s.job.allow_insecure;
        if (job_retry) {
            expect_err = handoff_expect_load(&s.job, job_expect);
            if (expect_err == ESP_OK) {
                expect_version = job_expect;
            }
        }
#if !CONFIG_MBEDTLS_CERTIFICATE_BUNDLE && CONFIG_SECURE_SIGNED_ON_UPDATE
        /* The recovery is built without a CA bundle to leave room for the app
         * (recovery/sdkconfig.defaults), yet the app may hand over an https
         * URL. Fetching it unchecked is safe for an image the app chose: the
         * signature check in the port decides whether it is written. Without
         * signed updates nothing would, so then there is no such pass, nor
         * for an https URL typed into the recovery itself. */
        insecure = true;
#endif
    }
    /* Claimed before the check: espos_wifi claims its update before checking
     * espos_ota_busy(), so two racing starts cannot both miss each other.
     * Checked here too because auto_install queues straight onto the task,
     * past send_cmd(). */
    set_state(ESPOS_OTA_DOWNLOADING, NULL);
    if (coproc_busy()) {
        set_state(ESPOS_OTA_FAILED, "a radio co-processor update is running");
        return;
    }
    if (from_job) {
        /* Counted before the download: an attempt cut short by a reset must
         * still count, or a flaky supply retries without end. */
        espos_ota_handoff_t job = s.job;
        job.tries++;
        if (handoff_store(&job) != ESP_OK) {
            job.tries = ESPOS_OTA_HANDOFF_TRIES;
            lock();
            s.job = job;
            unlock();
            set_state(ESPOS_OTA_FAILED, "recovery: cannot record the attempt in NVS");
            return;
        }
        lock();
        s.job = job;
        unlock();
        if (expect_err != ESP_OK && expect_err != ESP_ERR_NOT_FOUND) {
            /* Charged as an attempt, so an NVS that stays unreadable ends in
             * the app booting back rather than in retries without end. */
            char e[96];
            snprintf(e, sizeof(e), "recovery: cannot read the confirmed version (%s)", esp_err_to_name(expect_err));
            lock();
            s.next_try_at = espos_ota_port_uptime_s() + espos_ota_handoff_backoff_s(job.tries);
            unlock();
            set_state(ESPOS_OTA_FAILED, e);
            return;
        }
    }
    char err_text[96] = "";
    post_update_event(ESPOS_EVENT_UPDATE_STARTED);
    espos_ota_quiesce_hook();
    esp_err_t err = espos_ota_port_install(url, insecure, project, expect_version, progress_cb, NULL, err_text, sizeof(err_text));
    espos_ota_resume_hook();
    post_update_event(ESPOS_EVENT_UPDATE_FINISHED);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "install failed: %s", err_text);
        if (s.layout == ESPOS_OTA_LAYOUT_RECOVERY) {
            /* Any failed attempt, a manual one too, may have written ota_0. */
            bool bootable = espos_ota_port_app_bootable();
            bool intact = bootable || espos_ota_port_app_intact();
            uint8_t offline = offline_rollbacks_get();
            lock();
            if (from_job) {
                s.next_try_at = espos_ota_port_uptime_s() + espos_ota_handoff_backoff_s(s.job.tries);
            }
            s.app_bootable = bootable;
            s.app_intact = intact;
            s.offline_rollbacks = offline;
            unlock();
        }
        set_state(ESPOS_OTA_FAILED, err_text);
        return;
    }
    if (s.layout == ESPOS_OTA_LAYOUT_RECOVERY) {
        /* Best effort on top of the binding: an install of the same image
         * again (back from another that never confirmed) starts fresh too. */
        (void)offline_rollbacks_set(0);
        job_drop();
    }
    set_state(ESPOS_OTA_READY, NULL);
    ESP_LOGW(TAG, "update installed, rebooting");
    vTaskDelay(pdMS_TO_TICKS(1500));    /* let the status/SSE reach the client */
    espos_ota_port_reboot();
    /* Only the host simulator returns from here; a recovery re-reads ota_0,
     * as it would after the restart. */
    if (s.layout == ESPOS_OTA_LAYOUT_RECOVERY) {
        safeboot_init();
    }
    set_state(ESPOS_OTA_IDLE, NULL);
}

/* A new image has only its deadline to reach the network, so WiFi must not
 * put off its attempts meanwhile (espos_wifi_set_verifying()). */
#if ESPOS_OTA_HAVE_WIFI
static int s_wifi_verifying = -1;
#endif
static void wifi_verifying(bool on)
{
#if ESPOS_OTA_HAVE_WIFI
    if (s_wifi_verifying != (int)on) {
        s_wifi_verifying = (int)on;
        espos_wifi_set_verifying(on);
    }
#else
    (void)on;
#endif
}

/* Also run before and after each command, not only on an idle tick: a slow
 * manifest check would otherwise hold the setting back past the deadline. */
static bool sync_wifi_verifying(void)
{
    espos_ota_port_info_t info;
    espos_ota_port_info(&info);
    bool on = info.pending_verify && !s.confirmed_this_boot;
    wifi_verifying(on);
    return on;
}

/* Confirm-or-rollback policy for a PENDING_VERIFY image; called once a second. */
static void tick_confirm(void)
{
    if (!sync_wifi_verifying()) {
        return;
    }
    uint32_t up = espos_ota_port_since_boot_s();
    bool connected = espos_net_is_up();
    bool no_station = false;
#if ESPOS_OTA_HAVE_WIFI
    espos_wifi_status_t w;
    if (espos_wifi_get_status(&w) == ESP_OK) {
        /* A slot left out while its pin cannot be read is a station network
         * after all, one this image fails to load: that must not pass for none. */
        no_station = (w.sm.state == ESPOS_WIFI_ST_UNCONFIGURED && !w.unread_pin_slots) ||
                     w.sm.state == ESPOS_WIFI_ST_DISABLED;
    }
#endif
    if (connected || (no_station && up >= NO_STA_GRACE_S)) {
        ESP_LOGI(TAG, "new image confirmed (%s), rollback cancelled", connected ? "network up" : "no station configured");
        if (espos_ota_port_mark_valid() == ESP_OK) {
            s.confirmed_this_boot = true;
            if (s.layout == ESPOS_OTA_LAYOUT_APP) {
                (void)offline_rollbacks_set(0);
            }
            wifi_verifying(false);
            publish();
        }
        return;
    }
    if (up >= (uint32_t)s.confirm_tmo_s) {
        ESP_LOGE(TAG, "new image could not reach the network in %u s: rolling back", (unsigned)up);
        if (s.layout == ESPOS_OTA_LAYOUT_APP && offline_rollbacks_get() == 0) {
            /* The rollback lands in the recovery, not an older app. Marked so
             * the recovery boots this app again once the network is back; the
             * recovery counts those boots, so a retried app that crashes
             * instead of timing out still runs out of tries. */
            (void)offline_rollbacks_set(1);
        }
        set_state(ESPOS_OTA_FAILED, "rollback: network not reached in time");
        espos_ota_port_mark_invalid_and_reboot();
        s.confirmed_this_boot = true;   /* sim: do not repeat */
        if (s.layout == ESPOS_OTA_LAYOUT_APP) {
            safeboot_init();   /* only the simulator stays up, now in the recovery */
        }
    }
}

/* The registry names each project's key by this fingerprint (signingKeyId),
 * so a fleet manager can tell before installing that an update signed with
 * another key would be refused. Here rather than in espos_ota_port_info:
 * the digest wants ~1.5 KB of stack, which this task has and an httpd handler
 * may not. A transient flash error is retried on the next tick, and a retry
 * that lands publishes, so an SSE client that saw null does not keep it. */
static void read_key_fp(bool announce)
{
    char fp[17];
    esp_err_t err = espos_ota_port_key_fp(fp);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return;
    }
    if (err == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "running image carries no signature block");
    }
    lock();
    snprintf(s.key_fp, sizeof(s.key_fp), "%s", fp);
    unlock();
    s.key_fp_done = true;
    if (announce) {
        publish();
    }
}

static void release_restart(void)
{
    lock();
    s.rolling_back = false;
    unlock();
}

/* The recovery's own restarts claim like a rollback: a co-processor update
 * that started in between must not be cut short, and one that starts after
 * the claim sees espos_ota_busy(). False, with nothing claimed, while one
 * runs: the caller tries again on a later tick. */
static bool claim_restart(void)
{
    lock();
    s.rolling_back = true;
    unlock();
    if (coproc_busy()) {
        release_restart();
        return false;
    }
    return true;
}

/* The recovery's whole job, once a second: install what the app handed over,
 * or go back to an app that can still run. */
static void tick_recovery(void)
{
    if (s.layout != ESPOS_OTA_LAYOUT_RECOVERY || s.stay || s.state == ESPOS_OTA_DOWNLOADING ||
        s.state == ESPOS_OTA_READY) {
        return;
    }
    uint32_t now = espos_ota_port_uptime_s();
    bool up = espos_net_is_up();
    if (up) {
        s.online_at = now;
    }
    if (!s.have_job && !s.app_bootable && espos_ota_recovery_retry_app(s.offline_rollbacks, s.app_intact, up)) {
        if (!claim_restart()) {
            return;   /* not counted: the retry waits for the co-processor */
        }
        /* No back mark: the app has to prove its network itself this time. */
        ESP_LOGW(TAG, "recovery: online again, booting the app that rolled back for want of a network (%u of %u)",
                 (unsigned)s.offline_rollbacks, (unsigned)ESPOS_OTA_OFFLINE_RETRIES);
        /* Counted before the boot, so whatever the app does next, a crash
         * included, uses up a try. Not counted, not booted. */
        if (offline_rollbacks_set(s.offline_rollbacks + 1) != ESP_OK) {
            ESP_LOGE(TAG, "recovery: cannot count the retry; staying for an install");
            release_restart();
            s.stay = true;
            return;
        }
        if (espos_ota_port_boot_app() != ESP_OK) {
            ESP_LOGE(TAG, "recovery: the app in ota_0 does not boot; staying for an install");
            release_restart();
            s.stay = true;
            return;
        }
        release_restart();
        safeboot_init();   /* only the simulator stays up across the "reboot" */
        return;
    }
    espos_ota_rcv_action_t a = espos_ota_recovery_decide(s.have_job ? &s.job : NULL, s.app_bootable, up,
                                                         now - s.online_at, now, s.next_try_at);
    if (a == ESPOS_OTA_RCV_INSTALL) {
        char url[ESPOS_OTA_URL_MAX];
        snprintf(url, sizeof(url), "%s", s.job.url);
        ESP_LOGW(TAG, "recovery: installing %s (attempt %u of %u)", url, (unsigned)s.job.tries + 1,
                 (unsigned)ESPOS_OTA_HANDOFF_TRIES);
        do_install(url, NULL, true);
    } else if (a == ESPOS_OTA_RCV_BOOT_APP) {
        if (!claim_restart()) {
            return;   /* the job stays, and so does the decision, for a later tick */
        }
        /* Only the app that handed over has proven itself: an image an
         * interrupted install left whole in ota_0 still has to confirm. */
        bool same_app = true;
        if (s.have_job) {
            char id[17];
            espos_ota_port_app_id(id);
            same_app = s.job.from[0] && strcmp(id, s.job.from) == 0;
            ESP_LOGW(TAG, "recovery: giving up on %s, booting the app it would have replaced", s.job.url);
            remember_skip(&s.job);
            job_drop();
        } else {
            ESP_LOGW(TAG, "recovery: no update to install, booting the app");
        }
        if (same_app && set_back_mark(true) != ESP_OK) {
            ESP_LOGW(TAG, "recovery: the app will have to confirm itself again");
        }
        if (espos_ota_port_boot_app() != ESP_OK) {
            /* Latched: the check would fail the same way every second. */
            ESP_LOGE(TAG, "recovery: the app in ota_0 does not boot; staying for an install");
            (void)set_back_mark(false);
            release_restart();
            s.stay = true;
            return;
        }
        release_restart();
        safeboot_init();   /* only the simulator stays up across the "reboot" */
    }
}

static void ota_task(void *arg)
{
    (void)arg;
    load_config();
    read_key_fp(false);
    safeboot_init();
    (void)sync_wifi_verifying();
    uint32_t boot_check_at = espos_ota_port_uptime_s() + BOOT_CHECK_DELAY_S;
    bool boot_check_done = false;
    while (1) {
        cmd_t c;
        if (xQueueReceive(s.q, &c, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (s.cfg_dirty) {
                load_config();      /* a PUT just before the command must count */
            }
            switch (c.cmd) {
            case CMD_CHECK: do_check(); break;
            case CMD_INSTALL_URL: do_install(c.url, NULL, false); break;
            case CMD_INSTALL_AVAIL: {
                char url[ESPOS_OTA_URL_MAX];
                lock();
                bool have = s.have_avail;
                bool same = !c.url[0] || (strcmp(s.avail.url, c.url) == 0 && strcmp(s.avail.version, c.version) == 0);
                snprintf(url, sizeof(url), "%s", s.avail.url);
                unlock();
                if (!have) {
                    set_state(ESPOS_OTA_FAILED, "nothing to install: check first");
                } else if (!same) {
                    set_state(ESPOS_OTA_FAILED, "the available build changed after it was confirmed");
                } else {
                    do_install(url, c.url[0] ? c.version : NULL, false);
                }
                break;
            }
            case CMD_CONFIRM:
                if (espos_ota_port_mark_valid() == ESP_OK) {
                    s.confirmed_this_boot = true;
                    if (s.layout == ESPOS_OTA_LAYOUT_APP) {
                        (void)offline_rollbacks_set(0);
                    }
                }
                publish();
                break;
            case CMD_ROLLBACK:
                /* Claimed before the check, as do_install claims its state.
                 * The state a rollback reports is FAILED, which
                 * espos_ota_busy() does not count, so the claim is its own
                 * flag, held until the reboot. */
                lock();
                s.rolling_back = true;
                unlock();
                if (coproc_busy()) {
                    lock();
                    s.rolling_back = false;
                    unlock();
                    set_state(ESPOS_OTA_FAILED, "a radio co-processor update is running");
                    break;
                }
                ESP_LOGW(TAG, "rollback requested");
                set_state(ESPOS_OTA_FAILED, "rollback requested");
                espos_ota_port_mark_invalid_and_reboot();
                /* Back here only without an image to roll back to, or on the
                 * host simulator. */
                lock();
                s.rolling_back = false;
                unlock();
                break;
            case CMD_STOP:
                s.task = NULL;
                vTaskDelete(NULL);
                return;
            }
            (void)sync_wifi_verifying();
            continue;
        }
        if (s.cfg_dirty) {
            load_config();
        }
        if (!s.key_fp_done) {
            read_key_fp(true);
        }
        tick_confirm();
        tick_recovery();
        /* periodic manifest checks: after boot once the network is up, then every check_h */
        bool up = espos_net_is_up();
        uint32_t now = espos_ota_port_uptime_s();
        /* espos_event_post drops the server-selected event when the queue
         * stays full, and the same server is never announced twice, so the
         * task also compares the selection with the one it last checked. */
        if (s.checked_signalk) {
            char probe[sizeof(s.checked_base)];
            if (espos_ota_server_url_hook("/", probe, sizeof(probe)) != ESP_OK) {
                probe[0] = '\0';
            }
            if (strcmp(probe, s.checked_base) != 0) {
                snprintf(s.checked_base, sizeof(s.checked_base), "%s", probe);
                if (probe[0]) {
                    __atomic_store_n(&s.server_selected, true, __ATOMIC_RELEASE);
                }
            }
        }
        lock();
        bool signalk_src = strcmp(s.manifest_src, "signalk") == 0;
        if (__atomic_exchange_n(&s.server_selected, false, __ATOMIC_ACQ_REL)) {
            if (signalk_src && s.next_check_at) {
                s.next_check_at = now;
            }
        }
        /* With the signalk source the server supplies the URL, so an empty
         * manifest_url is the normal setup there, not "manual only". */
        bool auto_check = s.auto_check && (s.manifest_url[0] || signalk_src) && s.layout != ESPOS_OTA_LAYOUT_RECOVERY;
        bool due = auto_check && up && ((!boot_check_done && now >= boot_check_at) || (boot_check_done && s.next_check_at && now >= s.next_check_at));
        bool busy = s.state == ESPOS_OTA_DOWNLOADING || s.state == ESPOS_OTA_VERIFYING || s.state == ESPOS_OTA_READY;
        unlock();
        if (due && !busy) {
            boot_check_done = true;
            do_check();
        }
    }
}

esp_err_t espos_ota_register_api(void);

esp_err_t espos_ota_start(void)
{
    if (s.task) {
        return ESP_OK;
    }
    /* The API goes onto the HTTP server and the confirm/rollback policy
     * watches the network; neither can be retrofitted later. */
    if (!espos_httpd_handle()) {
        ESP_LOGE(TAG, "espos_ota_start: call espos_httpd_start() first (or espos_start())");
        return ESP_ERR_INVALID_STATE;
    }
    espos_net_status_t net;
    if (espos_net_get_status(&net) != ESP_OK) {
        ESP_LOGE(TAG, "espos_ota_start: call espos_net_start() first (or espos_start())");
        return ESP_ERR_INVALID_STATE;
    }
    if (!s.lock) {
        s.lock = xSemaphoreCreateMutex();
        s.q = xQueueCreate(4, sizeof(cmd_t));
        if (!s.lock || !s.q) {
            return ESP_ERR_NO_MEM;
        }
        /* Before the API: status asked for ahead of the task must not say "ab". */
        s.layout = espos_ota_port_layout();
        espos_config_subscribe(on_config, NULL);
        if (espos_event_subscribe(ESPOS_EVENT_SK_SERVER_SELECTED, on_server_selected, NULL) != ESP_OK) {
            ESP_LOGW(TAG, "no server-selected events: with the signalk source a new server waits for check_h");
        }
        esp_err_t err = espos_ota_register_api();
        if (err != ESP_OK) {
            return err;
        }
    }
    espos_ota_port_info_t info;
    espos_ota_port_info(&info);
    ESP_LOGI(TAG, "running %s %s in %s (%s)%s", info.project, info.version, info.slot, info.state,
             info.rolled_back ? " — previous update was rolled back" : "");
    /* 8 KB words on the simulator would overflow the 16-bit depth; bytes on chips. */
    const uint32_t stack = configMINIMAL_STACK_SIZE > 3072 ? configMINIMAL_STACK_SIZE * 2 : CONFIG_ESPOS_OTA_STACK_SIZE;
    if (xTaskCreate(ota_task, "espos_ota", stack, NULL, tskIDLE_PRIORITY + 3, &s.task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void espos_ota_stop(void)
{
    if (s.task) {
        cmd_t c = { .cmd = CMD_STOP };
        xQueueSend(s.q, &c, portMAX_DELAY);
        while (s.task) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    wifi_verifying(false); /* nothing confirms or rolls back any more */
}

static esp_err_t send_cmd(int cmd, const char *url, const char *version)
{
    if (!s.q) {
        return ESP_ERR_INVALID_STATE;
    }
    if ((cmd == CMD_INSTALL_URL || cmd == CMD_INSTALL_AVAIL || cmd == CMD_ROLLBACK) && coproc_busy()) {
        return ESP_ERR_NOT_FINISHED;
    }
    lock();
    bool busy = s.state == ESPOS_OTA_CHECKING || s.state == ESPOS_OTA_DOWNLOADING || s.state == ESPOS_OTA_VERIFYING || s.state == ESPOS_OTA_READY;
    unlock();
    if (busy && cmd != CMD_CONFIRM) {
        return ESP_ERR_INVALID_STATE;
    }
    cmd_t c = { .cmd = cmd };
    if (url) {
        snprintf(c.url, sizeof(c.url), "%s", url);
    }
    if (version) {
        snprintf(c.version, sizeof(c.version), "%s", version);
    }
    return xQueueSend(s.q, &c, 0) == pdTRUE ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t espos_ota_check_now(void)
{
    return send_cmd(CMD_CHECK, NULL, NULL);
}

esp_err_t espos_ota_install_url(const char *url)
{
    if (!url || strlen(url) >= ESPOS_OTA_URL_MAX || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    return send_cmd(CMD_INSTALL_URL, url, NULL);
}

esp_err_t espos_ota_install_available(void)
{
    lock();
    bool have = s.have_avail;
    unlock();
    if (!have) {
        return ESP_ERR_NOT_FOUND;
    }
    return send_cmd(CMD_INSTALL_AVAIL, NULL, NULL);
}

esp_err_t espos_ota_install_expected(const char *version, const char *url)
{
    if (!version || !version[0] || !url || !url[0] || strlen(url) >= ESPOS_OTA_URL_MAX || strlen(version) >= ESPOS_OTA_VERSION_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    bool have = s.have_avail;
    bool same = have && strcmp(s.avail.url, url) == 0 && strcmp(s.avail.version, version) == 0;
    unlock();
    if (!have) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!same) {
        return ESP_ERR_INVALID_VERSION;
    }
    return send_cmd(CMD_INSTALL_AVAIL, url, version);
}

esp_err_t espos_ota_confirm(void)
{
    return send_cmd(CMD_CONFIRM, NULL, NULL);
}

esp_err_t espos_ota_rollback(void)
{
    /* The other slot of a safeboot app is the recovery: "rolling back" would
     * mark the only app invalid and leave the recovery with nothing to boot. */
    if (!s.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    bool safeboot = s.layout == ESPOS_OTA_LAYOUT_APP || s.layout == ESPOS_OTA_LAYOUT_RECOVERY;
    unlock();
    if (safeboot) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return send_cmd(CMD_ROLLBACK, NULL, NULL);
}

bool espos_ota_busy(void)
{
    if (!s.lock) {
        return false;
    }
    lock();
    bool busy = s.state == ESPOS_OTA_CHECKING || s.state == ESPOS_OTA_DOWNLOADING || s.state == ESPOS_OTA_VERIFYING ||
                s.state == ESPOS_OTA_READY || s.rolling_back;
    unlock();
    /* The task polls its queue once a second, and POST /ota has answered 202
     * by then: a request still waiting in the queue is an update too. */
    return busy || (s.q && uxQueueMessagesWaiting(s.q) > 0);
}

static void json_str(char *dst, size_t n, const char *src)
{
    size_t o = 0;
    for (; *src && o + 2 < n; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') {
            if (o + 3 >= n) {
                break;
            }
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c < 0x20) {
            dst[o++] = ' ';
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

/* Every field at its escaped maximum, the available build included, is ~2.2 KiB,
 * past the 2048 this used to be; a recovery's block adds up to ~0.6 KiB. */
#define STATUS_JSON_MAX 3200

/* snprintf returns what it WOULD have written; left unclamped, the next
 * append's STATUS_JSON_MAX - n goes negative and becomes a huge size_t. */
static int clamp_len(int n)
{
    if (n < 0) {
        return 0;
    }
    return n >= STATUS_JSON_MAX ? STATUS_JSON_MAX - 1 : n;
}

char *espos_ota_status_json(void)
{
    espos_ota_port_info_t info;
    espos_ota_port_info(&info);
    char *out = malloc(STATUS_JSON_MAX);
    if (!out) {
        return NULL;
    }
    lock();
    char err[200], url[520], notes[280], murl[340];
    json_str(err, sizeof(err), s.last_error);
    json_str(url, sizeof(url), s.avail.url);
    json_str(notes, sizeof(notes), s.avail.notes);
    json_str(murl, sizeof(murl),
             s.manifest_eff[0] ? s.manifest_eff : s.manifest_url);
    uint32_t now = espos_ota_port_uptime_s();
    int n;
    char last[16] = "null", next[16] = "null";
    char key_fp[20] = "null";
    if (s.key_fp[0]) {
        snprintf(key_fp, sizeof(key_fp), "\"%s\"", s.key_fp);
    }
    if (s.last_check_at) {
        snprintf(last, sizeof(last), "%u", (unsigned)(now - s.last_check_at));
    }
    if (s.next_check_at && s.auto_check) {
        snprintf(next, sizeof(next), "%d", (int)(s.next_check_at - now));
    }
    n = snprintf(out, STATUS_JSON_MAX,
                 "{\"state\":\"%s\",\"last_error\":\"%s\","
                 "\"running\":{\"version\":\"%s\",\"project\":\"%s\",\"target\":\"%s\",\"slot\":\"%s\",\"image_state\":\"%s\","
                 "\"pending_verify\":%s,\"confirmed\":%s,\"other_slot\":\"%s\",\"other_version\":\"%s\",\"rolled_back\":%s,"
                 "\"built\":\"%s %s\",\"idf\":\"%s\",\"key_fp\":%s,\"layout\":\"%s\"},"
                 "\"manifest\":{\"url\":\"%s\",\"channel\":\"%s\",\"auto_check\":%s,\"auto_install\":%s,"
                 "\"last_check_s\":%s,\"next_check_s\":%s},"
                 "\"progress\":{\"received\":%u,\"total\":%u}",
                 espos_ota_state_name(s.state), err,
                 info.version, info.project, CONFIG_IDF_TARGET, info.slot, info.state,
                 info.pending_verify && !s.confirmed_this_boot ? "true" : "false",
                 s.confirmed_this_boot || !info.pending_verify ? "true" : "false",
                 info.other_slot, info.other_version, info.rolled_back ? "true" : "false",
                 info.date, info.time, info.idf, key_fp, espos_ota_layout_name(s.layout),
                 murl, s.channel, s.auto_check ? "true" : "false", s.auto_install ? "true" : "false",
                 last, next,
                 (unsigned)s.received, (unsigned)s.total);
    n = clamp_len(n);
    if (s.have_avail) {
        n += snprintf(out + n, STATUS_JSON_MAX - n, ",\"available\":{\"version\":\"%s\",\"url\":\"%s\",\"size\":%u,\"sha256\":\"%s\",\"notes\":\"%s\",\"newer\":%s,\"expect\":true}",
                      s.avail.version, url, (unsigned)s.avail.size, s.avail.sha256, notes, s.avail.newer ? "true" : "false");
    } else {
        n += snprintf(out + n, STATUS_JSON_MAX - n, ",\"available\":null");
    }
    n = clamp_len(n);
    if (s.layout == ESPOS_OTA_LAYOUT_RECOVERY) {
        char app[70], job[520];
        json_str(app, sizeof(app), s.app_project);
        json_str(job, sizeof(job), s.have_job ? s.job.url : "");
        n += snprintf(out + n, STATUS_JSON_MAX - n, ",\"recovery\":{\"app\":\"%s\",\"job\":\"%s\",\"tries\":%u,\"max_tries\":%u}",
                      app, job, s.have_job ? (unsigned)s.job.tries : 0u, (unsigned)ESPOS_OTA_HANDOFF_TRIES);
        n = clamp_len(n);
    }
    snprintf(out + n, STATUS_JSON_MAX - n, "}");
    unlock();
    return out;
}
