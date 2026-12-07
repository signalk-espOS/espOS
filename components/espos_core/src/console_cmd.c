/*
 * SPDX-FileCopyrightText: 2026 Marcel Verpaalen
 * SPDX-License-Identifier: Apache-2.0
 *
 * The serial config console's command core (see console_cmd.h). Nothing in
 * here touches a peripheral, a task or the config store: it parses, decides
 * and prints through the operations table, which is what makes it testable
 * on the host.
 *
 * SECRETS. A WiFi password or an API key typed here is never printed, never
 * logged and never put in an error message; the line holding it is zeroed
 * as soon as the command has run. `config get` exports with secrets
 * replaced by the sentinel, the same as GET /api/v1/config, and the import
 * report lists only the names of the keys that changed.
 */
#include "console_cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- output */

/* One write per reply line: prefix, text, newline. A payload that itself
 * contains newlines (it should not: every payload is unformatted JSON) is
 * split, so no line ever leaves without the prefix. Returns false when a
 * line could not be built (out of memory) and was dropped. */
static bool emit(espos_console_t *c, const char *text)
{
    const size_t plen = sizeof(ESPOS_CONSOLE_PREFIX) - 1;
    do {
        size_t n = strcspn(text, "\r\n");
        char small[160];
        char *buf = small;
        if (plen + n + 2 > sizeof(small)) {
            buf = malloc(plen + n + 2);
            if (!buf) {
                return false;
            }
        }
        memcpy(buf, ESPOS_CONSOLE_PREFIX, plen);
        memcpy(buf + plen, text, n);
        buf[plen + n] = '\n';
        c->ops->write(c->ctx, buf, plen + n + 1);
        if (buf != small) {
            free(buf);
        }
        text += n;
        text += strspn(text, "\r\n");
    } while (*text);
    return true;
}

static void reply_ok(espos_console_t *c)
{
    emit(c, "ok");
}

void espos_console_reply_error(espos_console_t *c, const char *code, const char *msg)
{
    char line[160];
    snprintf(line, sizeof(line), "error %s %s", code, msg ? msg : "");
    emit(c, line);
}

static const char *err_code(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG:
        return "invalid_arg";
    case ESP_ERR_NOT_FOUND:
        return "not_found";
    case ESP_ERR_INVALID_STATE:
    case ESP_ERR_NOT_SUPPORTED:
        return "not_available";
    case ESP_ERR_NO_MEM:
        return "no_mem";
    default:
        return "failed";
    }
}

static void reply_err(espos_console_t *c, esp_err_t err)
{
    espos_console_reply_error(c, err_code(err), esp_err_to_name(err));
}

/* ------------------------------------------------------------ helpers */

static bool is_blank(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

/* cJSON recurses once per nesting level and the console task has a few KB
 * of stack, so a line of a thousand '[' would overflow it. A config
 * document is namespaces -> keys -> values: three levels. Brackets inside
 * strings do not count. */
#define CONFIG_JSON_MAX_DEPTH 8

static bool json_too_deep(const char *s, size_t len)
{
    int depth = 0;
    bool in_str = false;
    for (size_t i = 0; i < len; i++) {
        char ch = s[i];
        if (in_str) {
            if (ch == '\\' && i + 1 < len) {
                i++;
            } else if (ch == '"') {
                in_str = false;
            }
        } else if (ch == '"') {
            in_str = true;
        } else if (ch == '{' || ch == '[') {
            if (++depth > CONFIG_JSON_MAX_DEPTH) {
                return true;
            }
        } else if (ch == '}' || ch == ']') {
            depth--;
        }
    }
    return false;
}

int espos_console_next_token(char **cursor, char **tok)
{
    char *p = *cursor;
    while (*p && is_blank(*p)) {
        p++;
    }
    if (!*p) {
        *cursor = p;
        return 0;
    }
    if (*p != '"') {
        *tok = p;
        while (*p && !is_blank(*p)) {
            p++;
        }
        if (*p) {
            *p++ = '\0';
        }
        *cursor = p;
        return 1;
    }
    /* Quoted: unescape in place. The write pointer never overtakes the read
     * pointer, so this needs no second buffer. */
    char *r = p + 1;
    char *w = p;
    *tok = w;
    while (*r && *r != '"') {
        if (*r == '\\' && (r[1] == '"' || r[1] == '\\')) {
            r++;
        }
        *w++ = *r++;
    }
    if (*r != '"') {
        return -1;
    }
    r++;
    if (*r && !is_blank(*r)) {
        return -1; /* "abc"def: refuse rather than guess */
    }
    *w = '\0';
    *cursor = r;
    return 1;
}

size_t espos_console_json_escape(const char *in, char *out, size_t out_len)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        char esc[7];
        size_t n;
        if (*p == '"' || *p == '\\') {
            esc[0] = '\\';
            esc[1] = (char)*p;
            n = 2;
        } else if (*p < 0x20) {
            snprintf(esc, sizeof(esc), "\\u%04x", *p);
            n = 6;
        } else {
            esc[0] = (char)*p;
            n = 1;
        }
        if (o + n >= out_len) {
            if (out_len) {
                memset(out, 0, out_len); /* may have held part of a password */
            }
            return (size_t)-1;
        }
        memcpy(out + o, esc, n);
        o += n;
    }
    if (out_len) {
        out[o] = '\0';
    }
    return o;
}

