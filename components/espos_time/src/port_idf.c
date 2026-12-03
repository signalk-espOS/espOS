/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * time_port.h on a chip: esp_timer for the monotonic base, esp_netif_sntp for
 * the network clock, settimeofday so the rest of the system agrees with us,
 * and RTC no-init memory to carry the time across a deep sleep.
 */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_attr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "lwip/apps/sntp.h"
#include "lwip/ip_addr.h"
#include "sdkconfig.h"

#include "time_port.h"

static const char *TAG = "espos_time";

/* Chips with neither RTC fast nor RTC slow memory (none of the current
 * espOS targets, but the attribute is a hard static_assert where it is
 * missing) simply have no carry across a deep sleep. */
#if CONFIG_SOC_RTC_FAST_MEM_SUPPORTED || CONFIG_SOC_RTC_SLOW_MEM_SUPPORTED
#define HAVE_RTC_CARRY 1
#else
#define HAVE_RTC_CARRY 0
#endif

int64_t espos_time_port_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ------------------------------------------------------------- SNTP */

static void (*s_sync_cb)(int64_t unix_ms);
static bool s_sntp_inited;

/* The configured server names. lwIP keeps only the pointer it is given
 * (sntp_setservername()), and polling starts on NETWORK_UP, long after the
 * caller's buffers are gone, so the names live here for as long as the client
 * may look at them. 64 bytes is time.server0/server1's maxLength + 1. */
#define SNTP_NAME_LEN 64
static char s_server_names[2][SNTP_NAME_LEN];
static size_t s_n_names;
static bool s_from_dhcp;
static bool s_ip_handler;
static size_t s_dropped_logged; /* names last reported as left out */
#define SNTP_SLOTS ((size_t)SNTP_MAX_SERVERS)

/* Runs in the TCP/IP thread (esp_netif_tcpip_exec), the only place lwIP's
 * SNTP slots may be read and written. Puts the configured names right after
 * the servers the current lease offered and clears every slot after them.
 *
 * With time.from_dhcp, lwIP writes the servers a lease offers into slots 0..k-1
 * and clears every slot after them (dhcp_set_ntp_servers()), so the names have
 * to go back after every lease: a router reboot, a roam, an Ethernet link that
 * comes back. Counting what the lease actually wrote, instead of reserving
 * CONFIG_LWIP_DHCP_MAX_NTP_SERVERS slots, leaves no empty slot in front of the
 * names (lwIP waits a full retry timeout on an empty one) and no copy of
 * server0 in slot 0 on a network that offers no NTP server. A lease server is
 * a slot with an address and no name: sntp_setserver() clears the name, and a
 * named slot only ever holds the address its own lookup found. */
static esp_err_t place_servers(void *ctx)
{
    (void)ctx;
    size_t k = 0;
    while (s_from_dhcp && k < SNTP_SLOTS && sntp_getservername((u8_t)k) == NULL &&
           !ip_addr_isany(sntp_getserver((u8_t)k))) {
        k++;
    }
    size_t placed = 0;
    for (size_t i = k; i < SNTP_SLOTS; i++) {
        if (placed < s_n_names) {
            sntp_setservername((u8_t)i, s_server_names[placed++]);
        } else {
            sntp_setserver((u8_t)i, NULL); /* clears the name too */
        }
    }
    size_t dropped = s_n_names - placed;
    if (dropped != s_dropped_logged) {
        s_dropped_logged = dropped;
        if (dropped) {
            ESP_LOGW(TAG, "%u of the configured NTP servers left out: %u from DHCP, CONFIG_LWIP_SNTP_MAX_SERVERS is %d",
                     (unsigned)dropped, (unsigned)k, SNTP_MAX_SERVERS);
        }
    }
    return ESP_OK;
}

/* A new address on any transport may come with a new lease. Wi-Fi, Ethernet
 * and PPP each post their own event; esp_netif_sntp's own re-apply listens to
 * one of them only, so espOS does it here instead. */
static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP || id == IP_EVENT_PPP_GOT_IP) {
        (void)esp_netif_tcpip_exec(place_servers, NULL);
    }
}

