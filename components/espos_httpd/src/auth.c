/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * REST authentication: the port of espos_httpd_auth_policy to a device, the
 * central check every protected handler goes through (espos_httpd.c's
 * trampoline calls espos_httpd_auth_enforce), and /api/v1/auth/{login,logout,status}.
 *
 *   Authorization: Bearer <httpd.api_key>   machine clients, the designer, curl
 *   Cookie: espos_sid=<id>                   the web UI after POST /auth/login;
 *                                            EventSource sends it by itself
 *
 * Over plain http the key crosses the LAN the way the SignalK token does:
 * this stops casual and accidental access, not a sniffer (docs/security.md).
 *
 * A request on the soft-AP interface is exempt only while no key is set, or
 * while a recovery window is open; it used to be exempt always, which served
 * the whole API to anyone in radio range of an unattended access point
 * (espOS #154). The window is what the key-is-lost path uses now, and this
 * file is where physical presence is established for it: a run of power
 * cycles, counted in NVS across the cycles themselves because RTC memory does
 * not survive one.
 */
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_random.h"
#include "sdkconfig.h"
#if !CONFIG_IDF_TARGET_LINUX
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include <netinet/in.h>
#endif
#include "cJSON.h"

#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_httpd.h"
#include "espos_httpd_auth_policy.h"
#include "espos_httpd_priv.h"

static const char *TAG = "espos_auth";

#ifndef CONFIG_ESPOS_HTTPD_MAX_SESSIONS
#define CONFIG_ESPOS_HTTPD_MAX_SESSIONS 4
#endif
#ifdef CONFIG_ESPOS_HTTPD_AUTH_REQUIRED
#define AUTH_REQUIRED true
#else
#define AUTH_REQUIRED false
#endif

#if CONFIG_ESPOS_HTTPD_PORTAL_RECOVERY && !CONFIG_IDF_TARGET_LINUX
#define RECOVERY 1
/* Beside skstate rather than in the config namespace: this is not a setting,
 * it is not exported with the configuration, and an operator has no business
 * editing it. */
#define RECOVERY_NS  "httpdauth"
#define RECOVERY_KEY "pwrcycles"
#else
#define RECOVERY 0
#endif

#define COOKIE_NAME "espos_sid"
/* "Bearer " + the longest key + room to notice a longer one */
#define AUTH_HDR_MAX (7 + ESPOS_HTTPD_AUTH_KEY_MAX + 8)
#define HOST_MAX     140 /* an httpd.allowed_hosts name (128) plus ":65535" */
/* "https://" + the longest Host; a Referer is cut here too, as only its
 * authority matters */
#define ORIGIN_MAX (8 + HOST_MAX)

#define HOSTS_MAX 129 /* httpd.allowed_hosts maxLength + NUL */

static struct {
    SemaphoreHandle_t lock;
    char allowed_hosts[HOSTS_MAX];
    espos_httpd_auth_policy_t policy;
    espos_httpd_auth_session_t sessions[CONFIG_ESPOS_HTTPD_MAX_SESSIONS];
} s;

/* Settings whose last read failed. A config write that changes nothing
 * notifies no one, so requests retry them instead, at most every
 * RELOAD_RETRY_S. Changed only under the lock, so the bits match the last
 * read; decide() peeks without it. */
enum { RELOAD_KEY = 1u << 0,
       RELOAD_TTL = 1u << 1,
       RELOAD_HOSTS = 1u << 2 };
#define RELOAD_RETRY_S 5
static atomic_uint s_reload;
static _Atomic uint32_t s_reload_at;

/* Under the lock. True when this read failed and the one before did not:
 * the failure is logged once, not on every retry. */
static bool reload_mark(unsigned bit, esp_err_t err)
{
    if (err == ESP_OK) {
        atomic_fetch_and(&s_reload, ~bit);
        return false;
    }
    return (atomic_fetch_or(&s_reload, bit) & bit) == 0;
}

/* ----------------------------------------------------------------- port */

static uint32_t port_now_s(void *ctx)
{
    (void)ctx;
#if CONFIG_IDF_TARGET_LINUX
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec;
#else
    return (uint32_t)(esp_timer_get_time() / 1000000);
#endif
}

/* esp_random(): the hardware RNG on a chip, getentropy() on the linux target. */
static uint32_t port_random(void *ctx)
{
    (void)ctx;
    return esp_random();
}

static const espos_httpd_auth_port_t PORT = {
    .now_s = port_now_s,
    .random = port_random,
};

static void lock(void)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s.lock);
}

