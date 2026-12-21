/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * espos_wifi state machine — pure C, no esp_wifi calls. The driver side is
 * injected through espos_wifi_port_t so the machine runs unchanged on the
 * host under test. See docs/wifi.md for the state diagram.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_ESPOS_WIFI_MAX_NETWORKS
#define ESPOS_WIFI_MAX_NETWORKS CONFIG_ESPOS_WIFI_MAX_NETWORKS
#else
#define ESPOS_WIFI_MAX_NETWORKS 4
#endif

typedef enum {
    ESPOS_WIFI_ST_DISABLED = 0,   /* sta_enabled == false */
    ESPOS_WIFI_ST_UNCONFIGURED,   /* no network has an SSID */
    ESPOS_WIFI_ST_CONNECTING,     /* connect issued, waiting for association */
    ESPOS_WIFI_ST_OBTAINING_IP,   /* associated, waiting for DHCP */
    ESPOS_WIFI_ST_CONNECTED,      /* has an IP */
    ESPOS_WIFI_ST_BACKOFF,        /* waiting before the next attempt */
} espos_wifi_state_t;

/* Our own reason codes live above the 802.11 / esp_wifi range. */
#define ESPOS_WIFI_REASON_NONE            0
#define ESPOS_WIFI_REASON_DHCP_TIMEOUT    1001
#define ESPOS_WIFI_REASON_CONNECT_TIMEOUT 1002
#define ESPOS_WIFI_REASON_LOST_IP         1003
#define ESPOS_WIFI_REASON_CONFIG_CHANGE   1004
#define ESPOS_WIFI_REASON_DISABLED        1005
/* A refusal (espos_wifi_reason_is_auth) of a 64-hex-digit password,
 * which IDF takes as the key itself. WPA2-PSK accepts that; WPA3-SAE needs
 * the passphrase, and the station picks SAE on a WPA2/WPA3 network, so such
 * a key fails there however right it is (espOS #430). */
#define ESPOS_WIFI_REASON_KEY_NOT_PASSPHRASE 1006

/* While someone uses the setup portal, the station does not start attempts:
 * in AP+STA the portal follows the station's channel, and an attempt that
 * scans every channel and tries a 2.4 and a 5 GHz access point in turn drags
 * the portal's clients off it (espOS #430). The wait ends this long after the
 * last client left, at a config write, or after ESPOS_WIFI_PORTAL_HOLD_MAX_MS,
 * when one attempt goes ahead anyway: a phone that stays on the portal without
 * anyone using it must not keep the device off its network for good. */
#define ESPOS_WIFI_PORTAL_IDLE_MS 60000u
/* The longest backoff while a new image waits for the network (`verifying`):
 * well inside any verification deadline, however long backoff_max_ms is. */
#define ESPOS_WIFI_VERIFY_BACKOFF_MAX_MS 10000u
#define ESPOS_WIFI_PORTAL_HOLD_MAX_MS    600000u

/* The access point refused the credentials: 202 (AUTH_FAIL), 15
 * (4WAY_HANDSHAKE_TIMEOUT) or ESPOS_WIFI_REASON_KEY_NOT_PASSPHRASE. Not 204
 * (HANDSHAKE_TIMEOUT), which a weak signal causes as often. Retrying does not fix
 * these, so a round that failed on nothing else waits backoff_max_ms. */
bool espos_wifi_reason_is_auth(int reason);
/* A password of exactly 64 hex digits: the key, not a passphrase. */
bool espos_wifi_psk_is_key(const char *psk);

typedef struct {
    char ssid[33];
    char psk[65];
    bool has_bssid;
    uint8_t bssid[6];
} espos_wifi_net_t;

typedef struct {
    bool sta_enabled;
    espos_wifi_net_t nets[ESPOS_WIFI_MAX_NETWORKS];
    size_t net_count;                /* nets[0..net_count) have an SSID, priority order */
    uint32_t backoff_max_ms;
    uint32_t dhcp_timeout_ms;
    uint32_t connect_timeout_ms;
    bool portal_enabled;
    uint32_t portal_after_ms;
    /* wifi.portal_online: raise the setup access point even while another
     * transport is carrying the network. Default false -- an Ethernet-only
     * device is reachable over Ethernet, so an access point adds nothing but
     * an open network it advertises for as long as it is powered (espOS #158).
     * Set it for a device whose only way in has to be the portal. */
    bool portal_online;
} espos_wifi_cfg_t;