/* Runs on IDF's SNTP task. esp_netif_sntp has already applied the time to the
 * system clock by the time this is called; we only forward it. */
static void on_sntp_sync(struct timeval *tv)
{
    if (s_sync_cb && tv) {
        s_sync_cb((int64_t)tv->tv_sec * 1000 + tv->tv_usec / 1000);
    }
}

esp_err_t espos_time_port_sntp_init(const char *server0, const char *server1, bool from_dhcp,
                                    void (*cb)(int64_t unix_ms))
{
    if (s_sntp_inited) {
        espos_time_port_sntp_deinit();
    }
    const char *in[2] = { server0, server1 };
    size_t n = 0;
    for (size_t i = 0; i < 2; i++) {
        if (in[i] && *in[i]) {
            snprintf(s_server_names[n], sizeof(s_server_names[n]), "%s", in[i]);
            n++;
        }
    }
    if (n == 0 && !from_dhcp) {
        return ESP_ERR_INVALID_ARG; /* nothing to ask */
    }
    s_n_names = n;
    s_from_dhcp = from_dhcp;
    s_dropped_logged = 0;
    /* No servers through esp_netif_sntp: place_servers() owns lwIP's slots, so
     * the names never index cfg.servers[] (CONFIG_LWIP_SNTP_MAX_SERVERS
     * entries) and esp_netif_sntp never re-applies them on top of ours.
     * start=false: esp_netif_sntp_init() runs during espos_time_start(), which
     * is before any transport has an address. Polling begins on the first
     * NETWORK_UP instead, so the first packet has a route to travel on.
     * wait_for_sync=false: nothing here ever blocks waiting for a server. */
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(0, {});
    cfg.start = false;
    cfg.wait_for_sync = false;
    cfg.sync_cb = on_sntp_sync;
    cfg.server_from_dhcp = from_dhcp;
    s_sync_cb = cb;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err == ESP_OK) {
        err = esp_netif_tcpip_exec(place_servers, NULL);
    }
    if (err == ESP_OK && from_dhcp && n > 0) {
        err = esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_got_ip, NULL);
        s_ip_handler = err == ESP_OK;
    }
    if (err != ESP_OK) {
        esp_netif_sntp_deinit();
        s_sync_cb = NULL;
        return err;
    }
    s_sntp_inited = true;
    return ESP_OK;
}

esp_err_t espos_time_port_sntp_start(void)
{
    if (!s_sntp_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_netif_sntp_start();
}

void espos_time_port_sntp_deinit(void)
{
    if (s_ip_handler) {
        (void)esp_event_handler_unregister(IP_EVENT, ESP_EVENT_ANY_ID, on_got_ip);
        s_ip_handler = false;
    }
    if (s_sntp_inited) {
        esp_netif_sntp_deinit();
        s_sntp_inited = false;
        s_sync_cb = NULL;
    }
}

/* ------------------------------------------------------- system clock */

void espos_time_port_set_system_time(int64_t unix_ms)
{
    struct timeval tv = {
        .tv_sec = (time_t)(unix_ms / 1000),
        .tv_usec = (suseconds_t)((unix_ms % 1000) * 1000),
    };
    if (settimeofday(&tv, NULL) != 0) {
        ESP_LOGW(TAG, "settimeofday failed");
    }
}

void espos_time_port_set_tz(const char *posix_tz)
{
    setenv("TZ", posix_tz && *posix_tz ? posix_tz : "UTC0", 1);
    tzset();
}

void espos_time_port_localtime(int64_t unix_ms, espos_time_parts_t *out)
{
    time_t secs = (time_t)(unix_ms / 1000);
    struct tm local;
    struct tm utc;
    memset(&local, 0, sizeof(local));
    memset(&utc, 0, sizeof(utc));
    localtime_r(&secs, &local);
    gmtime_r(&secs, &utc);
    out->year = local.tm_year + 1900;
    out->month = (uint8_t)(local.tm_mon + 1);
    out->day = (uint8_t)local.tm_mday;
    out->hour = (uint8_t)local.tm_hour;
    out->minute = (uint8_t)local.tm_min;
    out->second = (uint8_t)local.tm_sec;
    out->millisecond = (uint16_t)(unix_ms % 1000);
    out->wday = (uint8_t)local.tm_wday;
    out->yday = (uint16_t)local.tm_yday;
    /* Newlib's struct tm has no tm_gmtoff, so the offset is the difference
     * between the two breakdowns of the same instant. Comparing seconds-in-day
     * alone would be wrong across a date boundary (a +13 zone is already
     * tomorrow), so the day difference — always -1, 0 or +1 — is folded in. */
    int32_t local_sod = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
    int32_t utc_sod = utc.tm_hour * 3600 + utc.tm_min * 60 + utc.tm_sec;
    int32_t day_diff = 0;
    if (local.tm_year != utc.tm_year) {
        day_diff = local.tm_year > utc.tm_year ? 1 : -1;
    } else if (local.tm_yday != utc.tm_yday) {
        day_diff = local.tm_yday > utc.tm_yday ? 1 : -1;
    }
    out->utc_offset_s = local_sod - utc_sod + day_diff * 86400;
}

/* --------------------------------------------------- deep-sleep carry */

#if HAVE_RTC_CARRY

/* The magic is checked because RTC memory is uninitialised at power-on: it
 * holds whatever the last power cycle left, and reading that as a timestamp
 * would give the device a confident, arbitrary idea of the date. */
#define RTC_MAGIC 0x54494d45u /* "TIME" */

static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    int64_t unix_ms;      /* the instant when the chip went to sleep */
    uint8_t src;          /* which source it came from */
    uint32_t check;       /* magic ^ low word of unix_ms: catches a half-written record */
} s_rtc;