/* The loaders read the store under the lock, so that two changes in quick
 * succession cannot apply in the wrong order; espos_config calls subscribers
 * outside its own lock, so this nests no locks. A failed read of the key
 * shuts the API until a later request reads it (s_reload, see decide()):
 * the key may have just been replaced, so neither the one loaded before nor
 * an empty one may let anyone in, through the portal neither. At start the
 * same holds: the server comes up closed and the retry opens it, so one
 * failed read does not take the device off the network. */
static esp_err_t load_key(void)
{
    char key[ESPOS_HTTPD_AUTH_KEY_MAX + 1] = { 0 };
    lock();
    esp_err_t err = espos_config_get_str(ESPOS_CFG_NS_HTTPD, ESPOS_CFG_HTTPD_API_KEY, key, sizeof(key), NULL);
    if (err == ESP_OK) {
        espos_httpd_auth_policy_set_key(&s.policy, key);
    } else {
        /* The key may have changed, and a session outlives a key change
         * only by mistake. Logins while the read keeps failing are cleared
         * again at the next retry. */
        espos_httpd_auth_policy_sessions_clear(&s.policy);
    }
    bool newly = reload_mark(RELOAD_KEY, err);
    unlock();
    if (err != ESP_OK) {
        if (newly) {
            ESP_LOGE(TAG, "reading httpd.api_key failed (%s); API closed and sessions ended until it reads",
                     esp_err_to_name(err));
        }
        return err;
    }
    size_t n = strlen(key);
    if (n == 0) {
        ESP_LOGW(TAG, "no API key set: the REST API is open to the network (httpd.api_key)");
    } else if (n < ESPOS_HTTPD_AUTH_KEY_MIN) {
        ESP_LOGW(TAG, "API key is %u characters; %d or more is the minimum worth having", (unsigned)n, ESPOS_HTTPD_AUTH_KEY_MIN);
    } else {
        ESP_LOGI(TAG, "API key set: protected endpoints need Bearer or a login");
    }
    return ESP_OK;
}

static void load_hosts(void)
{
    char hosts[HOSTS_MAX] = { 0 };
    lock();
    esp_err_t err =
        espos_config_get_str(ESPOS_CFG_NS_HTTPD, ESPOS_CFG_HTTPD_ALLOWED_HOSTS, hosts, sizeof(hosts), NULL);
    if (err == ESP_OK) {
        memcpy(s.allowed_hosts, hosts, sizeof(hosts));
    }
    bool newly = reload_mark(RELOAD_HOSTS, err);
    unlock();
    if (newly) {
        ESP_LOGE(TAG, "reading httpd.allowed_hosts failed (%s); only IPs and .local names until it reads",
                 esp_err_to_name(err));
    }
}

static void load_ttl(void)
{
    int32_t ttl = 86400;
    lock();
    esp_err_t err = espos_config_get_i32(ESPOS_CFG_NS_HTTPD, ESPOS_CFG_HTTPD_SESSION_TTL_S, &ttl);
    if (err == ESP_OK) {
        espos_httpd_auth_policy_set_ttl(&s.policy, (uint32_t)ttl);
    } else if ((uint32_t)ttl < s.policy.ttl_s) {
        /* The unread value may be a shortened lifetime: until it reads, no
         * session outlives the default (filled in by the getter). */
        espos_httpd_auth_policy_set_ttl(&s.policy, (uint32_t)ttl);
    }
    bool newly = reload_mark(RELOAD_TTL, err);
    unlock();
    if (newly) {
        ESP_LOGE(TAG, "reading httpd.session_ttl_s failed (%s); new sessions last at most the default",
                 esp_err_to_name(err));
    }
}

/* ------------------------------------------------- power-cycle recovery */

#if RECOVERY
static esp_timer_handle_t s_clear_timer;
/* A non-zero count is in NVS and wants clearing once this boot has lasted. */
static bool s_cycles_stored;

