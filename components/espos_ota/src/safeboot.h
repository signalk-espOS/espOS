/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Safeboot: a 4 MB layout with one large app slot (ota_0) and a small
 * recovery app in the factory slot (partitions/4mb-safeboot.csv, docs/ota.md).
 * The app cannot write its own slot, so an install hands the URL to the
 * recovery through NVS and reboots into it; the recovery writes ota_0 and
 * boots it. The decisions are pure and host-tested; flash and NVS are the
 * port's and espos_ota.c's.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espos_ota_manifest.h"

typedef enum {
    ESPOS_OTA_LAYOUT_AB = 0,       /* two OTA slots: install into the other one */
    ESPOS_OTA_LAYOUT_APP,          /* safeboot, running the app in ota_0 */
    ESPOS_OTA_LAYOUT_RECOVERY,     /* safeboot, running the recovery in factory */
    ESPOS_OTA_LAYOUT_SINGLE,       /* nowhere to install: USB only */
} espos_ota_layout_t;

const char *espos_ota_layout_name(espos_ota_layout_t l);

/** What the partition table offers, as the port reads it. */
typedef struct {
    int ota_slots;          /* app partitions of subtype ota_N */
    bool have_factory;
    bool running_factory;   /* running from the factory slot */
} espos_ota_slots_t;

espos_ota_layout_t espos_ota_layout_of(const espos_ota_slots_t *s);

/* Bumped whenever the record's layout changes: an app and a recovery from
 * different espOS releases share it, and a record either side cannot read
 * must read as no record rather than as a garbled URL. */
#define ESPOS_OTA_HANDOFF_VERSION 2
#define ESPOS_OTA_HANDOFF_TRIES   5
/* A recovery that cannot reach the network this long with an app that can
 * still run boots it, rather than keep the boat without it. */
#define ESPOS_OTA_RECOVERY_OFFLINE_S 600
/* How often the recovery boots an app again that rolled itself back only
 * because it found no network. */
#define ESPOS_OTA_OFFLINE_RETRIES 3

/** The install the app hands to the recovery (NVS blob). */
typedef struct {
    uint32_t version;
    uint8_t tries;          /* failed attempts so far */
    bool allow_insecure;
    char project[32];       /* the image must carry this project name */
    char build[ESPOS_OTA_VERSION_MAX]; /* the manifest version it installs, "" for a bare URL */
    char from[17];          /* the app it replaces (espos_ota_port_app_id), "" if unknown */
    char url[ESPOS_OTA_URL_MAX];
} espos_ota_handoff_t;

/** False for a record of another version, or one that is not NUL-terminated. */
bool espos_ota_handoff_valid(const espos_ota_handoff_t *h);

/** Seconds to wait before attempt `tries` + 1 after a failure. */
uint32_t espos_ota_handoff_backoff_s(uint8_t tries);

typedef enum {
    ESPOS_OTA_RCV_WAIT = 0,     /* nothing to do yet: network down or backing off */
    ESPOS_OTA_RCV_INSTALL,      /* install the handed-off URL now */
    ESPOS_OTA_RCV_BOOT_APP,     /* no job, or one given up on, and the app in ota_0 can boot */
    ESPOS_OTA_RCV_STAY,         /* stay in recovery, serving the API for a manual install */
} espos_ota_rcv_action_t;

/**
 * What the recovery does next. job is NULL when there is no (valid) record.
 * app_bootable: ota_0 holds a complete, signed image that is neither invalid
 * nor aborted, so the bootloader did not fall back from it.
 */
espos_ota_rcv_action_t espos_ota_recovery_decide(const espos_ota_handoff_t *job, bool app_bootable, bool net_up,
                                                 uint32_t offline_s, uint32_t now_s, uint32_t next_try_s);

/**
 * Whether the recovery boots an app again that the bootloader fell back from.
 * offline_rollbacks is 0 unless the app rolled back for want of a network
 * since it last confirmed itself; then it is 1 plus the times the recovery
 * has booted it again since (whatever ended those boots).
 * app_intact: ota_0 holds a complete, correctly signed image, whatever its
 * boot state. Only once the recovery itself is online: the network was away,
 * not broken in the app, and an app whose network is broken gets
 * ESPOS_OTA_OFFLINE_RETRIES tries before the recovery stays.
 */
bool espos_ota_recovery_retry_app(uint8_t offline_rollbacks, bool app_intact, bool net_up);

/* The stored offline count names the image it belongs to (its app id, the
 * first 16 hex digits of its ELF SHA-256), so an image that replaces it
 * starts with its full retries whatever happened in between. */
typedef struct {
    uint8_t count;
    char app[17];
} espos_ota_offline_mark_t;

/** A mark of `count` for the image `app_id` ("" when ota_0 holds none). */
void espos_ota_offline_mark(espos_ota_offline_mark_t *m, uint8_t count, const char *app_id);

/**
 * The count a stored mark (`len` bytes read back) gives the image `app_id`:
 * its count when it names that image, 0 for another image or a record of the
 * wrong size. Reading for another image leaves the record as it is.
 */
uint8_t espos_ota_offline_count(const espos_ota_offline_mark_t *m, size_t len, const char *app_id);
