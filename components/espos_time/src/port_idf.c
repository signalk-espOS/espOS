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
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "lwip/apps/sntp.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip_addr.h"
#include "sdkconfig.h"

#include "sntp_slots.h"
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

/* lwIP's SNTP server slots, kept by this file rather than esp_netif_sntp.
 *
 * lwIP keeps only the pointer sntp_setservername() is given, and polling
 * starts on NETWORK_UP, long after espos_time_start()'s buffers are gone, so
 * the names live here (64 bytes: time.server0/server1's maxLength + 1).
 *
 * With time.from_dhcp, every DHCP ACK -- the first lease, and every renewal of
 * it -- hands lwIP the NTP servers it carries (dhcp_set_ntp_servers()), which
 * writes them into slots 0..k-1 and clears every slot after them, configured
 * names included. esp_netif_sntp puts its names back only on a Wi-Fi GOT_IP,
 * which a renewal that keeps the address does not post. So espOS wraps
 * dhcp_set_ntp_servers() (CMakeLists.txt): each ACK lays out the slots as
 * [lease servers][time.server0, time.server1][empty], with no empty slot in
 * front of a name (lwIP waits a full retry timeout on an empty one).
 *
 * The lease servers are those of the last ACK that offered any, from any
 * interface. An ACK with none keeps them, as lwIP itself does: some routers
 * send option 42 only on the first ACK, and with Wi-Fi and Ethernet both up
 * one interface's ACK must not drop the other's server. A server from an
 * earlier network can therefore stay in front of the configured names.
 *
 * Everything below is read and written only in the TCP/IP thread, the one
 * place lwIP's slots may be touched: espos_time_port_sntp_init() and _deinit()
 * get there through esp_netif_tcpip_exec(), and lwIP calls the wrapper from
 * dhcp_recv(). */
#define SNTP_NAME_LEN 64
#define SNTP_SLOTS    ((size_t)SNTP_MAX_SERVERS)
/* An ACK's list is scanned in full: its usable servers may sit behind
 * unusable ones. */
#if CONFIG_LWIP_DHCP_GET_NTP_SRV && CONFIG_LWIP_DHCP_MAX_NTP_SERVERS > SNTP_MAX_SERVERS
#define ACK_MAX CONFIG_LWIP_DHCP_MAX_NTP_SERVERS
#else
#define ACK_MAX SNTP_MAX_SERVERS
#endif
static char s_server_names[2][SNTP_NAME_LEN];
static const char *s_names[2]; /* the filled ones of s_server_names, in order */
static size_t s_n_names;
static bool s_armed;            /* our client owns the slots */
static bool s_from_dhcp;
static size_t s_dropped_logged; /* names last reported as left out */

static espos_time_slot_t slot_read(size_t i)
{
    const char *name = sntp_getservername((u8_t)i);
    if (name) {
        return (espos_time_slot_t) { .name = name };
    }
    const ip_addr_t *a = sntp_getserver((u8_t)i);
    if (ip_addr_isany(a)) {
        return (espos_time_slot_t) { 0 };
    }
    if (!IP_IS_V4(a)) {
        return (espos_time_slot_t) { .other = true };
    }
    return (espos_time_slot_t) { .addr = ip4_addr_get_u32(ip_2_ip4(a)) };
}

/* One slot, written only when it differs: a rewrite restarts lwIP's lookup or
 * request for that slot, and a renewal usually changes nothing. */
static void slot_write(size_t i, const espos_time_slot_t *have, const espos_time_slot_t *want)
{
    if (!espos_time_slot_differs(have, want)) {
        return;
    }
    if (want->name) {
        sntp_setservername((u8_t)i, want->name);
    } else if (want->addr) {
        ip_addr_t a;
        ip_addr_set_ip4_u32_val(a, want->addr);
        sntp_setserver((u8_t)i, &a);
    } else {
        sntp_setserver((u8_t)i, NULL); /* clears the name too */
    }
}