/* Constant-time over the maximum length, like the REST server's comparison:
 * the time a wrong key takes says nothing about how much of it was right. */
static bool key_equal(const char *a, const char *b)
{
    size_t alen = strnlen(a, ESPOS_CONSOLE_KEY_MAX + 1);
    size_t blen = strnlen(b, ESPOS_CONSOLE_KEY_MAX + 1);
    unsigned diff = (alen != blen) | (alen > ESPOS_CONSOLE_KEY_MAX);
    for (size_t i = 0; i < ESPOS_CONSOLE_KEY_MAX; i++) {
        unsigned char ca = i < alen ? (unsigned char)a[i] : 0;
        unsigned char cb = i < blen ? (unsigned char)b[i] : 0;
        diff |= (unsigned)(ca ^ cb);
    }
    return diff == 0;
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--) {
        *v++ = 0;
    }
}

/* -------------------------------------------------------------- auth */

/* True when this command may run. With httpd.api_key set (and the Kconfig
 * option on, the default) everything but help/auth/logout needs a prior
 * `auth <key>`: a release build with flash encryption should not hand its
 * settings to anyone with a USB cable when its REST API would not. */
static bool authorised(espos_console_t *c)
{
    if (!c->require_key || c->authed) {
        return true;
    }
    char key[ESPOS_CONSOLE_KEY_MAX + 2] = { 0 };
    c->ops->api_key(c->ctx, key, sizeof(key));
    bool open = key[0] == '\0';
    wipe(key, sizeof(key));
    if (!open) {
        espos_console_reply_error(c, "auth_required", "httpd.api_key is set: run 'auth <key>' first");
    }
    return open;
}

static void cmd_auth(espos_console_t *c, char *cursor)
{
    char *presented = NULL;
    char *extra = NULL;
    if (espos_console_next_token(&cursor, &presented) != 1 || espos_console_next_token(&cursor, &extra) != 0) {
        espos_console_reply_error(c, "usage", "auth <key>");
        return;
    }
    char key[ESPOS_CONSOLE_KEY_MAX + 2] = { 0 };
    c->ops->api_key(c->ctx, key, sizeof(key));
    if (key[0] == '\0') {
        c->authed = true;
        emit(c, "{\"auth\":\"not_required\"}");
        reply_ok(c);
        return;
    }
    bool match = key_equal(presented, key);
    wipe(key, sizeof(key));
    if (match) {
        c->authed = true;
        c->auth_failures = 0;
        reply_ok(c);
        return;
    }
    /* 1 s, 2 s, 4 s ... capped at 30 s: a person who mistyped barely
     * notices, a script trying keys over the cable gets nowhere. */
    c->auth_failures++;
    uint32_t shift = c->auth_failures > 5 ? 5 : c->auth_failures - 1;
    uint32_t ms = 1000u << shift;
    c->ops->delay_ms(c->ctx, ms > 30000u ? 30000u : ms);
    espos_console_reply_error(c, "auth_failed", "wrong key");
}

