/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The supportsPut meta a device sends for the paths it takes PUTs on.
 * Clients (the HMI designer, signalk-rules) offer a control only where the
 * meta says supportsPut, and signalk-server sets it only for its plugins'
 * handlers, so without these frames a device's switch looks read-only.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "unity.h"
#include "espos_sk.h"
#include "espos_sk_priv.h"

#define MAX_FRAMES 32

static char *s_frames[MAX_FRAMES];
static int s_n;

static void clear(void)
{
    for (int i = 0; i < s_n; i++) {
        free(s_frames[i]);
    }
    s_n = 0;
}

static void drain(void)
{
    clear();
    char *f;
    while ((f = espos_sk_inbound_take_frame()) != NULL) {
        TEST_ASSERT_LESS_THAN(MAX_FRAMES, s_n);
        s_frames[s_n++] = f;
    }
}

static void stream_up(void)
{
    espos_sk_inbound_set_connected(false);
    espos_sk_inbound_set_connected(true);
}

static void stream_down(void)
{
    espos_sk_inbound_set_connected(false);
    clear();
}

static esp_err_t on_put(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    return ESP_OK;
}

static int frames_with(const char *needle)
{
    int n = 0;
    for (int i = 0; i < s_n; i++) {
        n += strstr(s_frames[i], needle) != NULL;
    }
    return n;
}

#define META_TRUE(p) \
    "{\"context\":\"vessels.self\",\"updates\":[{\"meta\":[{\"path\":\"" p "\",\"value\":{\"supportsPut\":true}}]}]}"
#define META_FALSE(p) \
    "{\"context\":\"vessels.self\",\"updates\":[{\"meta\":[{\"path\":\"" p "\",\"value\":{\"supportsPut\":false}}]}]}"

TEST_CASE("supportsPut frame shape", "[parse][putmeta]")
{
    char *f = espos_sk_supports_put_frame("electrical.switches.bilge.state", true);
    TEST_ASSERT_EQUAL_STRING(META_TRUE("electrical.switches.bilge.state"), f);
    free(f);
    f = espos_sk_supports_put_frame("a.b", false);
    TEST_ASSERT_EQUAL_STRING(META_FALSE("a.b"), f);
    free(f);
    /* a quote in the path must not break the frame */
    f = espos_sk_supports_put_frame("a\"b", true);
    TEST_ASSERT_NOT_NULL(strstr(f, "\"path\":\"a\\\"b\""));
    free(f);
    TEST_ASSERT_NULL(espos_sk_supports_put_frame(NULL, true));
    TEST_ASSERT_NULL(espos_sk_supports_put_frame("", true));
}

TEST_CASE("a registered path is announced on every connection", "[inbound][putmeta]")
{
    stream_down();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm1.state", on_put, NULL));
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_EQUAL_STRING(META_TRUE("pm1.state"), s_frames[0]);

    /* once per connection, not on every poll */
    drain();
    TEST_ASSERT_EQUAL(0, s_n);

    stream_up();
    drain();
    TEST_ASSERT_EQUAL(1, frames_with(META_TRUE("pm1.state")));

    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm1.state"));
    drain();
    stream_down();
}

TEST_CASE("registering while connected announces the path at once", "[inbound][putmeta]")
{
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm2.state", on_put, NULL));
    drain();
    TEST_ASSERT_EQUAL(1, frames_with(META_TRUE("pm2.state")));

    /* registering the same path again replaces the handler, says nothing new */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm2.state", on_put, NULL));
    drain();
    TEST_ASSERT_EQUAL(0, s_n);

    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm2.state"));
    drain();
    stream_down();
}

TEST_CASE("an unregistered path is withdrawn once", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm3.state", on_put, NULL));
    drain();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm3.state"));
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_EQUAL_STRING(META_FALSE("pm3.state"), s_frames[0]);

    stream_up();
    drain();
    TEST_ASSERT_EQUAL(0, frames_with("pm3.state"));
    stream_down();
}

/* espos_sk_flush() waits on this before a sleep: a withdrawal lives in RAM
 * only, so it counts until the take after the one that sent it. */
