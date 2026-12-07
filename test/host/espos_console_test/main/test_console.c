/* SPDX-FileCopyrightText: 2026 Marcel Verpaalen
 * SPDX-License-Identifier: Apache-2.0
 *
 * The serial config console's command core, against stubbed config and WiFi.
 *
 * What matters here is the contract a script relies on (every line prefixed,
 * exactly one ok/error terminator per command) and the one a person relies
 * on (a password typed into the console is never printed and does not stay
 * in memory), plus the API-key gate.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "console_cmd.h"
#include "unity.h"

/* ------------------------------------------------------------- the stub */

static struct {
    char out[8192];
    size_t out_len;
    int writes;
    char api_key[80];
    /* config */
    esp_err_t export_err;
    const char *export_json;
    char export_ns[40];
    bool export_ns_null;
    int export_calls;
    esp_err_t import_err;
    const char *import_report;
    char import_doc[1024];
    int import_calls;
    /* wifi */
    esp_err_t wifi_err;
    espos_console_wifi_t wifi;
    /* system */
    int restarts;
    bool replied_before_restart;
    uint32_t delayed_ms;
} st;

static void op_write(void *ctx, const char *buf, size_t len)
{
    (void)ctx;
    TEST_ASSERT_TRUE(st.out_len + len < sizeof(st.out));
    memcpy(st.out + st.out_len, buf, len);
    st.out_len += len;
    st.out[st.out_len] = '\0';
    st.writes++;
}

static esp_err_t op_config_export(void *ctx, const char *ns, char **out_json)
{
    (void)ctx;
    st.export_calls++;
    st.export_ns_null = ns == NULL;
    snprintf(st.export_ns, sizeof(st.export_ns), "%s", ns ? ns : "");
    if (st.export_err != ESP_OK) {
        return st.export_err;
    }
    *out_json = strdup(st.export_json ? st.export_json : "{}");
    return ESP_OK;
}

static esp_err_t op_config_import(void *ctx, const char *json, size_t len, char **out_report)
{
    (void)ctx;
    st.import_calls++;
    TEST_ASSERT_TRUE(len < sizeof(st.import_doc));
    memcpy(st.import_doc, json, len);
    st.import_doc[len] = '\0';
    if (st.import_report) {
        *out_report = strdup(st.import_report);
    }
    return st.import_err;
}

static esp_err_t op_wifi_status(void *ctx, espos_console_wifi_t *out)
{
    (void)ctx;
    if (st.wifi_err != ESP_OK) {
        return st.wifi_err;
    }
    *out = st.wifi;
    return ESP_OK;
}

static void op_api_key(void *ctx, char *buf, size_t len)
{
    (void)ctx;
    snprintf(buf, len, "%s", st.api_key);
}

static void op_restart(void *ctx)
{
    (void)ctx;
    st.restarts++;
    st.replied_before_restart = strcmp(st.out, "#espos ok\n") == 0;
}

static void op_delay_ms(void *ctx, uint32_t ms)
{
    (void)ctx;
    st.delayed_ms += ms;
}

static const espos_console_ops_t kOps = {
    .write = op_write,
    .config_export = op_config_export,
    .config_import = op_config_import,
    .wifi_status = op_wifi_status,
    .api_key = op_api_key,
    .restart = op_restart,
    .delay_ms = op_delay_ms,
};

static espos_console_t con;

static void fresh(bool require_key)
{
    memset(&st, 0, sizeof(st));
    espos_console_init(&con, &kOps, NULL, require_key);
}

/* Run a line from a writable copy, as the reader does, and return the copy
 * so a test can check it was wiped. */
static char line_buf[2048];
static const char *run(const char *line)
{
    st.out_len = 0;
    st.out[0] = '\0';
    snprintf(line_buf, sizeof(line_buf), "%s", line);
    espos_console_exec(&con, line_buf);
    return line_buf;
}

/* Every line starts with the prefix, and exactly the last one is the
 * terminator: "#espos ok" or "#espos error ...". */