/* ----------------------------------------------------------- commands */

static const char *const kHelp[] = {
    "commands:",
    "  help                      this list",
    "  auth <key>                unlock the console when httpd.api_key is set",
    "  logout                    lock it again",
    "  config get [namespace]    effective config as JSON, secrets left out",
    "  config set <json>         apply {\"ns\":{\"key\":value}} like PUT /api/v1/config",
    "  wifi set <ssid> [psk]     store network 0 and enable the station",
    "  wifi status               state, last reason, RSSI, IP",
    "  restart                   reboot (after a change that needs it)",
    "quote an argument with spaces: wifi set \"My Boat\" \"pass word\"",
};

static void cmd_help(espos_console_t *c)
{
    for (size_t i = 0; i < sizeof(kHelp) / sizeof(kHelp[0]); i++) {
        emit(c, kHelp[i]);
    }
    reply_ok(c);
}

static void cmd_config(espos_console_t *c, char *cursor)
{
    char *sub = NULL;
    if (espos_console_next_token(&cursor, &sub) != 1) {
        espos_console_reply_error(c, "usage", "config get [namespace] | config set <json>");
        return;
    }
    if (strcmp(sub, "get") == 0) {
        char *ns = NULL;
        char *extra = NULL;
        int r = espos_console_next_token(&cursor, &ns);
        if (r < 0 || (r == 1 && espos_console_next_token(&cursor, &extra) != 0)) {
            espos_console_reply_error(c, "usage", "config get [namespace]");
            return;
        }
        if (!authorised(c)) {
            return;
        }
        char *json = NULL;
        esp_err_t err = c->ops->config_export(c->ctx, r == 1 ? ns : NULL, &json);
        if (err == ESP_OK && json) {
            if (emit(c, json)) {
                reply_ok(c);
            } else {
                espos_console_reply_error(c, "no_mem", "reply too large for free memory");
            }
        } else if (err == ESP_ERR_NOT_FOUND && r == 1) {
            char msg[96];
            snprintf(msg, sizeof(msg), "no such namespace '%.48s'", ns);
            espos_console_reply_error(c, "not_found", msg);
        } else {
            reply_err(c, err == ESP_OK ? ESP_FAIL : err);
        }
        free(json);
        return;
    }
    if (strcmp(sub, "set") == 0) {
        /* The rest of the line, untokenised: it is a JSON document. */
        while (*cursor && is_blank(*cursor)) {
            cursor++;
        }
        size_t len = strlen(cursor);
        while (len && is_blank(cursor[len - 1])) {
            len--;
        }
        if (len == 0) {
            espos_console_reply_error(c, "usage", "config set {\"ns\":{\"key\":value}}");
            return;
        }
        if (!authorised(c)) {
            return;
        }
        if (json_too_deep(cursor, len)) {
            espos_console_reply_error(c, "invalid_arg", "JSON nested too deeply, nothing written");
            return;
        }
        char *report = NULL;
        esp_err_t err = c->ops->config_import(c->ctx, cursor, len, &report);
        if (report) {
            emit(c, report);
            free(report);
        }
        if (err == ESP_OK) {
            reply_ok(c);
        } else if (err == ESP_ERR_INVALID_ARG) {
            espos_console_reply_error(c, "invalid_arg", "rejected, nothing written");
        } else {
            reply_err(c, err);
        }
        return;
    }
    espos_console_reply_error(c, "usage", "config get [namespace] | config set <json>");
}

