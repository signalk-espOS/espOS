/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The one policy instance a device runs: the periodic tick, the task registry
 * behind espos_health_watch_task()/kick(), and the reset record. Platform
 * calls go through health_port.h so this file is the same on a chip and on
 * the host; the decisions are in health_policy.c.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "espos_health.h"
#include "espos_health_policy.h"
#include "health_port.h"

static const char *TAG = "espos_health";

static struct {
    /* Recursive: a sink reached from the tick's own report may watch, unwatch
     * or read the record, and that is the same task coming back in. */
    SemaphoreHandle_t lock;
    espos_health_policy_t policy;
    bool policy_ready; /* init done (lazily: a task may watch before the tick starts) */
    bool started;
    bool record_checked;
    bool have_record;
    espos_health_reset_record_t record;
    bool twdt_warned;
    bool streak_checked;
    bool streak_ready; /* streak is final for this boot; read without the lock */
    uint32_t streak;
    uint32_t settle_due_s; /* uptime to settle at when the timer failed; 0 = none */
} s;

static void __attribute__((constructor)) watchdog_init(void)
{
    s.lock = xSemaphoreCreateRecursiveMutex();
}

static bool lock(void)
{
    if (!s.lock) return false;
    return xSemaphoreTakeRecursive(s.lock, pdMS_TO_TICKS(500)) == pdTRUE;
}

static void unlock(void)
{
    xSemaphoreGiveRecursive(s.lock);
}

/* ------------------------------------------------------------------ port */

static uint32_t port_now_ms(void *ctx)
{
    (void)ctx;
    return espos_health_port_now_ms();
}

static uint32_t port_uptime_s(void *ctx)
{
    (void)ctx;
    return espos_health_port_uptime_s();
}

static int64_t port_unix_ms(void *ctx)
{
    (void)ctx;
    return espos_health_port_unix_ms();
}

static void port_heap(void *ctx, espos_health_heap_t *out)
{
    (void)ctx;
    espos_health_port_heap(out);
    /* The figures themselves, once per tick. Neither lowMemory nor memoryTrough
     * puts a number in the message a sink receives -- both state the threshold,
     * so that a condition which has not changed is suppressed instead of
     * republished every tick (espOS #124) -- which leaves this as the place the
     * numbers are visible to somebody watching a board decline. internal_min is
     * the one that earns its place: the other three are instantaneous and a
     * fresh sample tells you the same thing, whereas a trough is already over by
     * the time anyone reads the warning about it. */
    ESP_LOGD(TAG, "heap %u B free, internal %u B free (min %u B), largest block %u B",
             (unsigned)out->total_free, (unsigned)out->internal_free,
             (unsigned)out->internal_min, (unsigned)out->largest_block);
}

static esp_err_t port_report(void *ctx, const char *key, espos_health_state_t state, const char *message, uint32_t flags)
{
    (void)ctx;
    return espos_health_report_ex(key, state, message, flags);
}

static bool port_fatal_alarm(void *ctx, espos_health_condition_t *out)
{
    (void)ctx;
    return espos_health_fatal_alarm(out);
}

static void port_store_record(void *ctx, const espos_health_reset_record_t *rec)
{
    (void)ctx;
    espos_health_port_record_store(rec);
}

static void port_restart(void *ctx)
{
    (void)ctx;
    ESP_LOGE(TAG, "restarting: %s (%s)", s.policy.fatal.key, s.policy.fatal.message);
    espos_health_port_restart();
}

static const espos_health_policy_port_t PORT = {
    .now_ms = port_now_ms,
    .uptime_s = port_uptime_s,
    .unix_ms = port_unix_ms,
    .heap = port_heap,
    .report = port_report,
    .fatal_alarm = port_fatal_alarm,
    .store_record = port_store_record,
    .restart = port_restart,
};