static uint8_t cycles_read(void)
{
    nvs_handle_t h;
    if (nvs_open_from_partition(CONFIG_ESPOS_CONFIG_NVS_PARTITION, RECOVERY_NS, NVS_READONLY, &h) != ESP_OK) {
        return 0; /* no namespace yet: no cycles counted yet */
    }
    uint8_t n = 0;
    if (nvs_get_u8(h, RECOVERY_KEY, &n) != ESP_OK) {
        n = 0;
    }
    nvs_close(h);
    return n;
}

static void cycles_write(uint8_t n)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition(CONFIG_ESPOS_CONFIG_NVS_PARTITION, RECOVERY_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "recovery counter not stored: %s", esp_err_to_name(err));
        return;
    }
    if (nvs_set_u8(h, RECOVERY_KEY, n) == ESP_OK) {
        (void)nvs_commit(h);
        s_cycles_stored = n != 0;
    }
    nvs_close(h);
}

/* The device has been up long enough that the last power cycle was not
 * somebody at the breaker, so the run ends here. */
static void clear_cycles_task(void *arg)
{
    (void)arg;
    cycles_write(0);
    vTaskDelete(NULL);
}

static void clear_cycles_cb(void *arg)
{
    (void)arg;
    /* Writes flash, so not on the esp_timer task: that stack is 3584 bytes by
     * default and is shared by every timer in the firmware, and a flash erase
     * would hold up all of them. A task that exists for a few milliseconds,
     * once per boot, on a device that was power-cycled into this. */
    if (s_cycles_stored) {
        (void)xTaskCreate(clear_cycles_task, "authrec_clr", 3072, NULL, 3, NULL);
    }
}

static void recovery_boot_check(void)
{
    /* Once per boot. espos_httpd_start() is a no-op while the server is up,
     * but an app may stop and start it again, and counting that as a power
     * cycle would let three restarts open a window. */
    static bool checked;
    if (checked) {
        return;
    }
    checked = true;

    /* Nothing to protect and nothing to recover: an open device would only be
     * paying flash writes for it. The count starts the first time a device
     * with a key is power-cycled. */
    /* A key that cannot be read is not known to be set: this boot adds no
     * count, as for a device with none, since a window opened now could
     * outlive the setup of a first key. A count already stored is still
     * cleared by the timer below. */
    lock();
    bool unreadable = atomic_load(&s_reload) & RELOAD_KEY;
    bool configured = espos_httpd_auth_policy_configured(&s.policy);
    unlock();
    if (!unreadable && !configured) {
        return;
    }

    /* Only a power cycle counts. A watchdog reboot, a panic or a software
     * restart is not a person at the device, and a device stuck in a reboot
     * loop must not count its way into an open window. A brown-out is excluded
     * for the same reason, and it is the one worth knowing about: a supply that
     * sags instead of dropping cleanly is why somebody at the breaker can cycle
     * the power and see the count never move. Those boots leave the stored
     * count alone and let the timer below clear it. */
    const esp_reset_reason_t reason = esp_reset_reason();
    uint8_t n = cycles_read();
    s_cycles_stored = n != 0;
    if (reason != ESP_RST_POWERON) {
        ESP_LOGD(TAG, "reset reason %d is not a power cycle: portal recovery count unchanged at %u", (int)reason,
                 (unsigned)n);
    }
    if (reason == ESP_RST_POWERON && unreadable) {
        ESP_LOGW(TAG, "API key unreadable: this power cycle does not count toward portal recovery");
    }
    if (reason == ESP_RST_POWERON && !unreadable) {
        if (n < 255) {
            n++;
        }
        if (n >= CONFIG_ESPOS_HTTPD_RECOVERY_CYCLES) {
            /* Zeroed before the window opens, not after it closes: the window
             * lives in RAM, so a device that loses power mid-window would
             * otherwise open another one on its next boot, and another. */
            cycles_write(0);
            lock();
            espos_httpd_auth_policy_recovery_open(&s.policy, CONFIG_ESPOS_HTTPD_RECOVERY_WINDOW_S);
            unlock();
            ESP_LOGW(TAG, "%d power cycles: the setup access point is exempt from the API key for %d s — set a new one",
                     CONFIG_ESPOS_HTTPD_RECOVERY_CYCLES, CONFIG_ESPOS_HTTPD_RECOVERY_WINDOW_S);
            return;
        }
        cycles_write(n);
        ESP_LOGI(TAG, "power cycle %u of %d toward portal recovery", (unsigned)n, CONFIG_ESPOS_HTTPD_RECOVERY_CYCLES);
    }

    if (!s_cycles_stored) {
        return; /* nothing to clear: no timer, no task */
    }
    if (!s_clear_timer) {
        const esp_timer_create_args_t args = { .callback = clear_cycles_cb, .name = "authrec" };
        if (esp_timer_create(&args, &s_clear_timer) != ESP_OK) {
            s_clear_timer = NULL;
            return;
        }
    }
    (void)esp_timer_start_once(s_clear_timer, (uint64_t)CONFIG_ESPOS_HTTPD_RECOVERY_CLEAR_S * 1000000ULL);
}
#endif /* RECOVERY */