static void assert_reply_shape(void)
{
    TEST_ASSERT_TRUE_MESSAGE(st.out_len > 0, "no reply at all");
    TEST_ASSERT_EQUAL_CHAR('\n', st.out[st.out_len - 1]);
    int terminators = 0;
    const char *p = st.out;
    const char *last = NULL;
    while (*p) {
        const char *nl = strchr(p, '\n');
        TEST_ASSERT_NOT_NULL(nl);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, strncmp(p, ESPOS_CONSOLE_PREFIX, strlen(ESPOS_CONSOLE_PREFIX)), p);
        const char *body = p + strlen(ESPOS_CONSOLE_PREFIX);
        if (strncmp(body, "ok\n", 3) == 0 || strncmp(body, "error ", 6) == 0) {
            terminators++;
            last = p;
        }
        p = nl + 1;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, terminators, st.out);
    /* ...and the terminator is the final line. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, strchr(last, '\n')[1], "terminator is not the last line");
}

static bool ok(void)
{
    assert_reply_shape();
    const char *tail = "#espos ok\n";
    size_t n = strlen(tail);
    return st.out_len >= n && strcmp(st.out + st.out_len - n, tail) == 0;
}

static bool error_code(const char *code)
{
    assert_reply_shape();
    char want[64];
    snprintf(want, sizeof(want), "#espos error %s ", code);
    return strstr(st.out, want) != NULL;
}

static bool wiped(const char *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (buf[i]) {
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------- tokenising */

TEST_CASE("console: tokens split on blanks, quotes keep spaces and unescape", "[console]")
{
    char s[] = "  wifi\tset \"My Boat\" \"pa\\\"ss \\\\w\"  ";
    char *cur = s;
    char *t = NULL;
    TEST_ASSERT_EQUAL(1, espos_console_next_token(&cur, &t));
    TEST_ASSERT_EQUAL_STRING("wifi", t);
    TEST_ASSERT_EQUAL(1, espos_console_next_token(&cur, &t));
    TEST_ASSERT_EQUAL_STRING("set", t);
    TEST_ASSERT_EQUAL(1, espos_console_next_token(&cur, &t));
    TEST_ASSERT_EQUAL_STRING("My Boat", t);
    TEST_ASSERT_EQUAL(1, espos_console_next_token(&cur, &t));
    TEST_ASSERT_EQUAL_STRING("pa\"ss \\w", t);
    TEST_ASSERT_EQUAL(0, espos_console_next_token(&cur, &t));
}

TEST_CASE("console: an unterminated or glued quote is an error, an empty quote a token", "[console]")
{
    char a[] = "\"open";
    char *cur = a;
    char *t = NULL;
    TEST_ASSERT_EQUAL(-1, espos_console_next_token(&cur, &t));
    char b[] = "\"ab\"cd";
    cur = b;
    TEST_ASSERT_EQUAL(-1, espos_console_next_token(&cur, &t));
    char c[] = "\"\" x";
    cur = c;
    TEST_ASSERT_EQUAL(1, espos_console_next_token(&cur, &t));
    TEST_ASSERT_EQUAL_STRING("", t);
}

TEST_CASE("console: JSON escaping, and refusing what does not fit", "[console]")
{
    char out[32];
    TEST_ASSERT_EQUAL(13, espos_console_json_escape("a\"b\\c\x01", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("a\\\"b\\\\c\\u0001", out);
    char tiny[4];
    TEST_ASSERT_EQUAL((size_t)-1, espos_console_json_escape("secret", tiny, sizeof(tiny)));
    TEST_ASSERT_TRUE(wiped(tiny, sizeof(tiny)));
}

/* ------------------------------------------------------ line assembly */

static espos_console_line_result_t feed_str(espos_console_line_t *l, const char *s)
{
    espos_console_line_result_t r = ESPOS_CONSOLE_LINE_MORE;
    for (; *s; s++) {
        r = espos_console_line_feed(l, (unsigned char)*s);
        if (r != ESPOS_CONSOLE_LINE_MORE) {
            return r;
        }
    }
    return r;
}

TEST_CASE("console: CR, LF and CRLF end a line; the LF of CRLF is not a second one", "[console]")
{
    char buf[32];
    espos_console_line_t l;
    espos_console_line_init(&l, buf, sizeof(buf));
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_READY, feed_str(&l, "help\r"));
    TEST_ASSERT_EQUAL_STRING("help", buf);
    espos_console_line_reset(&l);
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_MORE, espos_console_line_feed(&l, '\n'));
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_READY, feed_str(&l, "wifi status\n"));
    TEST_ASSERT_EQUAL_STRING("wifi status", buf);
}

