/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * espos_httpd authentication policy, driven with a fake port.
 *
 * The properties that matter: nothing is judged while no key is set (unless
 * the build requires one), the portal is exempt only while there is no key to
 * present or a recovery window is open (espOS #154), a key compares
 * whole and only whole, a session lives exactly its lifetime and the table
 * evicts the one idle longest, a new key ends every session, five misses
 * within the window lock every key check out for the lockout time and no
 * fewer do, and a cookie's write needs an Origin whose authority is the
 * Host's, and nothing reached without a credential answers to a Host that
 * names another site (DNS rebinding). The clock is a number the tests move.
 */
#include <string.h>

#include "espos_httpd_auth_policy.h"
#include "unity.h"

#define KEY   "correct-horse-battery"
#define SLOTS 3

static struct {
    uint32_t now_s;
    uint32_t rnd;
} F;

static uint32_t f_now_s(void *ctx)
{
    (void)ctx;
    return F.now_s;
}

/* Distinct per call and reproducible: every id differs, every run matches. */
static uint32_t f_random(void *ctx)
{
    (void)ctx;
    F.rnd = F.rnd * 1664525u + 1013904223u;
    return F.rnd;
}

static const espos_httpd_auth_port_t PORT = { .now_s = f_now_s, .random = f_random };
static espos_httpd_auth_session_t sessions[SLOTS];
static espos_httpd_auth_policy_t P;

static void fresh(uint32_t ttl_s, bool require_key, const char *key)
{
    memset(&F, 0, sizeof(F));
    F.now_s = 1000;
    F.rnd = 7;
    espos_httpd_auth_policy_init(&P, &PORT, NULL, sessions, SLOTS, ttl_s, require_key);
    espos_httpd_auth_policy_set_key(&P, key);
}

static espos_httpd_auth_verdict_t decide(const espos_httpd_auth_request_t *rq, espos_httpd_auth_method_t *m)
{
    espos_httpd_auth_method_t tmp;
    return espos_httpd_auth_policy_decide(&P, rq, m ? m : &tmp);
}

static void login(char *sid)
{
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_open(&P, sid, ESPOS_HTTPD_AUTH_SID_LEN + 1));
}

/* ------------------------------------------------------------ open device */

TEST_CASE("no key: everything is allowed and nothing is judged", "[auth]")
{
    fresh(3600, false, "");
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_configured(&P));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_required(&P));
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    /* a client configured with a key against a device that has none yet */
    rq.bearer = "whatever";
    rq.state_changing = true;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_throttled(&P));
    /* a key check without a key is a miss but not a strike */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, espos_httpd_auth_policy_check_key(&P, "x"));
    TEST_ASSERT_EQUAL(0, P.fail_count);
}

TEST_CASE("no key but the build requires one: 403 everywhere but the portal", "[auth]")
{
    fresh(3600, true, "");
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_required(&P));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_configured(&P));
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .bearer = "anything" };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNCONFIGURED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    rq.from_portal = true;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_PORTAL, m);
}

/* ------------------------------------------------------------------ bearer */

TEST_CASE("bearer: the whole key or nothing", "[auth]")
{
    fresh(3600, false, KEY);
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_configured(&P));
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    rq.bearer = KEY;
    rq.state_changing = true; /* no Origin needed for a bearer */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_BEARER, m);
    /* four misses: one short of the lockout, which has a test of its own */
    static const char *misses[] = { "", "correct-horse", "correct-horse-battery-staple", "Correct-horse-battery" };
    for (size_t i = 0; i < sizeof(misses) / sizeof(misses[0]); i++) {
        rq.bearer = misses[i];
        TEST_ASSERT_EQUAL_MESSAGE(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m), misses[i]);
        TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    }
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_throttled(&P));
    rq.bearer = KEY; /* a hit clears the count */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    /* a wrong bearer is refused even next to a live cookie */
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    login(sid);
    rq.bearer = "wrong";
    rq.cookie_sid = sid;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    /* and the portal does not rescue it either, now that a key is set */
    rq.from_portal = true;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
}

/* ----------------------------------------------------------------- portal */

TEST_CASE("portal: exempt while no key is set, judged once there is one", "[auth][portal]")
{
    fresh(3600, false, "");
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .from_portal = true, .state_changing = true };
    /* Setting the first key is the one thing this has to keep working. */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_PORTAL, m);

    /* The moment a key exists, the access point is just another network: it is
     * open by default and espos_wifi raises it unattended, so being on it is
     * not evidence of anybody standing at the device (espOS #154). */
    espos_httpd_auth_policy_set_key(&P, KEY);
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);

    /* The key works there like anywhere else. */
    rq.bearer = KEY;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_BEARER, m);
}