esp_err_t espos_httpd_auth_recovery_open(uint32_t seconds)
{
    if (!s.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    espos_httpd_auth_policy_recovery_open(&s.policy, seconds);
    /* Read back rather than echo the argument: the policy clamps to
     * ESPOS_HTTPD_AUTH_RECOVERY_MAX_S, and a log line that names a window
     * longer than the one that is actually open is the kind of thing somebody
     * later trusts. */
    uint32_t opened = espos_httpd_auth_policy_recovery_s_left(&s.policy);
    unlock();
    if (opened) {
        ESP_LOGW(TAG, "setup access point exempt from the API key for %u s", (unsigned)opened);
    } else {
        ESP_LOGI(TAG, "setup access point recovery window closed");
    }
    return ESP_OK;
}

uint32_t espos_httpd_auth_recovery_s_left(void)
{
    if (!s.lock) {
        return 0;
    }
    lock();
    uint32_t left = espos_httpd_auth_policy_recovery_s_left(&s.policy);
    unlock();
    return left;
}

esp_err_t espos_httpd_auth_init(void)
{
    if (!s.lock) {
        s.lock = xSemaphoreCreateMutex();
        if (!s.lock) {
            return ESP_ERR_NO_MEM;
        }
        espos_httpd_auth_policy_init(&s.policy, &PORT, NULL, s.sessions, CONFIG_ESPOS_HTTPD_MAX_SESSIONS, 86400,
                                     AUTH_REQUIRED);
    }
    (void)load_key(); /* a failure leaves RELOAD_KEY set: closed, retried */
    load_ttl();
    load_hosts();
#if RECOVERY
    /* At start only, so the window it may open is timed from the power
     * cycle; after load_key(), which decides whether counting applies. */
    recovery_boot_check();
#endif
    return ESP_OK;
}

void espos_httpd_auth_config_changed(const char *ns, const char *key)
{
    if (!s.lock || strcmp(ns, ESPOS_CFG_NS_HTTPD) != 0) {
        return;
    }
    if (strcmp(key, ESPOS_CFG_HTTPD_API_KEY) == 0) {
        (void)load_key();
    } else if (strcmp(key, ESPOS_CFG_HTTPD_SESSION_TTL_S) == 0) {
        load_ttl();
    } else if (strcmp(key, ESPOS_CFG_HTTPD_ALLOWED_HOSTS) == 0) {
        load_hosts();
    }
}

bool espos_httpd_auth_required(void)
{
    if (!s.lock) {
        return false;
    }
    lock();
    /* A key that cannot be read may be set: a client must expect to need one. */
    bool r = (atomic_load(&s_reload) & RELOAD_KEY) || espos_httpd_auth_policy_required(&s.policy);
    unlock();
    return r;
}

/* -------------------------------------------------------------- request */

/* The request came in on the soft-AP: its local socket address is the AP
 * netif's, and that netif is up. Looked up by interface key so espos_httpd
 * does not depend on espos_wifi; a firmware without a portal has no such
 * netif and the exemption never applies. Off on the host: the harness must
 * see the real refusals. */
#if !CONFIG_IDF_TARGET_LINUX
/* The IPv4 address of a socket address, 0 when it has none. */
static uint32_t ipv4_of(const struct sockaddr_storage *ss)
{
    uint32_t a4 = 0;
    if (ss->ss_family == AF_INET) {
        a4 = ((const struct sockaddr_in *)ss)->sin_addr.s_addr;
    }
#if CONFIG_LWIP_IPV6
    else if (ss->ss_family == AF_INET6) {
        /* The listening socket is dual-stack; a v4 peer shows as ::ffff:a.b.c.d. */
        const uint8_t *a = ((const struct sockaddr_in6 *)ss)->sin6_addr.s6_addr;
        static const uint8_t mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
        if (memcmp(a, mapped, sizeof(mapped)) == 0) {
            memcpy(&a4, a + 12, 4);
        }
    }
#endif
    return a4;
}

#endif

static bool from_portal(httpd_req_t *req)
{
#if CONFIG_IDF_TARGET_LINUX
    (void)req;
    return false;
#else
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (!ap || !esp_netif_is_netif_up(ap)) {
        return false;
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(ap, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }
    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (fd < 0 || getsockname(fd, (struct sockaddr *)&ss, &len) != 0) {
        return false;
    }
    uint32_t local = ipv4_of(&ss);
    if (local == 0 || local != info.ip.addr) {
        return false;
    }
    /* The local address alone does not say which interface a request came
     * in on. lwIP takes a packet addressed to any of the device's own
     * addresses on every interface (the weak host model), so a machine on
     * the station network or Ethernet that routes the AP address via the
     * device lands here too. Its own address is not on the AP's network,
     * and one that claims to be gets its answers sent out over the AP, so
     * the TCP handshake never completes for it. */
    len = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &len) != 0) {
        return false;
    }
    uint32_t peer = ipv4_of(&ss);
    return peer != 0 && info.netmask.addr != 0 && (peer & info.netmask.addr) == (info.ip.addr & info.netmask.addr);
#endif
}