static void wifi_set(espos_console_t *c, char *cursor)
{
    char *ssid = NULL;
    char *psk_tok = NULL;
    char *extra = NULL;
    if (espos_console_next_token(&cursor, &ssid) != 1) {
        espos_console_reply_error(c, "usage", "wifi set <ssid> [psk]");
        return;
    }
    int r = espos_console_next_token(&cursor, &psk_tok);
    if (r < 0 || (r == 1 && espos_console_next_token(&cursor, &extra) != 0)) {
        /* Most likely an unquoted SSID or password with a space in it. */
        espos_console_reply_error(c, "usage", "wifi set <ssid> [psk] (quote values with spaces)");
        return;
    }
    const char *psk = r == 1 ? psk_tok : ""; /* no psk: an open network */
    size_t ssid_len = strlen(ssid);
    if (ssid_len == 0 || ssid_len > 32) {
        espos_console_reply_error(c, "invalid_arg", "ssid must be 1-32 bytes");
        return;
    }
    if (strlen(psk) > 64) {
        espos_console_reply_error(c, "invalid_arg", "psk must be at most 64 bytes");
        return;
    }
    /* ESPOS_CONFIG_SECRET_SENTINEL: the import reads it as "keep the stored
     * password", so the SSID would change and the old password stay. */
    if (strcmp(psk, "********") == 0) {
        espos_console_reply_error(c, "invalid_arg", "'********' is reserved, choose another psk");
        return;
    }
    if (!authorised(c)) {
        return;
    }

    /* One document, so it is validated as a whole (the psk pattern lives in
     * the wifi descriptor, not here) and nothing is written if any of it is
     * wrong. sta_enabled because provisioning implies the station should come
     * up, as espos_prov does. Slot 0 is the one the setup portal writes too. */
    char e_ssid[32 * 6 + 1];
    char e_psk[64 * 6 + 1];
    char doc[sizeof(e_ssid) + sizeof(e_psk) + 64];
    if (espos_console_json_escape(ssid, e_ssid, sizeof(e_ssid)) == (size_t)-1 ||
        espos_console_json_escape(psk, e_psk, sizeof(e_psk)) == (size_t)-1) {
        wipe(e_psk, sizeof(e_psk)); /* cannot happen after the checks above */
        reply_err(c, ESP_ERR_INVALID_SIZE);
        return;
    }
    int n = snprintf(doc, sizeof(doc), "{\"wifi\":{\"ssid0\":\"%s\",\"psk0\":\"%s\",\"sta_enabled\":true}}", e_ssid,
                     e_psk);
    wipe(e_psk, sizeof(e_psk));
    char *report = NULL;
    esp_err_t err = c->ops->config_import(c->ctx, doc, (size_t)n, &report);
    wipe(doc, sizeof(doc));
    if (report) {
        emit(c, report); /* key names and validation messages only, never values */
        free(report);
    }
    if (err == ESP_OK) {
        reply_ok(c);
    } else if (err == ESP_ERR_INVALID_ARG) {
        espos_console_reply_error(c, "invalid_arg", "rejected, nothing written");
    } else {
        reply_err(c, err);
    }
}

static void wifi_status(espos_console_t *c)
{
    if (!authorised(c)) {
        return;
    }
    espos_console_wifi_t st = { .state = "unknown", .reason_text = "" };
    esp_err_t err = c->ops->wifi_status(c->ctx, &st);
    if (err != ESP_OK) {
        reply_err(c, err);
        return;
    }
    char e_ssid[32 * 6 + 1];
    if (espos_console_json_escape(st.ssid, e_ssid, sizeof(e_ssid)) == (size_t)-1) {
        e_ssid[0] = '\0';
    }
    char e_reason[96];
    if (espos_console_json_escape(st.reason_text ? st.reason_text : "", e_reason, sizeof(e_reason)) == (size_t)-1) {
        e_reason[0] = '\0';
    }
    char line[400];
    snprintf(line, sizeof(line),
             "{\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"reason\":%d,\"reason_text\":\"%s\"}",
             st.state ? st.state : "unknown", e_ssid, st.ip, st.rssi, st.reason, e_reason);
    emit(c, line);
    reply_ok(c);
}

static void cmd_wifi(espos_console_t *c, char *cursor)
{
    char *sub = NULL;
    if (espos_console_next_token(&cursor, &sub) == 1) {
        if (strcmp(sub, "set") == 0) {
            wifi_set(c, cursor);
            return;
        }
        if (strcmp(sub, "status") == 0) {
            char *extra = NULL;
            if (espos_console_next_token(&cursor, &extra) == 0) {
                wifi_status(c);
                return;
            }
        }
    }
    espos_console_reply_error(c, "usage", "wifi set <ssid> [psk] | wifi status");
}