TEST_CASE("portal: a wrong key on the portal is counted and locks out", "[auth][portal]")
{
    fresh(3600, false, KEY);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .from_portal = true, .bearer = "wrong" };
    /* It used to be impossible to guess at a key from the portal because the
     * portal never looked at one. Now that it does, the throttle has to cover
     * it, or the access point is where an attacker guesses without limit. */
    for (int i = 0; i < ESPOS_HTTPD_AUTH_FAIL_MAX; i++) {
        TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    }
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_throttled(&P));
    rq.bearer = KEY;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_THROTTLED, decide(&rq, &m));
}

TEST_CASE("recovery: the window exempts the portal and then expires", "[auth][portal]")
{
    fresh(3600, false, KEY);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .from_portal = true, .state_changing = true };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(0, espos_httpd_auth_policy_recovery_s_left(&P));

    espos_httpd_auth_policy_recovery_open(&P, 600);
    TEST_ASSERT_EQUAL_UINT32(600, espos_httpd_auth_policy_recovery_s_left(&P));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_PORTAL, m);

    F.now_s += 599;
    TEST_ASSERT_EQUAL_UINT32(1, espos_httpd_auth_policy_recovery_s_left(&P));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));

    /* Both bounds: open at 599 s, shut at 600. */
    F.now_s += 1;
    TEST_ASSERT_EQUAL_UINT32(0, espos_httpd_auth_policy_recovery_s_left(&P));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
}

TEST_CASE("recovery: the window never reaches the station side", "[auth][portal]")
{
    fresh(3600, false, KEY);
    espos_httpd_auth_policy_recovery_open(&P, 600);
    espos_httpd_auth_method_t m;
    /* The whole point is physical presence. A request that came in over the
     * boat's network has proved nothing, window or no window. */
    espos_httpd_auth_request_t rq = { .state_changing = true };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    rq.bearer = "wrong";
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
}

TEST_CASE("recovery: a lockout does not shut the window", "[auth][portal]")
{
    fresh(3600, false, KEY);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .bearer = "wrong" };
    for (int i = 0; i < ESPOS_HTTPD_AUTH_FAIL_MAX; i++) {
        (void)decide(&rq, &m);
    }
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_throttled(&P));
    /* Being locked out is one of the things somebody power-cycles their way in
     * to fix, so the window is decided before any key is compared. */
    espos_httpd_auth_policy_recovery_open(&P, 600);
    espos_httpd_auth_request_t portal = { .from_portal = true, .state_changing = true };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&portal, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_PORTAL, m);
}

TEST_CASE("recovery: opening with 0 closes it, and a re-open replaces it", "[auth][portal]")
{
    fresh(3600, false, KEY);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .from_portal = true };

    espos_httpd_auth_policy_recovery_open(&P, 600);
    espos_httpd_auth_policy_recovery_open(&P, 60); /* shorter wins: it replaces */
    TEST_ASSERT_EQUAL_UINT32(60, espos_httpd_auth_policy_recovery_s_left(&P));

    espos_httpd_auth_policy_recovery_open(&P, 0);
    TEST_ASSERT_EQUAL_UINT32(0, espos_httpd_auth_policy_recovery_s_left(&P));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
}

TEST_CASE("recovery: a fresh policy has no window, and init clears one", "[auth][portal]")
{
    fresh(3600, false, KEY);
    TEST_ASSERT_EQUAL_UINT32(0, espos_httpd_auth_policy_recovery_s_left(&P));
    espos_httpd_auth_policy_recovery_open(&P, 600);
    /* A re-init must not inherit it: espos_httpd_auth_init() runs once, but a
     * host test and a restarted server both re-init the same object. */
    fresh(3600, false, KEY);
    TEST_ASSERT_EQUAL_UINT32(0, espos_httpd_auth_policy_recovery_s_left(&P));
}

TEST_CASE("recovery: an absurd duration is clamped, not inverted", "[auth][portal]")
{
    fresh(3600, false, KEY);
    /* The deadline is a signed difference on a wrapping clock, so a window of
     * more than INT32_MAX seconds would read as already past: a caller asking
     * for one would get a window that was SHUT, which is the wrong way for
     * this mistake to fail. */
    espos_httpd_auth_policy_recovery_open(&P, 0xFFFFFFFFu);
    TEST_ASSERT_EQUAL_UINT32(ESPOS_HTTPD_AUTH_RECOVERY_MAX_S, espos_httpd_auth_policy_recovery_s_left(&P));
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .from_portal = true };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
}