static bool state_changing(int method)
{
    return method != HTTP_GET && method != HTTP_HEAD && method != HTTP_OPTIONS;
}

typedef struct {
    char auth[AUTH_HDR_MAX];
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    char host[HOST_MAX];
    char origin[ORIGIN_MAX];
    espos_httpd_auth_request_t rq;
} gathered_t;

/* Read what the decision needs out of the request. Header values longer
 * than the buffers are kept truncated: a truncated key is simply wrong, a
 * truncated Origin still starts with its authority. */
static void gather(httpd_req_t *req, gathered_t *g)
{
    memset(g, 0, sizeof(*g));
    g->rq.state_changing = state_changing(req->method);
    g->rq.from_portal = from_portal(req);
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Authorization", g->auth, sizeof(g->auth));
    if ((err == ESP_OK || err == ESP_ERR_HTTPD_RESULT_TRUNC) && strncasecmp(g->auth, "Bearer ", 7) == 0) {
        const char *tok = g->auth + 7;
        while (*tok == ' ') {
            tok++;
        }
        g->rq.bearer = tok;
    }
    size_t n = sizeof(g->sid);
    if (httpd_req_get_cookie_val(req, COOKIE_NAME, g->sid, &n) == ESP_OK) {
        g->rq.cookie_sid = g->sid;
    }
    /* A Host too long for the buffer is no name of this device's. */
    err = httpd_req_get_hdr_value_str(req, "Host", g->host, sizeof(g->host));
    if (err == ESP_OK) {
        g->rq.host = g->host;
    }
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        g->rq.host_foreign = true;
    }
    if (g->rq.state_changing) {
        err = httpd_req_get_hdr_value_str(req, "Origin", g->origin, sizeof(g->origin));
        if (err != ESP_OK && err != ESP_ERR_HTTPD_RESULT_TRUNC) {
            err = httpd_req_get_hdr_value_str(req, "Referer", g->origin, sizeof(g->origin));
        }
        if (err == ESP_OK || err == ESP_ERR_HTTPD_RESULT_TRUNC) {
            g->rq.origin = g->origin;
        }
    }
}

/* Every entry point that answers for the key retries the failed reads, so a
 * client that only retries a public login after a 503 recovers too. */
static void retry_failed_reads(void)
{
    unsigned pending = atomic_load(&s_reload);
    uint32_t now = port_now_s(NULL);
    if (pending && (int32_t)(now - atomic_load(&s_reload_at)) >= 0) {
        atomic_store(&s_reload_at, now + RELOAD_RETRY_S);
    } else {
        pending = 0;
    }
    if (pending & RELOAD_KEY) {
        (void)load_key();
    }
    if (pending & RELOAD_TTL) {
        load_ttl();
    }
    if (pending & RELOAD_HOSTS) {
        load_hosts();
    }
}

