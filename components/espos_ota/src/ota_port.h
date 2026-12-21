/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * What espos_ota needs from the platform; port_idf.c on chips, port_sim.c
 * on the linux target (no flash, downloads are only counted).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "safeboot.h"

typedef struct {
    char version[32];
    char project[32];
    char idf[32];
    char date[16];
    char time[16];
    char slot[17];            /* running partition label */
    char other_slot[17];      /* the update target */
    char state[16];           /* valid | pending_verify | new | invalid | aborted | undefined */
    bool pending_verify;      /* rollback armed for this boot */
    bool rolled_back;         /* an invalid image is recorded in the other slot */
    char other_version[32];   /* version in the other slot, if readable */
} espos_ota_port_info_t;

void espos_ota_port_info(espos_ota_port_info_t *out);

/**
 * Fingerprint of the key the running image is signed with: the first 16 hex
 * characters of the Secure Boot V2 public-key digest of its first signature
 * block. Reads flash and hashes on the caller's stack (~1.5 KB), so it runs on
 * the OTA task. ESP_ERR_NOT_FOUND: the image carries no signature block (out
 * is ""); any other error is worth retrying.
 */
esp_err_t espos_ota_port_key_fp(char out[17]);

typedef void (*espos_ota_progress_cb_t)(size_t received, size_t total, void *arg);

/**
 * Download + write + validate the image at url. Blocks. On success the boot
 * partition is switched to the new image. err_text receives a short human
 * reason on failure. Progress is reported through cb.
 *
 * expect_version, when set, is the version the user confirmed: an image
 * carrying another one is refused with ESP_ERR_INVALID_VERSION before
 * anything is written, since a publisher may replace the file behind a
 * release URL between the check and the download.
 */
esp_err_t espos_ota_port_install(const char *url, bool allow_insecure, const char *expect_project,
                                 const char *expect_version, espos_ota_progress_cb_t cb, void *arg, char *err_text, size_t err_size);

/** The version the image at url carries, read from its first bytes without
 *  writing anything. err_text as for install. */
esp_err_t espos_ota_port_peek_version(const char *url, bool allow_insecure, char version[32], char *err_text,
                                      size_t err_size);

/** Fetch a small text resource (manifest). malloc'ed, NUL-terminated. */
esp_err_t espos_ota_port_fetch(const char *url, bool allow_insecure, size_t max, char **out, size_t *len, int *status);

/** The partition table's shape, read once at boot. */
espos_ota_layout_t espos_ota_port_layout(void);

/** Safeboot: ota_0 holds a complete, correctly signed image the bootloader
 *  has not given up on. Reads the whole slot. */
bool espos_ota_port_app_bootable(void);

/** Safeboot: ota_0 holds a complete, correctly signed image, whether or not
 *  the bootloader gave up on it. Reads the whole slot. */
bool espos_ota_port_app_intact(void);

/** Safeboot: project name of the image in ota_0, "" if unreadable. */
void espos_ota_port_app_project(char out[32]);

/* Names the image in ota_0 (16 hex digits of its ELF SHA-256), "" when the
 * slot holds none. Tells the recovery whether ota_0 still holds the app that
 * handed over, or an image an interrupted install left there. */
void espos_ota_port_app_id(char out[17]);

/** Safeboot: the recovery in factory is complete and signed with a key the
 *  running app trusts, so it will accept the images the app accepts.
 *  ESP_ERR_NOT_FOUND without a factory slot or without an app in it,
 *  ESP_ERR_INVALID_VERSION when the check fails. */
esp_err_t espos_ota_port_recovery_ok(void);

/** Safeboot: boot the factory (recovery) slot next and restart. Returns only on failure (or on the host). */
esp_err_t espos_ota_port_boot_recovery(void);

/** Safeboot recovery: boot ota_0 next and restart. Returns only on failure (or on the host). */
esp_err_t espos_ota_port_boot_app(void);

esp_err_t espos_ota_port_mark_valid(void);
esp_err_t espos_ota_port_mark_invalid_and_reboot(void);
void espos_ota_port_reboot(void);
uint32_t espos_ota_port_uptime_s(void);
/* Seconds since this image booted: uptime on a device; on the simulator,
 * which stays up across its reboots, since the last one. Clocks the
 * confirmation window, while uptime keeps the task's own schedules. */
uint32_t espos_ota_port_since_boot_s(void);