TEST_CASE("recovery: a window survives the clock wrapping", "[auth][portal]")
{
    fresh(3600, false, KEY);
    /* now_s is monotonic seconds that wrap; the deadline is compared as a
     * signed difference, so a window opened just before the wrap still
     * closes 600 s later and not 136 years later. */
    F.now_s = 0xFFFFFF00u;
    espos_httpd_auth_policy_recovery_open(&P, 600);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .from_portal = true };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    F.now_s += 599; /* wrapped */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    F.now_s += 1;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
}

/* ---------------------------------------------------------------- sessions */

TEST_CASE("session: 32 hex chars, distinct, valid for its lifetime", "[auth]")
{
    fresh(100, false, KEY);
    char a[ESPOS_HTTPD_AUTH_SID_LEN + 1], b[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    login(a);
    login(b);
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_SID_LEN, strlen(a));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_SID_LEN, strspn(a, "0123456789abcdef"));
    TEST_ASSERT_NOT_EQUAL(0, strcmp(a, b));
    TEST_ASSERT_EQUAL(2, espos_httpd_auth_policy_sessions_live(&P));
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, a));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, "00000000000000000000000000000000"));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, ""));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, NULL));
    char prefix[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    memcpy(prefix, a, sizeof(prefix));
    prefix[ESPOS_HTTPD_AUTH_SID_LEN - 1] = '\0'; /* one short */
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, prefix));
    F.now_s += 99;
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, a));
    F.now_s += 1; /* exactly the lifetime: gone */
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, a));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, b));
    TEST_ASSERT_EQUAL(0, espos_httpd_auth_policy_sessions_live(&P));
    /* a use does not extend the life: the lifetime is from the login */
    login(a);
    F.now_s += 60;
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, a));
    F.now_s += 40;
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, a));
}

TEST_CASE("session: cookie decision, close, a new key ends them all", "[auth]")
{
    fresh(3600, false, KEY);
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    login(sid);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .cookie_sid = sid };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_COOKIE, m);
    espos_httpd_auth_policy_session_close(&P, sid);
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    espos_httpd_auth_policy_session_close(&P, sid); /* twice is fine */
    login(sid);
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    espos_httpd_auth_policy_set_key(&P, "another-key-entirely");
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(0, espos_httpd_auth_policy_sessions_live(&P));
    /* clearing the key reopens the device; a stale cookie is simply ignored */
    espos_httpd_auth_policy_set_key(&P, NULL);
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
}

TEST_CASE("session table: full evicts the one idle longest", "[auth]")
{
    fresh(3600, false, KEY);
    char a[ESPOS_HTTPD_AUTH_SID_LEN + 1], b[ESPOS_HTTPD_AUTH_SID_LEN + 1], c[ESPOS_HTTPD_AUTH_SID_LEN + 1],
        d[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    login(a);
    F.now_s += 1;
    login(b);
    F.now_s += 1;
    login(c);
    TEST_ASSERT_EQUAL(SLOTS, espos_httpd_auth_policy_sessions_live(&P));
    F.now_s += 1;
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, a)); /* a is now the most recent */
    F.now_s += 1;
    login(d); /* b has been idle longest */
    TEST_ASSERT_EQUAL(SLOTS, espos_httpd_auth_policy_sessions_live(&P));
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, a));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, b));
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, c));
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, d));
    /* an expired slot is reused before anyone live is evicted */
    fresh(10, false, KEY);
    login(a);
    F.now_s += 10;
    login(b);
    login(c);
    login(d);
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_valid(&P, a));
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, b));
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_session_valid(&P, d));
}

TEST_CASE("no session table: login fails, nothing else does", "[auth]")
{
    memset(&F, 0, sizeof(F));
    espos_httpd_auth_policy_init(&P, &PORT, NULL, NULL, 0, 3600, false);
    espos_httpd_auth_policy_set_key(&P, KEY);
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_open(&P, sid, sizeof(sid)));
    TEST_ASSERT_EQUAL(0, espos_httpd_auth_policy_sessions_live(&P));
    espos_httpd_auth_request_t rq = { .bearer = KEY };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, NULL));
    /* and a too-small buffer is refused rather than overrun */
    fresh(3600, false, KEY);
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_session_open(&P, sid, ESPOS_HTTPD_AUTH_SID_LEN));
}

/* ------------------------------------------------------------------ origin */