static espos_httpd_auth_verdict_t decide(httpd_req_t *req, espos_httpd_auth_method_t *method)
{
    retry_failed_reads();
    gathered_t g;
    gather(req, &g);
    espos_httpd_auth_method_t m = ESPOS_HTTPD_AUTH_NONE;
    espos_httpd_auth_verdict_t v = ESPOS_HTTPD_AUTH_UNAVAILABLE;
    lock();
    /* Changed only under the lock, so this is what the last reads left. A
     * key that cannot be read is judged against nothing: not the portal's
     * exemption, which depends on it, and no presented key, so none is
     * counted as a miss or told apart from another. A list that cannot be
     * read may have lost a name: trust none of them. */
    const unsigned failed = atomic_load(&s_reload);
    if (!(failed & RELOAD_KEY)) {
        if (g.rq.host) {
            g.rq.host_foreign =
                !espos_httpd_auth_host_is_device(g.rq.host, (failed & RELOAD_HOSTS) ? "" : s.allowed_hosts);
        }
        v = espos_httpd_auth_policy_decide(&s.policy, &g.rq, &m);
    }
    unlock();
    if (method) {
        *method = m;
    }
    return v;
}

static esp_err_t send_verdict(httpd_req_t *req, espos_httpd_auth_verdict_t v)
{
    switch (v) {
    case ESPOS_HTTPD_AUTH_UNAUTHORIZED:
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer realm=\"espOS\"");
        return espos_httpd_send_error(req, "401 Unauthorized", "unauthorized",
                                      "authentication required: Authorization: Bearer <key>, or log in at /api/v1/auth/login");
    case ESPOS_HTTPD_AUTH_FORBIDDEN_ORIGIN:
        return espos_httpd_send_error(req, "403 Forbidden", "forbidden",
                                      "cross-site request: Origin does not match Host");
    case ESPOS_HTTPD_AUTH_UNAVAILABLE:
        httpd_resp_set_hdr(req, "Retry-After", "5");
        return espos_httpd_send_error(req, "503 Service Unavailable", "auth_unavailable",
                                      "the API key cannot be read from the settings store; try again shortly");
    case ESPOS_HTTPD_AUTH_FORBIDDEN_HOST:
        return espos_httpd_send_error(req, "403 Forbidden", "forbidden_host",
                                      "address the device by IP or <hostname>.local, add the name to "
                                      "httpd.allowed_hosts, or set httpd.api_key");
    case ESPOS_HTTPD_AUTH_UNCONFIGURED:
        return espos_httpd_send_error(req, "403 Forbidden", "auth_unconfigured",
                                      "this build requires an API key and none is set; set httpd.api_key from the setup portal");
    case ESPOS_HTTPD_AUTH_THROTTLED: {
        char after[12];
        lock();
        uint32_t secs = espos_httpd_auth_policy_retry_after_s(&s.policy);
        unlock();
        snprintf(after, sizeof(after), "%u", (unsigned)(secs ? secs : 1));
        httpd_resp_set_hdr(req, "Retry-After", after);
        return espos_httpd_send_error(req, "429 Too Many Requests", "too_many_attempts",
                                      "too many failed keys; wait before trying again");
    }
    case ESPOS_HTTPD_AUTH_ALLOW:
    default:
        return ESP_OK;
    }
}

/* A refused request's body is never read. Left alone, esp_http_server
 * drains it on its own task once the handler returns, and a client that
 * trickles the body holds the web UI, the REST API and OTA until it is done.
 * Read only what has already arrived, without waiting, so a client that sent
 * a small body with its headers still gets the refusal rather than a reset,
 * then close. Never wait for more: the wait would be on the one server task. */
void espos_httpd_drain_refused_body(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        httpd_resp_set_hdr(req, "Connection", "close");
        return;
    }
    size_t left = req->content_len < CONFIG_ESPOS_HTTPD_MAX_BODY ? req->content_len : CONFIG_ESPOS_HTTPD_MAX_BODY;
    char sink[256];
    while (left > 0) {
        /* httpd_req_recv first hands out what came in with the headers; once
         * the socket is empty, the non-blocking read returns a timeout */
        int r = httpd_req_recv(req, sink, left < sizeof(sink) ? left : sizeof(sink));
        if (r <= 0) {
            break;
        }
        left -= (size_t)r;
    }
    fcntl(fd, F_SETFL, flags); /* the verdict is sent on a blocking socket, as always */
    httpd_resp_set_hdr(req, "Connection", "close");
}