/* Lock held. */
static void ensure_policy(void)
{
    if (s.policy_ready) return;
    espos_health_policy_cfg_t cfg = {
        .strikes = CONFIG_ESPOS_HEALTH_POLICY_STRIKES,
        .heap_warn_kb = CONFIG_ESPOS_HEALTH_HEAP_WARN_KB,
        .internal_warn_kb = CONFIG_ESPOS_HEALTH_INTERNAL_WARN_KB,
        .internal_alarm_kb = CONFIG_ESPOS_HEALTH_INTERNAL_ALARM_KB,
        .largest_block_alarm_kb = CONFIG_ESPOS_HEALTH_LARGEST_BLOCK_ALARM_KB,
        .internal_trough_warn_kb = CONFIG_ESPOS_HEALTH_INTERNAL_TROUGH_WARN_KB,
    };
    espos_health_policy_init(&s.policy, &PORT, NULL, &cfg);
    s.policy_ready = true;
}

/* Lock held. Once per boot: whatever the last boot left is read and the stored
 * copy cleared, so a record can never be attributed to a later, unrelated
 * reset (a panic two boots on would otherwise still show it). */
static void take_record(void)
{
    if (s.record_checked) return;
    s.record_checked = true;
    s.have_record = espos_health_port_record_take(&s.record);
    if (s.have_record) {
        ESP_LOGW(TAG, "last reset was the watchdog: %s (%s) after %u s, min internal %u B",
                 s.record.key, s.record.message, (unsigned)s.record.uptime_s, (unsigned)s.record.min_internal);
    }
}

/* No lock: one word of this boot's record, and a timeout here would leave the
 * boot settling for good, so a crash days later would extend an old streak. */
static void streak_settled(void *arg)
{
    (void)arg;
    espos_health_policy_streak_settled(espos_health_port_streak_record());
}

/* The policy's own restart has to fall inside the window, or a condition that
 * restarts every boot would never add to the streak. */
static uint32_t settle_s(void)
{
    const uint32_t restart_s =
        (uint32_t)CONFIG_ESPOS_HEALTH_POLICY_TICK_S * ((uint32_t)CONFIG_ESPOS_HEALTH_POLICY_STRIKES + 1u);
    return CONFIG_ESPOS_HEALTH_SETTLE_S > restart_s ? CONFIG_ESPOS_HEALTH_SETTLE_S : restart_s;
}

/* Lock held. Once per boot, after take_record(): the policy's own restart is a
 * software reset, and only its record tells it from a user's reboot. */
static void check_streak(void)
{
    if (s.streak_checked) return;
    s.streak_checked = true;
    const bool crashed = espos_health_port_reset_was_crash() || s.have_record;
    s.streak = espos_health_policy_streak(espos_health_port_streak_record(), crashed);
    __atomic_store_n(&s.streak_ready, true, __ATOMIC_RELEASE);
    if (s.streak > 1) {
        ESP_LOGW(TAG, "crash streak %u: %u crashes in a row, the later ones while starting", (unsigned)s.streak,
                 (unsigned)s.streak);
    } else if (s.streak) {
        ESP_LOGW(TAG, "crash streak 1: the last boot ended in a crash");
    }
    esp_err_t err = espos_health_port_after(settle_s(), streak_settled, NULL);
    if (err != ESP_OK) {
        /* The window still has to close, or a crash days later would extend
         * this streak: the policy tick and the getter settle it when due. */
        ESP_LOGE(TAG, "crash streak timer: %s; settling from the watchdog tick", esp_err_to_name(err));
        __atomic_store_n(&s.settle_due_s, espos_health_port_uptime_s() + settle_s(), __ATOMIC_RELEASE);
    }
}

/* No lock. The fallback for a failed settle timer. */
static void settle_if_due(void)
{
    const uint32_t due = __atomic_load_n(&s.settle_due_s, __ATOMIC_ACQUIRE);
    if (due && espos_health_port_uptime_s() >= due) {
        __atomic_store_n(&s.settle_due_s, 0u, __ATOMIC_RELEASE);
        streak_settled(NULL);
    }
}

/* ------------------------------------------------------------------ tick */

static void tick(void *arg)
{
    (void)arg;
    /* Before the policy, and outside this file's lock: a synthetic condition
     * whose ttl has run out should stop being reported at the first opportunity,
     * and expiring it fans out to sinks that must not run under our lock.
     *
     * Here rather than inside espos_health_policy_tick() because the policy
     * reaches the world only through its injected port, while the drill lives in
     * espos_health.c's real table -- calling it from there would reach past the
     * port a host test has substituted. */
    espos_health_test_expire();
    settle_if_due();
    if (!lock()) return;
    uint32_t strikes = espos_health_policy_tick(&s.policy);
    if (strikes && !s.policy.restarting) {
        ESP_LOGW(TAG, "strike %u/%u: %s (%s)", (unsigned)strikes, (unsigned)s.policy.cfg.strikes,
                 s.policy.fatal.key, s.policy.fatal.message);
    }
    unlock();
}