static bool no_args(espos_console_t *c, char *cursor, const char *usage)
{
    char *extra = NULL;
    if (espos_console_next_token(&cursor, &extra) != 0) {
        espos_console_reply_error(c, "usage", usage);
        return false;
    }
    return true;
}

/* ----------------------------------------------------------- dispatch */

void espos_console_init(espos_console_t *c, const espos_console_ops_t *ops, void *ctx, bool require_key)
{
    memset(c, 0, sizeof(*c));
    c->ops = ops;
    c->ctx = ctx;
    c->require_key = require_key;
}

void espos_console_exec(espos_console_t *c, char *line)
{
    size_t total = strlen(line);
    char *cursor = line;
    char *verb = NULL;
    int r = espos_console_next_token(&cursor, &verb);
    if (r == 0) {
        goto out; /* blank line: a resync, not a command */
    }
    if (r < 0) {
        espos_console_reply_error(c, "usage", "unterminated quote");
        goto out;
    }
    if (strcmp(verb, "help") == 0) {
        cmd_help(c);
    } else if (strcmp(verb, "auth") == 0) {
        cmd_auth(c, cursor);
    } else if (strcmp(verb, "logout") == 0) {
        if (no_args(c, cursor, "logout")) {
            c->authed = false;
            reply_ok(c);
        }
    } else if (strcmp(verb, "config") == 0) {
        cmd_config(c, cursor);
    } else if (strcmp(verb, "wifi") == 0) {
        cmd_wifi(c, cursor);
    } else if (strcmp(verb, "restart") == 0) {
        if (no_args(c, cursor, "restart") && authorised(c)) {
            reply_ok(c);
            c->ops->delay_ms(c->ctx, 100); /* let the reply drain */
            c->ops->restart(c->ctx);
        }
    } else {
        /* Not the verb itself: a mistyped `auth` line could be a password. */
        espos_console_reply_error(c, "unknown_command", "try 'help'");
    }
out:
    wipe(line, total);
}

/* ------------------------------------------------------- line assembly */

void espos_console_line_init(espos_console_line_t *l, char *buf, size_t cap)
{
    l->buf = buf;
    l->cap = cap;
    espos_console_line_reset(l);
}

void espos_console_line_reset(espos_console_line_t *l)
{
    wipe(l->buf, l->cap);
    l->len = 0;
    l->overflow = false;
}

espos_console_line_result_t espos_console_line_feed(espos_console_line_t *l, int ch)
{
    if (ch == '\r' || ch == '\n') {
        if (l->overflow) {
            espos_console_line_reset(l);
            return ESPOS_CONSOLE_LINE_TOO_LONG;
        }
        if (l->len == 0) {
            return ESPOS_CONSOLE_LINE_MORE; /* the LF of a CRLF, or a blank line */
        }
        l->buf[l->len] = '\0';
        return ESPOS_CONSOLE_LINE_READY;
    }
    if (l->overflow) {
        return ESPOS_CONSOLE_LINE_MORE;
    }
    if (ch == 0x08 || ch == 0x7f) {
        if (l->len) {
            l->buf[--l->len] = '\0';
        }
        return ESPOS_CONSOLE_LINE_MORE;
    }
    if (ch == 0x03) {
        espos_console_line_reset(l);
        return ESPOS_CONSOLE_LINE_MORE;
    }
    if (ch < 0x20 && ch != '\t') {
        return ESPOS_CONSOLE_LINE_MORE; /* stray control bytes (terminal escapes) */
    }
    if (l->len + 1 >= l->cap) {
        wipe(l->buf, l->cap);
        l->len = 0;
        l->overflow = true;
        return ESPOS_CONSOLE_LINE_MORE;
    }
    l->buf[l->len++] = (char)ch;
    return ESPOS_CONSOLE_LINE_MORE;
}