bool espos_httpd_auth_enforce(httpd_req_t *req)
{
    if (!s.lock) {
        return true; /* not started: nothing to enforce with */
    }
    espos_httpd_auth_verdict_t v = decide(req, NULL);
    if (v == ESPOS_HTTPD_AUTH_ALLOW) {
        return true;
    }
    if (v == ESPOS_HTTPD_AUTH_UNAUTHORIZED) {
        ESP_LOGD(TAG, "%s refused: no valid credential", req->uri);
    } else {
        ESP_LOGW(TAG, "%s refused: %s", req->uri,
                 v == ESPOS_HTTPD_AUTH_THROTTLED          ? "too many failed keys"
                 : v == ESPOS_HTTPD_AUTH_FORBIDDEN_ORIGIN ? "cross-site request"
                 : v == ESPOS_HTTPD_AUTH_FORBIDDEN_HOST   ? "Host is a public name (httpd.allowed_hosts)"
                 : v == ESPOS_HTTPD_AUTH_UNAVAILABLE      ? "the API key cannot be read"
                                                          : "no API key configured");
    }
    if (req->content_len > 0) {
        espos_httpd_drain_refused_body(req);
    }
    send_verdict(req, v);
    return false;
}

bool espos_httpd_request_authenticated(httpd_req_t *req)
{
    if (!req || !s.lock) {
        return false;
    }
    return decide(req, NULL) == ESPOS_HTTPD_AUTH_ALLOW;
}

/* ------------------------------------------------------------- handlers */

static void set_cookie(httpd_req_t *req, const char *id, uint32_t max_age, char *buf, size_t size)
{
    /* HttpOnly: no script reads it. SameSite=Strict: no other site sends it,
     * not even on a top-level navigation. Path=/: the UI and the API share it. */
    snprintf(buf, size, COOKIE_NAME "=%s; HttpOnly; SameSite=Strict; Path=/; Max-Age=%u", id, (unsigned)max_age);
    httpd_resp_set_hdr(req, "Set-Cookie", buf);
}

