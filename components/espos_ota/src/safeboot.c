/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 */
#include "safeboot.h"

#include <stdio.h>
#include <string.h>

const char *espos_ota_layout_name(espos_ota_layout_t l)
{
    switch (l) {
    case ESPOS_OTA_LAYOUT_AB: return "ab";
    case ESPOS_OTA_LAYOUT_APP: return "safeboot_app";
    case ESPOS_OTA_LAYOUT_RECOVERY: return "safeboot_recovery";
    case ESPOS_OTA_LAYOUT_SINGLE: return "single";
    default: return "?";
    }
}

espos_ota_layout_t espos_ota_layout_of(const espos_ota_slots_t *s)
{
    /* Two OTA slots win even beside a factory slot: that table needs no
     * recovery, since the app can write the slot it is not running from. */
    if (s->ota_slots >= 2) {
        return ESPOS_OTA_LAYOUT_AB;
    }
    if (s->ota_slots == 1 && s->have_factory) {
        return s->running_factory ? ESPOS_OTA_LAYOUT_RECOVERY : ESPOS_OTA_LAYOUT_APP;
    }
    return ESPOS_OTA_LAYOUT_SINGLE;
}

bool espos_ota_handoff_valid(const espos_ota_handoff_t *h)
{
    return h && h->version == ESPOS_OTA_HANDOFF_VERSION && memchr(h->url, '\0', sizeof(h->url)) && h->url[0] &&
           memchr(h->project, '\0', sizeof(h->project)) && memchr(h->build, '\0', sizeof(h->build)) &&
           memchr(h->from, '\0', sizeof(h->from));
}

uint32_t espos_ota_handoff_backoff_s(uint8_t tries)
{
    /* A server that is briefly away (the boat's Pi rebooting) is the common
     * failure; a wrong URL or a refused signature is not fixed by waiting,
     * and the cap bounds how often the slot is erased for nothing. */
    static const uint32_t steps[] = { 0, 30, 120, 600, 1800 };
    return tries < sizeof(steps) / sizeof(steps[0]) ? steps[tries] : steps[sizeof(steps) / sizeof(steps[0]) - 1];
}

espos_ota_rcv_action_t espos_ota_recovery_decide(const espos_ota_handoff_t *job, bool app_bootable, bool net_up,
                                                 uint32_t offline_s, uint32_t now_s, uint32_t next_try_s)
{
    if (job) {
        if (job->tries >= ESPOS_OTA_HANDOFF_TRIES) {
            /* Given up. Most failures (a 404, a server away for an hour, the
             * wrong project) end before the slot is erased, so the old app is
             * often still whole: run it rather than leave the boat without it. */
            return app_bootable ? ESPOS_OTA_RCV_BOOT_APP : ESPOS_OTA_RCV_STAY;
        }
        if (!net_up && app_bootable && offline_s >= ESPOS_OTA_RECOVERY_OFFLINE_S) {
            /* Nothing was erased yet, and no network may come: the recovery
             * can miss a network the app reaches (another radio config). */
            return ESPOS_OTA_RCV_BOOT_APP;
        }
        return net_up && now_s >= next_try_s ? ESPOS_OTA_RCV_INSTALL : ESPOS_OTA_RCV_WAIT;
    }
    /* No job and an app that can run: the device was switched into recovery
     * without an install (a reboot by hand, a lost record). An app the
     * bootloader fell back from stays off: booting it again would only fall
     * back again. */
    return app_bootable ? ESPOS_OTA_RCV_BOOT_APP : ESPOS_OTA_RCV_STAY;
}

bool espos_ota_recovery_retry_app(uint8_t offline_rollbacks, bool app_intact, bool net_up)
{
    return offline_rollbacks > 0 && offline_rollbacks <= ESPOS_OTA_OFFLINE_RETRIES && app_intact && net_up;
}

void espos_ota_offline_mark(espos_ota_offline_mark_t *m, uint8_t count, const char *app_id)
{
    memset(m, 0, sizeof(*m));
    m->count = count;
    snprintf(m->app, sizeof(m->app), "%s", app_id ? app_id : "");
}

uint8_t espos_ota_offline_count(const espos_ota_offline_mark_t *m, size_t len, const char *app_id)
{
    if (!m || len != sizeof(*m) || memchr(m->app, '\0', sizeof(m->app)) == NULL) {
        return 0;
    }
    return strcmp(m->app, app_id ? app_id : "") == 0 ? m->count : 0;
}