/* Values are ABI: spelled out, appended before _MAX, never renumbered. */
typedef enum {
    ESPOS_WIFI_EV_START = 0,            /* cfg loaded; begin */
    ESPOS_WIFI_EV_STOP = 1,             /* shut down (deinit) */
    ESPOS_WIFI_EV_CONFIG = 2,           /* cfg replaced (arg = const espos_wifi_cfg_t *) */
    ESPOS_WIFI_EV_STA_CONNECTED = 3,    /* associated (arg = const espos_wifi_link_t *) */
    ESPOS_WIFI_EV_STA_DISCONNECTED = 4, /* arg = int reason (802.11/esp_wifi code) */
    ESPOS_WIFI_EV_GOT_IP = 5,           /* arg = const espos_wifi_ip_t * */
    ESPOS_WIFI_EV_LOST_IP = 6,
    ESPOS_WIFI_EV_TIMER = 7,           /* the single SM timer expired */
    ESPOS_WIFI_EV_PORTAL_CLIENT = 8,   /* arg = int station count on the portal AP */
    ESPOS_WIFI_EV_PORTAL_FAILED = 9,   /* the port could not bring the AP up */
    ESPOS_WIFI_EV_PORTAL_RECONFIG = 10, /* portal SSID/password changed */
    ESPOS_WIFI_EV_OTHER_NET = 11,      /* another transport has/lost the network (arg = const bool *up) */
    ESPOS_WIFI_EV_PORTAL_FORCE = 12,   /* app override (arg = const espos_wifi_portal_force_t *) */
    /* As STA_DISCONNECTED, while the driver keeps the station's address
     * through a drop (CONFIG_ESPOS_WIFI_KEEP_IP_S): the AP is expected back
     * within moments, so a failed round waits only the first backoff step
     * and does not add to the next one (espOS #413). arg = int reason. */
    ESPOS_WIFI_EV_STA_DISCONNECTED_HELD = 13,
    ESPOS_WIFI_EV_MAX = 14,
} espos_wifi_event_t;

/* What espos_wifi_portal_open() asked for. Not persisted: a reboot forgets it. */
typedef enum {
    ESPOS_WIFI_PORTAL_AUTO = 0, /* the policy decides (the default) */
    ESPOS_WIFI_PORTAL_UP = 1,   /* keep it up, connected or not */
    ESPOS_WIFI_PORTAL_DOWN = 2, /* keep it down, whatever the policy would do */
    ESPOS_WIFI_PORTAL_FORCE_MAX = 3,
} espos_wifi_portal_force_t;

typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    uint8_t channel;
    int8_t rssi;
} espos_wifi_link_t;

typedef struct {
    char ip[16];
    char netmask[16];
    char gateway[16];
} espos_wifi_ip_t;

/* Driver actions requested by the machine. All are called with the SM lock
 * held by the caller of espos_wifi_sm_event(); keep them short. */
typedef struct {
    esp_err_t (*connect)(void *ctx, const espos_wifi_net_t *net);
    esp_err_t (*disconnect)(void *ctx);
    esp_err_t (*portal_start)(void *ctx);
    esp_err_t (*portal_stop)(void *ctx);
    void (*arm_timer)(void *ctx, uint32_t ms);   /* one timer; re-arming replaces; must fire no earlier than now_ms()+ms */
    void (*cancel_timer)(void *ctx);
    uint32_t (*now_ms)(void *ctx);
    uint32_t (*random)(void *ctx);
    void (*status_changed)(void *ctx);           /* something observable changed */
} espos_wifi_port_t;

typedef struct {
    espos_wifi_state_t state;
    bool sta_enabled;
    int net_index;               /* network being tried / connected, -1 none */
    espos_wifi_link_t link;      /* valid in OBTAINING_IP / CONNECTED */
    espos_wifi_ip_t ip;          /* valid in CONNECTED */
    int reason;                  /* last failure reason (0 = none) */
    uint32_t backoff_until_ms;   /* valid in BACKOFF (port clock) */
    uint32_t attempt;            /* attempts since last success */
    uint32_t round;              /* full rounds over all networks since last success */
    uint32_t connected_since_ms; /* valid in CONNECTED */
    uint32_t disconnected_since_ms; /* when we last lost/lacked a connection */
    uint32_t connect_count;
    uint32_t disconnect_count;
    bool portal_active;
    int portal_clients;
    /* What espos_wifi_portal_open() last asked for. Kept here rather than
     * beside the machine's own fields so that it is reported by construction:
     * a request that silently decides whether an access point exists, and that
     * nothing could observe, cost a reader the one fact they needed
     * (espOS #162 review). */
    espos_wifi_portal_force_t portal_force;
    /* In BACKOFF: the next attempt waits for the setup portal's user
     * (ESPOS_WIFI_PORTAL_IDLE_MS); backoff_until_ms is when it goes at the
     * latest. */
    bool portal_hold;
    /* Bit i: an attempt on cfg.nets[i] failed on its credentials
     * (espos_wifi_reason_is_auth). Cleared by a connection to it, or by a
     * config change that touches it; a later attempt that fails otherwise
     * (no AP in range, a weak link) says nothing about the password and
     * leaves it set. */
    uint8_t refused_mask;
} espos_wifi_sm_status_t;