static esp_err_t send_no_content(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

/* A public route refused before its body is read: ESP_FAIL closes the socket, as the
 * trampoline does for protected routes. ESP_OK would leave esp_http_server
 * to purge the rest of the body, blocking, on the one server task. */
static esp_err_t refused_unread_body(httpd_req_t *req)
{
    return req->content_len > 0 ? ESP_FAIL : ESP_OK;
}

/* POST /api/v1/auth/login {"key": "..."} → 204 + Set-Cookie */
static esp_err_t login_post(httpd_req_t *req)
{
    if (!espos_httpd_require_json(req)) {
        return refused_unread_body(req);
    }
    retry_failed_reads();
    lock();
    bool configured = espos_httpd_auth_policy_configured(&s.policy);
    bool required = espos_httpd_auth_policy_required(&s.policy);
    bool unreadable = atomic_load(&s_reload) & RELOAD_KEY;
    unlock();
    if (unreadable || (!configured && required)) {
        espos_httpd_drain_refused_body(req);
        send_verdict(req, unreadable ? ESPOS_HTTPD_AUTH_UNAVAILABLE : ESPOS_HTTPD_AUTH_UNCONFIGURED);
        return refused_unread_body(req);
    }
    if (!configured) {
        espos_httpd_drain_refused_body(req);
        espos_httpd_send_error(req, "409 Conflict", "auth_open", "no API key is configured; the API is open");
        return refused_unread_body(req);
    }
    char *body = NULL;
    size_t len = 0;
    if (espos_httpd_read_body(req, &body, &len) != ESP_OK) {
        return ESP_FAIL;
    }
    cJSON *j = cJSON_ParseWithLength(body, len);
    free(body);
    const cJSON *key = j ? cJSON_GetObjectItem(j, "key") : NULL;
    if (!cJSON_IsString(key)) {
        cJSON_Delete(j);
        return espos_httpd_send_error(req, "400 Bad Request", "validation", "expected {\"key\": \"...\"}");
    }
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    uint32_t ttl;
    lock();
    /* Again under the lock that opens the session: the key may have become
     * unreadable since the check above. */
    espos_httpd_auth_verdict_t v = (atomic_load(&s_reload) & RELOAD_KEY)
                                       ? ESPOS_HTTPD_AUTH_UNAVAILABLE
                                       : espos_httpd_auth_policy_check_key(&s.policy, key->valuestring);
    bool opened = v == ESPOS_HTTPD_AUTH_ALLOW && espos_httpd_auth_policy_session_open(&s.policy, sid, sizeof(sid));
    ttl = s.policy.ttl_s;
    unlock();
    cJSON_Delete(j);
    if (v != ESPOS_HTTPD_AUTH_ALLOW) {
        ESP_LOGW(TAG, "login refused: %s",
                 v == ESPOS_HTTPD_AUTH_THROTTLED     ? "too many failed keys"
                 : v == ESPOS_HTTPD_AUTH_UNAVAILABLE ? "the API key cannot be read"
                                                     : "wrong key");
        return send_verdict(req, v);
    }
    if (!opened) {
        return espos_httpd_send_error(req, "500 Internal Server Error", "no_session", "session table unavailable");
    }
    ESP_LOGI(TAG, "login: session opened (%u s)", (unsigned)ttl);
    char cookie[ESPOS_HTTPD_AUTH_SID_LEN + 80];
    set_cookie(req, sid, ttl, cookie, sizeof(cookie));
    return send_no_content(req);
}

/* POST /api/v1/auth/logout → 204, the session is gone and the cookie cleared */
static esp_err_t logout_post(httpd_req_t *req)
{
    if (!espos_httpd_require_json(req)) {
        return refused_unread_body(req);
    }
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    size_t n = sizeof(sid);
    if (httpd_req_get_cookie_val(req, COOKIE_NAME, sid, &n) == ESP_OK) {
        lock();
        espos_httpd_auth_policy_session_close(&s.policy, sid);
        unlock();
        ESP_LOGI(TAG, "logout: session closed");
    }
    char cookie[80];
    set_cookie(req, "", 0, cookie, sizeof(cookie));
    /* Nothing in the body is used, and logout is public: never wait for it. */
    if (req->content_len > 0) {
        espos_httpd_drain_refused_body(req);
    }
    esp_err_t err = send_no_content(req);
    return err != ESP_OK ? err : refused_unread_body(req);
}

/* GET /api/v1/auth/status → {"required","configured","authenticated","method","recovery_s"} */
static esp_err_t status_get(httpd_req_t *req)
{
    espos_httpd_auth_method_t m = ESPOS_HTTPD_AUTH_NONE;
    (void)decide(req, &m);
    lock();
    bool required = (atomic_load(&s_reload) & RELOAD_KEY) || espos_httpd_auth_policy_required(&s.policy);
    bool configured = espos_httpd_auth_policy_configured(&s.policy);
    /* Readable without a credential, like the rest of this endpoint: it says
     * that the portal is currently exempt, which anyone on the portal can
     * establish by making one request anyway, and an operator who has just
     * power-cycled their way in needs to see that it worked. */
    uint32_t recovery_s = espos_httpd_auth_policy_recovery_s_left(&s.policy);
    unlock();
    char body[160];
    snprintf(body, sizeof(body),
             "{\"required\":%s,\"configured\":%s,\"authenticated\":%s,\"method\":\"%s\",\"recovery_s\":%u}",
             required ? "true" : "false", configured ? "true" : "false",
             m != ESPOS_HTTPD_AUTH_NONE ? "true" : "false", espos_httpd_auth_method_str(m), (unsigned)recovery_s);
    return espos_httpd_send_json(req, NULL, body);
}

esp_err_t espos_httpd_register_auth_api(void)
{
    static const httpd_uri_t uris[] = {
        { .uri = "/api/v1/auth/login", .method = HTTP_POST, .handler = login_post },
        { .uri = "/api/v1/auth/logout", .method = HTTP_POST, .handler = logout_post },
        { .uri = "/api/v1/auth/status", .method = HTTP_GET, .handler = status_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        esp_err_t err = espos_httpd_register_ex(&uris[i], ESPOS_HTTPD_PUBLIC);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