esp_err_t espos_health_policy_start(void)
{
    if (!lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = ESP_OK;
    if (!s.started) {
        take_record();
        check_streak();
        ensure_policy();
        err = espos_health_port_tick_start((uint32_t)CONFIG_ESPOS_HEALTH_POLICY_TICK_S * 1000u, tick, NULL);
        if (err == ESP_OK) {
            s.started = true;
            ESP_LOGI(TAG, "watchdog armed: tick %d s, %d strikes; internal RAM alarm below %d KB / block %d KB",
                     CONFIG_ESPOS_HEALTH_POLICY_TICK_S, CONFIG_ESPOS_HEALTH_POLICY_STRIKES,
                     CONFIG_ESPOS_HEALTH_INTERNAL_ALARM_KB, CONFIG_ESPOS_HEALTH_LARGEST_BLOCK_ALARM_KB);
        }
    }
    unlock();
    return err;
}

/* ----------------------------------------------------------- watched tasks */

esp_err_t espos_health_watch_task(const char *name, uint32_t timeout_ms)
{
    if (!name || !name[0]) return ESP_ERR_INVALID_ARG;
    if (!lock()) return ESP_ERR_TIMEOUT;
    ensure_policy();
    esp_err_t err = espos_health_policy_watch(&s.policy, espos_health_port_self(), name, timeout_ms);
    if (err == ESP_OK) {
        /* The hard stop. Its absence is not the caller's problem to solve, so
         * it is logged (once) rather than returned: the policy still watches. */
        esp_err_t werr = espos_health_port_twdt_add();
        if (werr != ESP_OK && !s.twdt_warned) {
            s.twdt_warned = true;
            ESP_LOGW(TAG, "task watchdog unavailable (%s): watched tasks are held to the policy tick only",
                     esp_err_to_name(werr));
        }
        ESP_LOGI(TAG, "watching task %s (%u ms)", name, (unsigned)timeout_ms);
    }
    unlock();
    return err;
}

esp_err_t espos_health_unwatch_task(void)
{
    if (!lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = espos_health_policy_unwatch(&s.policy, espos_health_port_self());
    if (err == ESP_OK) {
        (void)espos_health_port_twdt_delete();
    }
    unlock();
    return err;
}

void espos_health_kick(void)
{
    espos_health_port_twdt_reset();
    /* No lock, by design: this runs in the loop being watched, possibly at
     * display frame rate. The registry is written under the lock in a way a
     * concurrent scan tolerates (health_policy.c). */
    if (s.policy_ready) {
        espos_health_policy_kick(&s.policy, espos_health_port_self());
    }
}

/* ------------------------------------------------------------ reset record */

bool espos_health_last_reset(espos_health_reset_record_t *out)
{
    if (!lock()) return false;
    take_record();
    bool have = s.have_record;
    if (have && out) {
        *out = s.record;
    }
    unlock();
    return have;
}

/* ------------------------------------------------------------ crash streak */

uint32_t espos_health_crash_streak(void)
{
    /* Fixed for the boot once worked out (espos_init() does that first), so a
     * busy lock cannot turn a crash loop into a 0. */
    /* Keeps trying instead of giving up: a boot left unarmed keeps the last
     * boot's record settling, and a crash a day later would extend it. Only
     * the first call waits, and espos_init() makes it before any other task
     * can hold the lock for long; a caller that loses the race returns as soon
     * as the winner has armed. */
    while (!__atomic_load_n(&s.streak_ready, __ATOMIC_ACQUIRE)) {
        if (!s.lock) {
            /* No lock was ever created: arm anyway, since nothing else in this
             * file can run without it either. */
            ESP_LOGE(TAG, "no health lock; arming the crash streak without it");
            take_record();
            check_streak();
            break;
        }
        if (lock()) {
            take_record();
            check_streak();
            unlock();
            break;
        }
    }
    settle_if_due();
    return s.streak;
}