static uint32_t rtc_check(uint32_t magic, int64_t unix_ms, uint8_t src)
{
    return magic ^ (uint32_t)(unix_ms & 0xffffffffu) ^ ((uint32_t)src << 24);
}

void espos_time_port_rtc_store(int64_t unix_ms, espos_time_src_t src)
{
    if (unix_ms <= 0) {
        return;
    }
    s_rtc.magic = RTC_MAGIC;
    s_rtc.unix_ms = unix_ms;
    s_rtc.src = (uint8_t)src;
    s_rtc.check = rtc_check(RTC_MAGIC, unix_ms, (uint8_t)src);
}

bool espos_time_port_rtc_take(int64_t *unix_ms, espos_time_src_t *src, int64_t *age_ms)
{
    /* Only a deep-sleep wake. After a power-on, a panic or an OTA reboot the
     * record may look intact and still be arbitrarily old — a device off for a
     * month would come up certain it is still last month. */
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) {
        return false;
    }
    if (s_rtc.magic != RTC_MAGIC || s_rtc.check != rtc_check(RTC_MAGIC, s_rtc.unix_ms, s_rtc.src) ||
        s_rtc.unix_ms <= 0) {
        return false;
    }
    /* How much time the sleep itself accounted for. IDF keeps the system clock
     * running across deep sleep from the RTC timer, so gettimeofday() on this
     * boot already includes the nap; the stored instant is the floor and the
     * difference is what the chip slept. When the system clock was never set
     * (nothing ran settimeofday before the sleep) there is nothing to compare
     * against and the sleep counts as instantaneous — an underestimate that
     * only ever makes the restored time look FRESHER than it is for the
     * staleness rule, which is why that rule also measures from adoption. */
    struct timeval tv;
    int64_t sys_ms = 0;
    if (gettimeofday(&tv, NULL) == 0) {
        sys_ms = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    }
    int64_t slept = sys_ms > s_rtc.unix_ms ? sys_ms - s_rtc.unix_ms : 0;
    *age_ms = slept;
    *unix_ms = s_rtc.unix_ms + slept;
    *src = ESPOS_TIME_SRC_RTC;
    return true;
}

#else /* no RTC memory on this chip */

void espos_time_port_rtc_store(int64_t unix_ms, espos_time_src_t src)
{
    (void)unix_ms;
    (void)src;
}

bool espos_time_port_rtc_take(int64_t *unix_ms, espos_time_src_t *src, int64_t *age_ms)
{
    (void)unix_ms;
    (void)src;
    (void)age_ms;
    return false;
}

#endif