TEST_CASE("console: backspace edits, Ctrl-C drops the line, control bytes are ignored", "[console]")
{
    char buf[32];
    espos_console_line_t l;
    espos_console_line_init(&l, buf, sizeof(buf));
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_READY, feed_str(&l, "hex\x7f\x08"
                                                             "elp\x1b\n"));
    TEST_ASSERT_EQUAL_STRING("help", buf);
    espos_console_line_reset(&l);
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_MORE, feed_str(&l, "restart\x03"));
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_READY, feed_str(&l, "help\n"));
    TEST_ASSERT_EQUAL_STRING("help", buf);
}

TEST_CASE("console: an over-long line is dropped whole, and the next one works", "[console]")
{
    char buf[8];
    espos_console_line_t l;
    espos_console_line_init(&l, buf, sizeof(buf));
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_TOO_LONG, feed_str(&l, "wifi set x 12345678\n"));
    TEST_ASSERT_TRUE(wiped(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_READY, feed_str(&l, "help\n"));
    TEST_ASSERT_EQUAL_STRING("help", buf);
    /* Exactly cap-1 characters still fits. */
    espos_console_line_reset(&l);
    TEST_ASSERT_EQUAL(ESPOS_CONSOLE_LINE_READY, feed_str(&l, "1234567\n"));
}

/* ------------------------------------------------------------ dispatch */

TEST_CASE("console: help lists the commands and ends with ok", "[console]")
{
    fresh(true);
    run("help");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_NOT_NULL(strstr(st.out, "#espos   wifi set <ssid> [psk]"));
    TEST_ASSERT_NOT_NULL(strstr(st.out, "#espos   config set <json>"));
}

TEST_CASE("console: a blank line prints nothing; an unknown command does not echo itself", "[console]")
{
    fresh(true);
    run("   ");
    TEST_ASSERT_EQUAL(0, st.out_len);
    run("autth hunter2hunter2");
    TEST_ASSERT_TRUE(error_code("unknown_command"));
    TEST_ASSERT_NULL(strstr(st.out, "hunter2"));
    TEST_ASSERT_NULL(strstr(st.out, "autth"));
}

TEST_CASE("console: config get exports all or one namespace, never with secrets", "[console]")
{
    fresh(true);
    st.export_json = "{\"wifi\":{\"tx_power\":20}}";
    run("config get");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_TRUE(st.export_ns_null);
    TEST_ASSERT_NOT_NULL(strstr(st.out, "#espos {\"wifi\":{\"tx_power\":20}}\n"));
    run("config get wifi");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL_STRING("wifi", st.export_ns);
    run("config get wifi extra");
    TEST_ASSERT_TRUE(error_code("usage"));
    st.export_err = ESP_ERR_NOT_FOUND;
    run("config get nosuch");
    TEST_ASSERT_TRUE(error_code("not_found"));
    TEST_ASSERT_NOT_NULL(strstr(st.out, "#espos error not_found no such namespace 'nosuch'\n"));
}

TEST_CASE("console: config set passes the rest of the line verbatim and prints the report", "[console]")
{
    fresh(true);
    st.import_report = "{\"changed\":[\"wifi.tx_power\"],\"restart_required\":false}";
    run("config set   {\"wifi\": {\"tx_power\": 8}}  \r");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL_STRING("{\"wifi\": {\"tx_power\": 8}}", st.import_doc);
    TEST_ASSERT_NOT_NULL(strstr(st.out, "#espos {\"changed\":[\"wifi.tx_power\"]"));
}

TEST_CASE("console: a rejected config set reports why and ends in error", "[console]")
{
    fresh(true);
    st.import_err = ESP_ERR_INVALID_ARG;
    st.import_report = "{\"error\":\"validation\",\"path\":\"wifi.tx_power\",\"message\":\"above max\"}";
    run("config set {\"wifi\":{\"tx_power\":99}}");
    TEST_ASSERT_TRUE(error_code("invalid_arg"));
    TEST_ASSERT_NOT_NULL(strstr(st.out, "\"path\":\"wifi.tx_power\""));
    run("config set");
    TEST_ASSERT_TRUE(error_code("usage"));
}