TEST_CASE("a withdrawal counts as owed until its send went through", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm14.state", on_put, NULL));
    drain();
    TEST_ASSERT_FALSE(espos_sk_inbound_put_meta_owed());
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm14.state"));
    TEST_ASSERT_TRUE(espos_sk_inbound_put_meta_owed());
    char *f = espos_sk_inbound_take_frame();
    TEST_ASSERT_NOT_NULL(f);
    free(f);
    TEST_ASSERT_TRUE(espos_sk_inbound_put_meta_owed()); /* being written */
    TEST_ASSERT_NULL(espos_sk_inbound_take_frame());
    TEST_ASSERT_FALSE(espos_sk_inbound_put_meta_owed());
    stream_down();
}

/* The server keeps the meta while the device is away, so a handler that goes
 * while offline still owes it a false. */
TEST_CASE("unregistering while disconnected withdraws on the next connection", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm4.state", on_put, NULL));
    drain();
    espos_sk_inbound_set_connected(false);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm4.state"));
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_EQUAL_STRING(META_FALSE("pm4.state"), s_frames[0]);
    stream_down();
}

/* The stream task takes a frame and then sends it; a send that fails
 * disconnects before the next take. A withdrawal lost there would leave
 * clients a switch the device answers 405. */
TEST_CASE("a withdrawal whose send failed goes out again", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm8.state", on_put, NULL));
    drain();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm8.state"));
    char *f = espos_sk_inbound_take_frame();
    TEST_ASSERT_EQUAL_STRING(META_FALSE("pm8.state"), f);
    free(f);
    stream_up(); /* the send failed: no further take on that connection */
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_EQUAL_STRING(META_FALSE("pm8.state"), s_frames[0]);

    /* went through this time: the next take freed it */
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(0, s_n);
    stream_down();
}

TEST_CASE("a path taken back and removed again before it was announced is withdrawn", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm10.state", on_put, NULL));
    drain();
    espos_sk_inbound_set_connected(false);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm10.state"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm10.state", on_put, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm10.state"));
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_EQUAL_STRING(META_FALSE("pm10.state"), s_frames[0]);
    stream_down();
}

/* Handlers that come and go while offline were never shown to a server, so
 * they owe it nothing and must not crowd out a path that was. */
TEST_CASE("only a path some server heard of is withdrawn", "[inbound][putmeta]")
{
    char path[32];
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm9.state", on_put, NULL));
    drain();
    espos_sk_inbound_set_connected(false);
    for (int i = 0; i < 2 * ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        snprintf(path, sizeof(path), "pm9.tmp%d", i);
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register(path, on_put, NULL));
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister(path));
    }
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm9.state"));
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_EQUAL_STRING(META_FALSE("pm9.state"), s_frames[0]);
    stream_down();
}

TEST_CASE("a path taken back before its withdrawal is never told false", "[inbound][putmeta]")
{
    stream_down();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm5.state", on_put, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm5.state"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm5.state", on_put, NULL));
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_EQUAL_STRING(META_TRUE("pm5.state"), s_frames[0]);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm5.state"));
    drain();
    stream_down();
}

static void noop_sub(const espos_sk_update_t *u, void *arg)
{
    (void)u;
    (void)arg;
}

TEST_CASE("subscriptions go out before the supportsPut meta", "[inbound][putmeta]")
{
    stream_down();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm6.state", on_put, NULL));
    int h = espos_sk_subscribe("pm6.x", 1000, noop_sub, NULL);
    TEST_ASSERT_GREATER_THAN(0, h);
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(2, s_n);
    TEST_ASSERT_NOT_NULL(strstr(s_frames[0], "\"subscribe\""));
    TEST_ASSERT_EQUAL_STRING(META_TRUE("pm6.state"), s_frames[1]);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_unsubscribe(h));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm6.state"));
    drain();
    stream_down();
}

/* A full table of handlers, one swapped for another before the stream task
 * got to it: the new path is announced and the old one still withdrawn. */