TEST_CASE("cookie writes need Origin (or Referer) host == Host", "[auth]")
{
    fresh(3600, false, KEY);
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    login(sid);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .cookie_sid = sid, .host = "192.168.1.42" };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m)); /* a read */
    rq.state_changing = true;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_FORBIDDEN_ORIGIN, decide(&rq, &m)); /* no Origin at all */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_COOKIE, m);                        /* it did authenticate */
    rq.origin = "http://evil.example";
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_FORBIDDEN_ORIGIN, decide(&rq, &m));
    rq.origin = "http://192.168.1.42";
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    rq.origin = "http://192.168.1.42/config#httpd"; /* a Referer */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    rq.host = NULL;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_FORBIDDEN_ORIGIN, decide(&rq, &m));
}

TEST_CASE("origin matching: authority only, case-insensitive, default port dropped", "[auth]")
{
    TEST_ASSERT_TRUE(espos_httpd_auth_origin_matches("http://boat.local", "boat.local"));
    TEST_ASSERT_TRUE(espos_httpd_auth_origin_matches("HTTP://Boat.Local", "boat.local"));
    TEST_ASSERT_TRUE(espos_httpd_auth_origin_matches("http://boat.local:80", "boat.local"));
    TEST_ASSERT_TRUE(espos_httpd_auth_origin_matches("http://boat.local", "boat.local:80"));
    TEST_ASSERT_TRUE(espos_httpd_auth_origin_matches("http://10.0.0.2:8080", "10.0.0.2:8080"));
    TEST_ASSERT_TRUE(espos_httpd_auth_origin_matches("http://10.0.0.2:8080/wifi?x=1#y", "10.0.0.2:8080"));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("http://10.0.0.2:8080", "10.0.0.2"));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("http://10.0.0.2", "10.0.0.20"));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("http://10.0.0.20", "10.0.0.2"));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("null", "boat.local"));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("", "boat.local"));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches(NULL, "boat.local"));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("http://boat.local", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("http://boat.local", ""));
    TEST_ASSERT_FALSE(espos_httpd_auth_origin_matches("http://", "boat.local"));
}

/* ------------------------------------------------------------ DNS rebinding */

TEST_CASE("rebinding: a foreign Host is refused where no credential is needed", "[auth][host]")
{
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .host = "evil.example", .host_foreign = true };

    fresh(3600, false, ""); /* open device */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_FORBIDDEN_HOST, decide(&rq, &m));
    rq.state_changing = true;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_FORBIDDEN_HOST, decide(&rq, &m));
    rq.from_portal = true; /* the setup network's exemption is no credential either */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_FORBIDDEN_HOST, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    rq.host_foreign = false;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_PORTAL, m);

    fresh(3600, true, ""); /* a build that requires a key still says so first */
    rq.from_portal = false;
    rq.host_foreign = true;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNCONFIGURED, decide(&rq, &m));

    /* A recovery window is an exemption too: a foreign Host does not get it,
     * and is judged by the key like anywhere else. */
    fresh(3600, false, KEY);
    espos_httpd_auth_policy_recovery_open(&P, 600);
    rq.from_portal = true;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    rq.bearer = KEY;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_BEARER, m);
    rq.bearer = NULL;
    rq.host_foreign = false;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_PORTAL, m);
}

/* With a key, the page has no credential to present: the key decides, and a
 * name the owner reaches the device by keeps working. */
TEST_CASE("rebinding: with a key set, Host does not matter", "[auth][host]")
{
    fresh(3600, false, KEY);
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .host = "cockpit.fritz.box", .host_foreign = true };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&rq, &m));
    rq.bearer = KEY;
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_BEARER, m);
}