TEST_CASE("console: wifi set writes slot 0 and enables the station in one document", "[console]")
{
    fresh(true);
    st.import_report = "{\"changed\":[\"wifi.ssid0\",\"wifi.psk0\"],\"restart_required\":false}";
    const char *line = run("wifi set \"My \\\"Boat\\\"\" s3cr3tpassw0rd");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL_STRING("{\"wifi\":{\"ssid0\":\"My \\\"Boat\\\"\",\"psk0\":\"s3cr3tpassw0rd\",\"sta_enabled\":true}}",
                             st.import_doc);
    /* The password is not in the reply, and not left in the line buffer. */
    TEST_ASSERT_NULL(strstr(st.out, "s3cr3t"));
    TEST_ASSERT_TRUE(wiped(line, sizeof(line_buf)));
}

TEST_CASE("console: wifi set without a password is an open network", "[console]")
{
    fresh(true);
    run("wifi set Marina");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL_STRING("{\"wifi\":{\"ssid0\":\"Marina\",\"psk0\":\"\",\"sta_enabled\":true}}", st.import_doc);
}

TEST_CASE("console: wifi set refuses bad arguments before writing anything", "[console]")
{
    fresh(true);
    run("wifi set");
    TEST_ASSERT_TRUE(error_code("usage"));
    run("wifi set My Boat password1");      /* unquoted space */
    TEST_ASSERT_TRUE(error_code("usage"));
    TEST_ASSERT_NULL(strstr(st.out, "password1"));
    run("wifi set 123456789012345678901234567890123 password1"); /* 33 bytes */
    TEST_ASSERT_TRUE(error_code("invalid_arg"));
    char longpsk[200];
    snprintf(longpsk, sizeof(longpsk), "wifi set x %0100d", 0);
    run(longpsk);
    TEST_ASSERT_TRUE(error_code("invalid_arg"));
    /* The redaction sentinel would mean "keep the old password". */
    run("wifi set Marina ********");
    TEST_ASSERT_TRUE(error_code("invalid_arg"));
    TEST_ASSERT_EQUAL(0, st.import_calls);
}

TEST_CASE("console: config set refuses deep nesting before parsing it", "[console]")
{
    fresh(true);
    char deep[1100] = "config set ";
    size_t n = strlen(deep);
    for (int i = 0; i < 1000; i++) {
        deep[n++] = '[';
    }
    deep[n] = '\0';
    run(deep);
    TEST_ASSERT_TRUE(error_code("invalid_arg"));
    TEST_ASSERT_EQUAL(0, st.import_calls);
    /* Brackets inside strings, and an ordinary document, go through. */
    run("config set {\"wifi\":{\"ssid0\":\"[[[[[[[[[[[[\\\"{{{{{{{{{{\"}}");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL(1, st.import_calls);
}

TEST_CASE("console: a password the descriptor rejects is reported without its value", "[console]")
{
    fresh(true);
    st.import_err = ESP_ERR_INVALID_ARG;
    st.import_report = "{\"error\":\"validation\",\"path\":\"wifi.psk0\",\"message\":\"does not match pattern\"}";
    run("wifi set Marina short");
    TEST_ASSERT_TRUE(error_code("invalid_arg"));
    TEST_ASSERT_NULL(strstr(st.out, "short\""));
    TEST_ASSERT_NOT_NULL(strstr(st.out, "wifi.psk0"));
}

TEST_CASE("console: wifi status is one JSON line, escaped", "[console]")
{
    fresh(true);
    st.wifi = (espos_console_wifi_t) {
        .state = "connected",
        .ssid = "Boat \"1\"",
        .ip = "192.168.1.7",
        .rssi = -61,
        .reason = 15,
        .reason_text = "4-way handshake timeout",
    };
    run("wifi status");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_NOT_NULL(strstr(st.out, "#espos {\"state\":\"connected\",\"ssid\":\"Boat \\\"1\\\"\",\"ip\":\"192.168.1.7\","
                                        "\"rssi\":-61,\"reason\":15,\"reason_text\":\"4-way handshake timeout\"}\n"));
    st.wifi_err = ESP_ERR_NOT_SUPPORTED;
    run("wifi status");
    TEST_ASSERT_TRUE(error_code("not_available"));
    run("wifi status now");
    TEST_ASSERT_TRUE(error_code("usage"));
}

/* ----------------------------------------------------------------- auth */