typedef struct espos_wifi_sm {
    const espos_wifi_port_t *port;
    void *port_ctx;
    espos_wifi_cfg_t cfg;
    espos_wifi_sm_status_t st;
    bool started;
    bool timer_is_dhcp;          /* which timeout the armed timer represents */
    bool timer_is_portal;
    uint32_t portal_due_ms;      /* when the portal should come up (0 = not scheduled) */
    uint32_t state_due_ms;       /* deadline of the armed state timeout (0 = none) */
    uint32_t timer_due_ms;       /* deadline of the armed timer (0 = none); early fires are stale */
    /* An esp_wifi_connect() is outstanding. Distinct from state == CONNECTING,
     * which stays set between the attempts of a round: the portal must not be
     * raised inside an association (espOS #144) but must be raised in the gap
     * between two of them.
     *
     * Appended rather than inserted: a mid-struct field shifts every later
     * member's offset, so a caller built against the old header reads the wrong
     * ones. Appending changes only sizeof -- still an ABI break, hence the bump,
     * but the narrower kind. */
    bool connect_in_flight;
    /* Another transport (Ethernet today) is carrying the network. Fed in by
     * ESPOS_WIFI_EV_OTHER_NET rather than read here: this machine never calls
     * out, which is what lets it run on the host. */
    bool other_net_up;
    /* A failure of the running round was not an auth failure: the round's
     * backoff is the usual one, not backoff_max_ms. */
    bool round_not_auth;
    uint32_t portal_idle_since_ms; /* when the last portal client left (0 = none since the portal came up) */
    uint32_t portal_hold_since_ms; /* when the running portal hold began (0 = none) */
    /* A new firmware image must reach the network before its verification
     * deadline (espos_wifi_set_verifying()): no portal hold, and a round the
     * password failed waits the usual backoff, not backoff_max_ms. */
    bool verifying;
    /* The portal went down under a hold: the attempt it made due goes once,
     * whatever a client event delivered late says (cleared by the attempt). */
    bool hold_released;
} espos_wifi_sm_t;

void espos_wifi_sm_init(espos_wifi_sm_t *sm, const espos_wifi_port_t *port, void *port_ctx,
                        const espos_wifi_cfg_t *cfg);
void espos_wifi_sm_event(espos_wifi_sm_t *sm, espos_wifi_event_t ev, const void *arg);
/* See `verifying`. Turning it on during a backoff starts the next attempt
 * at once, ending any portal hold. */
void espos_wifi_sm_set_verifying(espos_wifi_sm_t *sm, bool verifying);
/* Forgets a portal departure once its idle window is over. Call it every
 * few seconds: a stamp kept through a long connection would read as recent
 * once the 32-bit clock wraps (49 days), and hold a later retry. */
void espos_wifi_sm_expire_idle(espos_wifi_sm_t *sm);
const espos_wifi_sm_status_t *espos_wifi_sm_status(const espos_wifi_sm_t *sm);
/* Remaining backoff in ms (0 if not in BACKOFF). */
uint32_t espos_wifi_sm_backoff_remaining_ms(const espos_wifi_sm_t *sm);

const char *espos_wifi_state_str(espos_wifi_state_t s);
/* Human explanation for a disconnect reason (esp_wifi codes and ours). */
const char *espos_wifi_reason_str(int reason);
/** "auto", "up" or "down"; "auto" for a value outside the enum. */
const char *espos_wifi_portal_force_str(espos_wifi_portal_force_t f);
/* Deprecated: espos_net_backoff_ms() (espos_net.h) is the same curve — 1 s ·
 * 2^round, capped, ±25 % jitter, floor 250 ms — for every retry loop in espOS.
 * Kept as a standalone copy so the state machine has no dependency and builds
 * on its own in test/host/espos_wifi_test; removed in 0.9. */
uint32_t espos_wifi_backoff_ms(uint32_t round, uint32_t cap_ms, uint32_t rnd);

#ifdef __cplusplus
}
#endif
