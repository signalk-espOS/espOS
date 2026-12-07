/*
 * SPDX-FileCopyrightText: 2026 Marcel Verpaalen
 * SPDX-License-Identifier: Apache-2.0
 *
 * The serial config console's command core: line assembly, tokenising,
 * authentication and dispatch. Pure C behind a table of operations, so the
 * host tests drive exactly what ships with stubbed config and WiFi calls.
 * The device glue (espos_console.c) binds the operations to espos_config and
 * espos_wifi and feeds it bytes from the console port.
 *
 * Reply protocol (docs/provisioning.md, "Serial console"): every line the
 * console writes starts with ESPOS_CONSOLE_PREFIX, so a script can pick its
 * replies out of interleaved log output, and every command ends with exactly
 * one `#espos ok` or `#espos error <code> <message>` line. Payload lines in
 * between are single-line JSON (or plain text for `help`).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPOS_CONSOLE_PREFIX "#espos "

/* httpd.api_key's maxLength. A presented key longer than this cannot match. */
#define ESPOS_CONSOLE_KEY_MAX 64

/* What `wifi status` reports; filled by the glue from espos_wifi_get_status(). */
typedef struct {
    const char *state;       /* espos_wifi_state_str(), never NULL */
    char ssid[33];           /* associated network, "" if none */
    char ip[16];             /* "" unless connected */
    int rssi;                /* dBm, 0 if unknown */
    int reason;              /* last failure reason, 0 = none */
    const char *reason_text; /* espos_wifi_reason_str(), never NULL */
} espos_console_wifi_t;

typedef struct {
    /* Write `len` bytes (one or more complete lines) in one go, so another
     * task's log line cannot land in the middle of a reply line. */
    void (*write)(void *ctx, const char *buf, size_t len);
    /* espos_config_export_json(ns, include_secrets=false, out): never secrets. */
    esp_err_t (*config_export)(void *ctx, const char *ns, char **out_json);
    /* espos_config_import_json(json, len, ignore_unknown=false, ...). The
     * report (malloc'ed, may stay NULL) is printed whether it succeeded or not. */
    esp_err_t (*config_import)(void *ctx, const char *json, size_t len, char **out_report);
    esp_err_t (*wifi_status)(void *ctx, espos_console_wifi_t *out);
    /* Copy httpd.api_key into buf (NUL-terminated, "" when unset). */
    void (*api_key)(void *ctx, char *buf, size_t len);
    void (*restart)(void *ctx);
    void (*delay_ms)(void *ctx, uint32_t ms);
} espos_console_ops_t;

typedef struct {
    const espos_console_ops_t *ops;
    void *ctx;
    bool require_key;       /* CONFIG_ESPOS_CONSOLE_REQUIRE_KEY */
    bool authed;            /* `auth` succeeded since boot / the last `logout` */
    uint32_t auth_failures; /* consecutive wrong keys: each one waits longer */
} espos_console_t;

void espos_console_init(espos_console_t *c, const espos_console_ops_t *ops, void *ctx, bool require_key);

/* Run one command line. The line is tokenised in place and WIPED (zeroed)
 * before this returns, so a password typed into `wifi set` or `auth` does not
 * linger in the line buffer. An empty or all-blank line prints nothing. */
void espos_console_exec(espos_console_t *c, char *line);

/* Print one `#espos error <code> <message>` line (used by the glue for an
 * over-long line, which never reaches espos_console_exec). */
void espos_console_reply_error(espos_console_t *c, const char *code, const char *msg);

/* ------------------------------------------------------- line assembly */

typedef struct {
    char *buf;     /* cap bytes, owned by the caller */
    size_t cap;    /* including the NUL */
    size_t len;
    bool overflow; /* the current line outgrew buf: discard to end of line */
} espos_console_line_t;

typedef enum {
    ESPOS_CONSOLE_LINE_MORE = 0,     /* keep feeding */
    ESPOS_CONSOLE_LINE_READY = 1,    /* buf holds a complete NUL-terminated line */
    ESPOS_CONSOLE_LINE_TOO_LONG = 2, /* a line ended that did not fit; it was dropped */
} espos_console_line_result_t;

void espos_console_line_init(espos_console_line_t *l, char *buf, size_t cap);

/* Feed one received byte. CR, LF and CRLF all end a line; backspace / DEL
 * remove the last character and Ctrl-C drops the line, for a person typing
 * into a terminal. After READY the caller runs the line and must call
 * espos_console_line_reset() (which wipes it) before feeding again. */
espos_console_line_result_t espos_console_line_feed(espos_console_line_t *l, int ch);
void espos_console_line_reset(espos_console_line_t *l);

/* ------------------------------------------------------------ helpers */

/* Next whitespace-separated token from *cursor, in place. A token may be
 * double-quoted, with \" and \\ escapes inside, so an SSID or password with
 * spaces can be typed. Returns 1 and sets *tok on success, 0 at end of line,
 * -1 on an unterminated quote. */
int espos_console_next_token(char **cursor, char **tok);

/* JSON-escape `in` into out (NUL-terminated). Returns the escaped length, or
 * (size_t)-1 when it does not fit, in which case out holds "". */
size_t espos_console_json_escape(const char *in, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