TEST_CASE("console: with no api key everything is open", "[console]")
{
    fresh(true);
    run("config get");
    TEST_ASSERT_TRUE(ok());
    run("auth whatever");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_NOT_NULL(strstr(st.out, "not_required"));
}

TEST_CASE("console: with an api key, commands need auth; help does not", "[console]")
{
    fresh(true);
    snprintf(st.api_key, sizeof(st.api_key), "%s", "correct-horse-battery");
    run("help");
    TEST_ASSERT_TRUE(ok());
    run("config get");
    TEST_ASSERT_TRUE(error_code("auth_required"));
    run("config set {\"wifi\":{\"tx_power\":8}}");
    TEST_ASSERT_TRUE(error_code("auth_required"));
    run("wifi set Marina password1");
    TEST_ASSERT_TRUE(error_code("auth_required"));
    run("wifi status");
    TEST_ASSERT_TRUE(error_code("auth_required"));
    run("restart");
    TEST_ASSERT_TRUE(error_code("auth_required"));
    TEST_ASSERT_EQUAL(0, st.export_calls);
    TEST_ASSERT_EQUAL(0, st.import_calls);
    TEST_ASSERT_EQUAL(0, st.restarts);
    /* The key never appears in a reply. */
    TEST_ASSERT_NULL(strstr(st.out, "correct-horse"));
}

TEST_CASE("console: a wrong key waits longer each time; the right one unlocks until logout", "[console]")
{
    fresh(true);
    snprintf(st.api_key, sizeof(st.api_key), "%s", "correct-horse-battery");
    const char *line = run("auth correct-horse-batter");
    TEST_ASSERT_TRUE(error_code("auth_failed"));
    TEST_ASSERT_TRUE(wiped(line, sizeof(line_buf)));
    TEST_ASSERT_EQUAL(1000, st.delayed_ms);
    run("auth correct-horse-battery-staple");
    TEST_ASSERT_EQUAL(3000, st.delayed_ms);
    for (int i = 0; i < 8; i++) {
        run("auth nope");
    }
    /* 1+2+4+8+16 s, then 30 s each (capped). */
    TEST_ASSERT_EQUAL(1000 + 2000 + 4000 + 8000 + 16000 + 30000 * 5, st.delayed_ms);
    TEST_ASSERT_NULL(strstr(st.out, "nope"));

    run("auth correct-horse-battery");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL(0, con.auth_failures);
    run("config get");
    TEST_ASSERT_TRUE(ok());
    run("logout");
    TEST_ASSERT_TRUE(ok());
    run("config get");
    TEST_ASSERT_TRUE(error_code("auth_required"));
    run("auth");
    TEST_ASSERT_TRUE(error_code("usage"));
}

TEST_CASE("console: with the Kconfig gate off, a set key does not lock the console", "[console]")
{
    fresh(false);
    snprintf(st.api_key, sizeof(st.api_key), "%s", "correct-horse-battery");
    run("config get");
    TEST_ASSERT_TRUE(ok());
}

TEST_CASE("console: restart replies first, then restarts", "[console]")
{
    fresh(true);
    run("restart");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL(1, st.restarts);
    TEST_ASSERT_TRUE_MESSAGE(st.replied_before_restart, "the reply must be complete before the restart");
    run("restart now");
    TEST_ASSERT_TRUE(error_code("usage"));
    TEST_ASSERT_EQUAL(1, st.restarts);
}

TEST_CASE("console: a payload with embedded newlines still gets a prefix on every line", "[console]")
{
    fresh(true);
    st.export_json = "{\n\"a\":1\r\n}";
    run("config get");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_NOT_NULL(strstr(st.out, "#espos {\n#espos \"a\":1\n#espos }\n"));
}

TEST_CASE("console: a long payload is written as one line in one write", "[console]")
{
    fresh(true);
    static char big[3000];
    big[0] = '{';
    memset(big + 1, 'x', sizeof(big) - 3);
    big[sizeof(big) - 2] = '}';
    big[sizeof(big) - 1] = '\0';
    st.export_json = big;
    run("config get");
    TEST_ASSERT_TRUE(ok());
    TEST_ASSERT_EQUAL(2, st.writes); /* payload, terminator */
    TEST_ASSERT_EQUAL(strlen(ESPOS_CONSOLE_PREFIX) + strlen(big) + 1 + strlen("#espos ok\n"), st.out_len);
}