TEST_CASE("a handler that takes a full table's slot keeps the old path's withdrawal", "[inbound][putmeta]")
{
    char path[32];
    stream_up();
    for (int i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        snprintf(path, sizeof(path), "pm7.%d", i);
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register(path, on_put, NULL));
    }
    drain();
    TEST_ASSERT_EQUAL(ESPOS_SK_MAX_PUT_HANDLERS, frames_with("\"supportsPut\":true"));
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, espos_sk_put_handler_register("pm7.new", on_put, NULL));

    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm7.0"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm7.new", on_put, NULL));
    drain();
    TEST_ASSERT_EQUAL(2, s_n);
    TEST_ASSERT_EQUAL_STRING(META_FALSE("pm7.0"), s_frames[0]);
    TEST_ASSERT_EQUAL_STRING(META_TRUE("pm7.new"), s_frames[1]);

    /* every path that goes is withdrawn, also all at once while offline */
    espos_sk_inbound_set_connected(false);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm7.new"));
    for (int i = 1; i < ESPOS_SK_MAX_PUT_HANDLERS; i++) {
        snprintf(path, sizeof(path), "pm7.%d", i);
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister(path));
    }
    stream_up();
    drain();
    TEST_ASSERT_EQUAL(ESPOS_SK_MAX_PUT_HANDLERS, s_n);
    TEST_ASSERT_EQUAL(ESPOS_SK_MAX_PUT_HANDLERS, frames_with("\"supportsPut\":false"));
    TEST_ASSERT_EQUAL(1, frames_with(META_FALSE("pm7.new")));
    stream_down();
}

TEST_CASE("supportsPut is the device's own while it has a handler or owes a withdrawal", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_FALSE(espos_sk_inbound_owns_put_meta("pm11.state"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm11.state", on_put, NULL));
    TEST_ASSERT_TRUE(espos_sk_inbound_owns_put_meta("pm11.state"));
    drain();
    espos_sk_inbound_set_connected(false);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm11.state"));
    TEST_ASSERT_TRUE(espos_sk_inbound_owns_put_meta("pm11.state"));
    stream_up();
    drain();
    TEST_ASSERT_FALSE(espos_sk_inbound_owns_put_meta("pm11.state"));
    TEST_ASSERT_FALSE(espos_sk_inbound_owns_put_meta(NULL));
    stream_down();
}

TEST_CASE("a meta GET can tell its own path's handler changed, and only that one", "[inbound][putmeta]")
{
    uint32_t g = espos_sk_inbound_put_gen();
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_UNCHANGED, espos_sk_inbound_put_touched("pm12.a", g));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm12.b", on_put, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm12.b"));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_UNCHANGED, espos_sk_inbound_put_touched("pm12.a", g));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_CHANGED, espos_sk_inbound_put_touched("pm12.b", g));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_UNCHANGED, espos_sk_inbound_put_touched("pm12.b", espos_sk_inbound_put_gen()));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_UNCHANGED, espos_sk_inbound_put_touched(NULL, g));
    stream_up();
    drain();
    stream_down();
}

/* A slot taken over by another path loses the old path's history, so a GET
 * that began before then cannot tell what happened to its path: unknown, not
 * changed, so the caller asks again instead of claiming the flag. */
TEST_CASE("a handler slot taken over by another path leaves every path unknown", "[inbound][putmeta]")
{
    char path[32];
    stream_down();
    /* fill the table so the next register must take over a used slot */
    for (int i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS - 1; i++) {
        snprintf(path, sizeof(path), "pm13.f%d", i);
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register(path, on_put, NULL));
    }
    uint32_t g = espos_sk_inbound_put_gen();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm13.a", on_put, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm13.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm13.b", on_put, NULL));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_UNKNOWN, espos_sk_inbound_put_touched("pm13.a", g));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_UNKNOWN, espos_sk_inbound_put_touched("pm13.x", g));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_CHANGED, espos_sk_inbound_put_touched("pm13.b", g));
    TEST_ASSERT_EQUAL(ESPOS_SK_PUT_UNCHANGED, espos_sk_inbound_put_touched("pm13.a", espos_sk_inbound_put_gen()));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm13.b"));
    for (int i = 0; i < ESPOS_SK_MAX_PUT_HANDLERS - 1; i++) {
        snprintf(path, sizeof(path), "pm13.f%d", i);
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister(path));
    }
    stream_up();
    drain();
    stream_down();
}