TEST_CASE("host names: addresses, local names and the extra list pass, public names do not", "[auth][host]")
{
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device(NULL, ""));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("", ""));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("192.168.1.42", NULL));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("192.168.1.42:8080", NULL));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("1.2.3.4.", NULL));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("[fe80::1]:80", NULL));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("localhost:8080", NULL));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("boat", NULL));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("Boat.Local", NULL));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("boat-2.local.:80", NULL)); /* renamed after an mDNS conflict */
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("cockpit.fritz.box", "x.lan, cockpit.fritz.box"));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("COCKPIT.fritz.box:80", "cockpit.fritz.box."));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("bridge.example:8080", "bridge.example:8080"));
    TEST_ASSERT_TRUE(espos_httpd_auth_host_is_device("bridge.example", "x.lan,bridge.example.:80"));

    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("evil.example", ""));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("boat.evil.example", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("boat.localx", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("local.evil.example", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device(".local", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("fritz.box", "cockpit.fritz.box"));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("cockpit.fritz.box", ",,"));
    /* names that only look like addresses: DNS labels may be all digits */
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("1.2.3", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("1.2.3.4.evil.example", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("1.2.3.256", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device(":80", NULL));
    TEST_ASSERT_FALSE(espos_httpd_auth_host_is_device("[fe80::1", NULL));
}

/* ---------------------------------------------------------------- throttle */

TEST_CASE("throttle: five misses in the window lock every key check for the lockout", "[auth]")
{
    fresh(3600, false, KEY);
    for (int i = 0; i < ESPOS_HTTPD_AUTH_FAIL_MAX - 1; i++) {
        TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, espos_httpd_auth_policy_check_key(&P, "wrong"));
        TEST_ASSERT_FALSE(espos_httpd_auth_policy_throttled(&P));
        F.now_s += 10;
    }
    /* four misses over 40 s: still just misses */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, espos_httpd_auth_policy_check_key(&P, KEY));
    TEST_ASSERT_EQUAL(0, P.fail_count); /* a hit resets the count */
    for (int i = 0; i < ESPOS_HTTPD_AUTH_FAIL_MAX; i++) {
        TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, espos_httpd_auth_policy_check_key(&P, "wrong"));
    }
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_throttled(&P));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_LOCKOUT_S, espos_httpd_auth_policy_retry_after_s(&P));
    /* the right key is refused too while locked, and via decide as well */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_THROTTLED, espos_httpd_auth_policy_check_key(&P, KEY));
    espos_httpd_auth_method_t m;
    espos_httpd_auth_request_t rq = { .bearer = KEY };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_THROTTLED, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_NONE, m);
    /* a live cookie is not a key check */
    char sid[ESPOS_HTTPD_AUTH_SID_LEN + 1];
    login(sid);
    espos_httpd_auth_request_t cookie = { .cookie_sid = sid };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&cookie, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_COOKIE, m);
    /* nothing without a credential is 429 either: it is 401 */
    espos_httpd_auth_request_t none = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, decide(&none, &m));
    F.now_s += ESPOS_HTTPD_AUTH_LOCKOUT_S - 1;
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_throttled(&P));
    TEST_ASSERT_EQUAL(1, espos_httpd_auth_policy_retry_after_s(&P));
    F.now_s += 1;
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_throttled(&P));
    TEST_ASSERT_EQUAL(0, espos_httpd_auth_policy_retry_after_s(&P));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_ALLOW, decide(&rq, &m));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_BEARER, m);
}

TEST_CASE("throttle: misses older than the window do not add up", "[auth]")
{
    fresh(3600, false, KEY);
    for (int i = 0; i < ESPOS_HTTPD_AUTH_FAIL_MAX - 1; i++) {
        TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, espos_httpd_auth_policy_check_key(&P, "wrong"));
    }
    F.now_s += ESPOS_HTTPD_AUTH_FAIL_WINDOW_S; /* the window is over */
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_UNAUTHORIZED, espos_httpd_auth_policy_check_key(&P, "wrong"));
    TEST_ASSERT_FALSE(espos_httpd_auth_policy_throttled(&P));
    TEST_ASSERT_EQUAL(1, P.fail_count);
    /* a new key does not end a lockout */
    for (int i = 0; i < ESPOS_HTTPD_AUTH_FAIL_MAX; i++) {
        espos_httpd_auth_policy_check_key(&P, "wrong");
    }
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_throttled(&P));
    espos_httpd_auth_policy_set_key(&P, "fresh-key-fresh-key");
    TEST_ASSERT_TRUE(espos_httpd_auth_policy_throttled(&P));
    TEST_ASSERT_EQUAL(ESPOS_HTTPD_AUTH_THROTTLED, espos_httpd_auth_policy_check_key(&P, "fresh-key-fresh-key"));
}

TEST_CASE("method names", "[auth]")
{
    TEST_ASSERT_EQUAL_STRING("none", espos_httpd_auth_method_str(ESPOS_HTTPD_AUTH_NONE));
    TEST_ASSERT_EQUAL_STRING("bearer", espos_httpd_auth_method_str(ESPOS_HTTPD_AUTH_BEARER));
    TEST_ASSERT_EQUAL_STRING("cookie", espos_httpd_auth_method_str(ESPOS_HTTPD_AUTH_COOKIE));
    TEST_ASSERT_EQUAL_STRING("portal", espos_httpd_auth_method_str(ESPOS_HTTPD_AUTH_PORTAL));
    TEST_ASSERT_EQUAL_STRING("none", espos_httpd_auth_method_str(ESPOS_HTTPD_AUTH_METHOD_MAX));
}