/* Lays out every slot (sntp_slots.c has the rules); `ack` NULL when arming. */
static void place_servers(const ip4_addr_t *ack, size_t n_ack)
{
    espos_time_slot_t have[SNTP_MAX_SERVERS];
    espos_time_slot_t want[SNTP_MAX_SERVERS];
    uint32_t lease[ACK_MAX];
    for (size_t i = 0; i < SNTP_SLOTS; i++) {
        have[i] = slot_read(i);
    }
    if (n_ack > ACK_MAX) {
        n_ack = ACK_MAX;
    }
    for (size_t i = 0; i < n_ack; i++) {
        lease[i] = ip4_addr_get_u32(&ack[i]);
    }
    size_t placed = espos_time_slots_layout(have, SNTP_SLOTS, ack ? lease : NULL, n_ack, s_from_dhcp, s_names,
                                            s_n_names, want);
    size_t taken = 0;
    for (size_t i = 0; i < SNTP_SLOTS; i++) {
        slot_write(i, &have[i], &want[i]);
        taken += (!want[i].name && want[i].addr) ? 1 : 0;
    }
    size_t dropped = s_n_names - placed;
    if (dropped != s_dropped_logged) {
        s_dropped_logged = dropped;
        for (size_t i = placed; i < s_n_names; i++) {
            ESP_LOGW(TAG, "NTP server %s left out: %u slot(s) hold DHCP lease servers, CONFIG_LWIP_SNTP_MAX_SERVERS is %u",
                     s_names[i], (unsigned)taken, (unsigned)SNTP_SLOTS);
        }
    }
}

#if CONFIG_LWIP_DHCP_GET_NTP_SRV
void __real_dhcp_set_ntp_servers(u8_t num, const ip4_addr_t *servers);

/* Called by lwIP's DHCP client, in the TCP/IP thread, for every ACK with the
 * NTP servers it carries (num may be 0). Like lwIP's own call, it comes from
 * dhcp_handle_ack(), before the address conflict check binds the lease. */
void __wrap_dhcp_set_ntp_servers(u8_t num, const ip4_addr_t *servers)
{
    if (!s_armed) {
        __real_dhcp_set_ntp_servers(num, servers);
        return;
    }
    if (!s_from_dhcp) {
        return; /* time.from_dhcp off: a lease never touches the slots */
    }
    place_servers(servers, num);
}
#endif

struct sntp_arm {
    const char *in[2];
    bool from_dhcp;
};

static esp_err_t arm_api(void *ctx)
{
    const struct sntp_arm *arm = ctx;
    size_t n = 0;
    for (size_t i = 0; i < 2; i++) {
        if (arm->in[i] && *arm->in[i]) {
            snprintf(s_server_names[n], sizeof(s_server_names[n]), "%s", arm->in[i]);
            s_names[n] = s_server_names[n];
            n++;
        }
    }
    s_n_names = n;
    s_from_dhcp = arm->from_dhcp;
    s_dropped_logged = 0;
    s_armed = true;
    /* Normally no transport has an address yet and the names start at slot 0.
     * A lease that came first left its servers in front; with time.from_dhcp
     * they stay. */
    place_servers(NULL, 0);
    return ESP_OK;
}

static esp_err_t disarm_api(void *ctx)
{
    (void)ctx;
    s_armed = false;
    return ESP_OK;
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
    bool any = (server0 && *server0) || (server1 && *server1);
    if (!any && !from_dhcp) {
        return ESP_ERR_INVALID_ARG; /* nothing to ask */
    }
    /* No servers through esp_netif_sntp: this file owns lwIP's slots (above),
     * so the names never index cfg.servers[] and esp_netif_sntp never puts
     * its own copies back on top of ours.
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
    if (err != ESP_OK) {
        s_sync_cb = NULL; /* esp_netif_sntp_init() cleans up after itself */
        return err;
    }
    struct sntp_arm arm = { .in = { server0, server1 }, .from_dhcp = from_dhcp };
    err = esp_netif_tcpip_exec(arm_api, &arm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP servers not set: %s", esp_err_to_name(err));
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
    if (s_sntp_inited) {
        if (esp_netif_tcpip_exec(disarm_api, NULL) != ESP_OK) {
            ESP_LOGW(TAG, "SNTP slots not released");
            s_armed = false; /* best effort: the wrapper hands back to lwIP */
        }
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