static char s_seen_id[32];
static char s_other_task_id[32];

static void peek_task(void *arg)
{
    const char *id = espos_sk_put_request_id();
    snprintf(s_other_task_id, sizeof(s_other_task_id), "%s", id ? id : "(null)");
    xTaskNotifyGive((TaskHandle_t)arg);
    vTaskDelete(NULL);
}

static esp_err_t on_put_later(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    const char *id = espos_sk_put_request_id();
    snprintf(s_seen_id, sizeof(s_seen_id), "%s", id ? id : "(null)");
    /* another task asking while the handler runs gets nothing */
    xTaskCreate(peek_task, "peek", 4096, xTaskGetCurrentTaskHandle(), 5, NULL);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    return ESPOS_SK_PUT_PENDING;
}

/* A handler that answers once the work is done needs the request's id;
 * without it ESPOS_SK_PUT_PENDING leaves the client waiting 60 s. */
TEST_CASE("a handler sees its request id and answers later", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm20.state", on_put_later, NULL));
    drain();
    TEST_ASSERT_NULL(espos_sk_put_request_id());

    const char *put = "{\"requestId\":\"req-20\",\"context\":\"vessels.self\","
                      "\"put\":[{\"path\":\"pm20.state\",\"value\":true}]}";
    char err[64];
    TEST_ASSERT_TRUE(espos_sk_inbound_handle_frame(put, strlen(put), err, sizeof(err)));
    TEST_ASSERT_EQUAL_STRING("req-20", s_seen_id);
    TEST_ASSERT_EQUAL_STRING("(null)", s_other_task_id);
    TEST_ASSERT_NULL(espos_sk_put_request_id()); /* only while the handler runs */
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"state\":\"PENDING\""));
    TEST_ASSERT_EQUAL(0, frames_with("COMPLETED"));

    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond("req-20", "COMPLETED", 200, NULL));
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-20\""));
    TEST_ASSERT_EQUAL(1, frames_with("COMPLETED"));

    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm20.state"));
    drain();
    stream_down();
}

static esp_err_t on_put_fast(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    /* the work finished before the handler returned */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond(espos_sk_put_request_id(), "COMPLETED", 200, NULL));
    return ESPOS_SK_PUT_PENDING;
}

/* A worker task can finish before the handler that queued the work returns.
 * PENDING after COMPLETED would leave the client waiting for an answer it
 * already had. */
TEST_CASE("an answer sent before the handler returns follows its PENDING", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm21.state", on_put_fast, NULL));
    drain();
    const char *put = "{\"requestId\":\"req-21\",\"context\":\"vessels.self\","
                      "\"put\":[{\"path\":\"pm21.state\",\"value\":true}]}";
    char err[64];
    TEST_ASSERT_TRUE(espos_sk_inbound_handle_frame(put, strlen(put), err, sizeof(err)));
    drain();
    TEST_ASSERT_EQUAL(2, s_n);
    TEST_ASSERT_NOT_NULL(strstr(s_frames[0], "\"state\":\"PENDING\""));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[1], "\"state\":\"COMPLETED\""));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[1], "\"requestId\":\"req-21\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm21.state"));
    drain();
    stream_down();
}

/* With room for one frame only, the answer goes and the PENDING does not:
 * the answer is what the client waits for. */
TEST_CASE("an early answer keeps the last free slot", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm22.state", on_put_fast, NULL));
    drain();
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    free(espos_sk_inbound_take_frame()); /* one slot free */
    const char *put = "{\"requestId\":\"req-22\",\"context\":\"vessels.self\","
                      "\"put\":[{\"path\":\"pm22.state\",\"value\":true}]}";
    char err[64];
    TEST_ASSERT_TRUE(espos_sk_inbound_handle_frame(put, strlen(put), err, sizeof(err)));
    drain();
    TEST_ASSERT_EQUAL(0, frames_with("\"state\":\"PENDING\""));
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-22\""));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[s_n - 1], "\"state\":\"COMPLETED\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm22.state"));
    drain();
    stream_down();
}
