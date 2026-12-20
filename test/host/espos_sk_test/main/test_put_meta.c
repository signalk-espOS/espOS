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

/* What an empty queue takes: 16 frames, plus the 5 slots held for answers
 * when nothing holds them. */
#define QUEUE_FREE 21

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

static espos_sk_put_token_t s_deferred;
static espos_sk_put_token_t s_other_task_token = 1;

static void peek_task(void *arg)
{
    s_other_task_token = espos_sk_put_defer();
    xTaskNotifyGive((TaskHandle_t)arg);
    vTaskDelete(NULL);
}

static esp_err_t on_put_later(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    /* another task cannot defer this request */
    xTaskCreate(peek_task, "peek", 4096, xTaskGetCurrentTaskHandle(), 5, NULL);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    s_deferred = espos_sk_put_defer();
    if (!s_deferred) {
        return ESP_OK; /* could not defer: answer now */
    }
    TEST_ASSERT_EQUAL(s_deferred, espos_sk_put_defer()); /* same handler: same token */
    /* the work finishes before the handler returns: still after PENDING */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_deferred, 200, NULL));
    return ESPOS_SK_PUT_PENDING;
}

static int put_frame(const char *id, const char *paths_json)
{
    char put[256];
    snprintf(put, sizeof(put), "{\"requestId\":\"%s\",\"context\":\"vessels.self\",\"put\":[%s]}", id, paths_json);
    char err[64];
    return espos_sk_inbound_handle_frame(put, strlen(put), err, sizeof(err));
}

/* A handler that answers once the work is done needs a handle on the
 * request; without it ESPOS_SK_PUT_PENDING leaves the client waiting 60 s. */
TEST_CASE("a handler defers its answer", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm20.state", on_put_later, NULL));
    drain();
    TEST_ASSERT_EQUAL(0, espos_sk_put_defer()); /* not in a handler */
    TEST_ASSERT_TRUE(put_frame("req-20", "{\"path\":\"pm20.state\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_deferred);
    TEST_ASSERT_EQUAL(0, s_other_task_token);
    drain();
    TEST_ASSERT_EQUAL(2, s_n); /* one PENDING, not two */
    TEST_ASSERT_NOT_NULL(strstr(s_frames[0], "\"state\":\"PENDING\""));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[1], "\"state\":\"COMPLETED\""));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[1], "\"requestId\":\"req-20\""));
    /* answered: the token is spent */
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, espos_sk_put_complete(s_deferred, 200, NULL));
    s_deferred = 0;
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm20.state"));
    drain();
    stream_down();
}

/* With one free slot the PENDING would leave no room for the answer, so
 * the handler is told to answer at once instead. */
TEST_CASE("no deferring without room for the answer", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm22.state", on_put_later, NULL));
    drain();
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    free(espos_sk_inbound_take_frame()); /* one slot free */
    TEST_ASSERT_TRUE(put_frame("req-22", "{\"path\":\"pm22.state\",\"value\":true}"));
    TEST_ASSERT_EQUAL(0, s_deferred);
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-22\""));
    TEST_ASSERT_EQUAL(0, frames_with("\"state\":\"PENDING\""));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[s_n - 1], "\"state\":\"COMPLETED\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm22.state"));
    drain();
    stream_down();
}

static int s_applied;

static esp_err_t on_put_count(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    s_applied++;
    return ESP_OK;
}

/* With the queue full the answer could not go out, so the change must not
 * happen either: the client would read the silence as a failure. */
TEST_CASE("a PUT with no room for its answer is not applied", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm40.state", on_put_count, NULL));
    drain();
    s_applied = 0;
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    TEST_ASSERT_TRUE(put_frame("req-40", "{\"path\":\"pm40.state\",\"value\":true}"));
    TEST_ASSERT_EQUAL(0, s_applied);
    drain(); /* the refusal goes out as soon as there is room */
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-40\""));
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":503"));
    TEST_ASSERT_TRUE(put_frame("req-41", "{\"path\":\"pm40.state\",\"value\":true}"));
    TEST_ASSERT_EQUAL(1, s_applied);
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-41\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm40.state"));
    drain();
    stream_down();
}

/* A malformed PUT that finds the queue full still learns it was malformed,
 * once there is room, instead of timing out. */
TEST_CASE("a refusal that finds the queue full goes out later", "[inbound][putmeta]")
{
    stream_up();
    espos_sk_inbound_tick(3000);
    drain();
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    TEST_ASSERT_TRUE(put_frame("req-42", "{\"value\":true}"));
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, espos_sk_send_raw("{\"filler\":1}"));
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-42\""));
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":400"));
    stream_down();
}

/* Answers kept for later keep their order, and are given up after the
 * same time a deferral is. */
TEST_CASE("kept answers go out in order and expire", "[inbound][putmeta]")
{
    stream_up();
    espos_sk_inbound_tick(5000);
    drain();
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond("req-43", "PENDING", 202, NULL));
    free(espos_sk_inbound_take_frame()); /* one slot: the PENDING moves in */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond("req-43", "COMPLETED", 200, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond("req-45", "COMPLETED", 200, NULL));
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-45\""));
    int pending = -1, completed = -1;
    for (int i = 0; i < s_n; i++) {
        if (strstr(s_frames[i], "\"req-43\"")) {
            if (strstr(s_frames[i], "PENDING")) {
                pending = i;
            } else {
                completed = i;
            }
        }
    }
    TEST_ASSERT_TRUE(pending >= 0 && completed > pending);

    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond("req-44", "COMPLETED", 200, NULL));
    uint32_t lost = espos_sk_inbound_answers_lost();
    espos_sk_inbound_tick(5000 + 66000); /* still no room when it expires */
    TEST_ASSERT_EQUAL(lost + 1, espos_sk_inbound_answers_lost());
    drain();
    TEST_ASSERT_EQUAL(0, frames_with("\"requestId\":\"req-44\""));
    TEST_ASSERT_EQUAL(QUEUE_FREE, frames_with("\"filler\""));
    stream_down();
}

static espos_sk_put_token_t s_kept;

static esp_err_t on_put_keep(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    s_kept = espos_sk_put_defer();
    return s_kept ? ESPOS_SK_PUT_PENDING : ESP_OK;
}

/* Answers kept for want of room never take the slot a deferred answer
 * holds, and do not crowd that answer out of the place it waits in. */
TEST_CASE("kept answers leave a deferred answer its slot", "[inbound][putmeta]")
{
    stream_up();
    espos_sk_inbound_tick(7000);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm46.state", on_put_keep, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-46", "{\"path\":\"pm46.state\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept);
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    for (int i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond("req-47", "COMPLETED", 200, NULL));
    }
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, espos_sk_put_respond("req-48", "COMPLETED", 200, NULL));
    free(espos_sk_inbound_take_frame()); /* a slot frees: a kept answer moves in, not into the reserved one */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_kept, 200, NULL));
    s_kept = 0;
    drain();
    TEST_ASSERT_EQUAL(4, frames_with("\"requestId\":\"req-47\""));
    int done = 0;
    for (int i = 0; i < s_n; i++) {
        done += strstr(s_frames[i], "\"req-46\"") && strstr(s_frames[i], "COMPLETED");
    }
    TEST_ASSERT_EQUAL(1, done);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm46.state"));
    drain();
    stream_down();
}

/* Frames from other tasks may fill the queue while the work runs; the
 * answer the deferred PUT owes still finds its slot. */
TEST_CASE("a deferred answer keeps its slot", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm23.state", on_put_keep, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-23", "{\"path\":\"pm23.state\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept);
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_kept, 200, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, espos_sk_put_complete(s_kept, 200, NULL));
    s_kept = 0;
    drain();
    TEST_ASSERT_EQUAL(2, frames_with("\"requestId\":\"req-23\""));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[s_n - 1], "\"state\":\"COMPLETED\""));
    /* the slot is free again for ordinary frames */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_send_raw("{\"filler\":2}"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm23.state"));
    drain();
    stream_down();
}

static esp_err_t on_put_bare_pending(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    return ESPOS_SK_PUT_PENDING;
}

/* PENDING with nothing kept to answer with would never be followed up. */
TEST_CASE("PENDING without deferring is answered 502", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm24.state", on_put_bare_pending, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-24", "{\"path\":\"pm24.state\",\"value\":true}"));
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    TEST_ASSERT_NOT_NULL(strstr(s_frames[0], "\"statusCode\":502"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm24.state"));
    drain();
    stream_down();
}

/* A worker that never answers must not hold its slot for good, and its
 * late answer sends nothing. */
TEST_CASE("an unanswered deferral gives its slot back", "[inbound][putmeta]")
{
    stream_up();
    espos_sk_inbound_tick(1000);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm25.state", on_put_keep, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-25", "{\"path\":\"pm25.state\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept);
    drain();
    int before = 0;
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
        before++;
    }
    drain();
    espos_sk_inbound_tick(1000 + 66000);
    int after = 0;
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
        after++;
    }
    TEST_ASSERT_EQUAL(before + 1, after);
    drain();
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, espos_sk_put_complete(s_kept, 200, NULL));
    s_kept = 0;
    drain();
    TEST_ASSERT_EQUAL(0, s_n);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm25.state"));
    drain();
    stream_down();
}

/* A reconnect ends every deferral: a worker from before it sends nothing,
 * even when a new request reuses the id. */
TEST_CASE("a deferral ends with its connection", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm31.state", on_put_keep, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-31", "{\"path\":\"pm31.state\",\"value\":true}"));
    espos_sk_put_token_t old = s_kept;
    TEST_ASSERT_NOT_EQUAL(0, old);
    stream_down();
    stream_up();
    drain();
    TEST_ASSERT_TRUE(put_frame("req-31", "{\"path\":\"pm31.state\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept);
    TEST_ASSERT_NOT_EQUAL(old, s_kept);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, espos_sk_put_complete(old, 200, NULL));
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"state\":\"PENDING\""));
    TEST_ASSERT_EQUAL(0, frames_with("\"state\":\"COMPLETED\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_kept, 200, NULL));
    s_kept = 0;
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"state\":\"COMPLETED\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm31.state"));
    drain();
    stream_down();
}

static bool s_second_got_token;
static int s_second_runs;

static esp_err_t on_put_second(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    s_second_runs++;
    s_second_got_token = espos_sk_put_defer() != 0;
    return ESP_OK;
}

/* The paths of one request share its id: once the first deferred, even
 * after its worker already answered, the second may not defer, and its
 * success does not close the request a second time. */
TEST_CASE("one deferral per request", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm26.a", on_put_later, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm26.b", on_put_second, NULL));
    drain();
    s_second_runs = 0;
    TEST_ASSERT_TRUE(put_frame("req-26", "{\"path\":\"pm26.a\",\"value\":true},{\"path\":\"pm26.b\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_deferred);
    s_deferred = 0;
    TEST_ASSERT_FALSE(s_second_got_token);
    TEST_ASSERT_EQUAL(1, s_second_runs);
    drain();
    TEST_ASSERT_EQUAL(2, frames_with("\"requestId\":\"req-26\""));
    TEST_ASSERT_EQUAL(1, frames_with("\"state\":\"COMPLETED\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm26.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm26.b"));
    drain();
    stream_down();
}

static esp_err_t on_put_ok(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    return ESP_OK;
}

/* The other order: a path that succeeded at once does not close the
 * request ahead of a later path's deferred outcome. */
TEST_CASE("a later path may defer after an earlier one succeeded", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm27.a", on_put_ok, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm27.b", on_put_keep, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-27", "{\"path\":\"pm27.a\",\"value\":true},{\"path\":\"pm27.b\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept);
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-27\""));
    TEST_ASSERT_EQUAL(0, frames_with("\"state\":\"COMPLETED\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_kept, 200, NULL));
    s_kept = 0;
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"state\":\"COMPLETED\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm27.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm27.b"));
    drain();
    stream_down();
}

static esp_err_t on_put_fail(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    /* other tasks fill the queue while the paths run */
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    return ESP_FAIL;
}

/* A path that failed decides the request, even with the queue full and
 * another path's worker still to answer; that answer is then dropped and
 * its slot is free again at once. */
TEST_CASE("a later path's failure answers a deferred request", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm28.a", on_put_keep, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm28.b", on_put_fail, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-28", "{\"path\":\"pm28.a\",\"value\":true},{\"path\":\"pm28.b\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, espos_sk_put_complete(s_kept, 200, NULL));
    s_kept = 0;
    drain();
    TEST_ASSERT_EQUAL(2, frames_with("\"requestId\":\"req-28\""));
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":502"));
    TEST_ASSERT_EQUAL(0, frames_with("\"statusCode\":200"));
    int n = 0;
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
        n++;
    }
    TEST_ASSERT_EQUAL(QUEUE_FREE, n); /* no slot stays kept for the dropped answer */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm28.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm28.b"));
    drain();
    stream_down();
}

/* An answered deferral gives its slot back at once, not at expiry. */
TEST_CASE("answered deferrals free their slots", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm29.state", on_put_keep, NULL));
    drain();
    for (int i = 0; i < 10; i++) {
        char id[16];
        snprintf(id, sizeof(id), "req-29-%d", i);
        TEST_ASSERT_TRUE(put_frame(id, "{\"path\":\"pm29.state\",\"value\":true}"));
        TEST_ASSERT_NOT_EQUAL(0, s_kept);
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_kept, 200, NULL));
        s_kept = 0;
        drain();
    }
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm29.state"));
    drain();
    stream_down();
}

static esp_err_t on_put_fill(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    return ESP_OK;
}

/* The answer is sent after every path ran; frames from other tasks that
 * fill the queue meanwhile cannot take its slot. */
TEST_CASE("a PUT's answer keeps its slot while its paths run", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm30.a", on_put_fill, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm30.b", on_put_ok, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-30", "{\"path\":\"pm30.a\",\"value\":true},{\"path\":\"pm30.b\",\"value\":true}"));
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"requestId\":\"req-30\""));
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":200"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm30.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm30.b"));
    drain();
    stream_down();
}

/* A long message is cut at a whole character, never inside one. */
TEST_CASE("a deferred answer's message keeps whole characters", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm32.state", on_put_keep, NULL));
    drain();
    TEST_ASSERT_TRUE(put_frame("req-32", "{\"path\":\"pm32.state\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept);
    char msg[80];
    memset(msg, 'a', 62);
    strcpy(msg + 62, "\xc3\xa9tail"); /* é straddles the 63-byte limit */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_kept, 500, msg));
    s_kept = 0;
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":500"));
    TEST_ASSERT_NULL(strstr(s_frames[s_n - 1], "\xc3"));
    TEST_ASSERT_NOT_NULL(strstr(s_frames[s_n - 1], "aaaaaaaa\""));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm32.state"));
    drain();
    stream_down();
}

/* Answers owed by workers hold slots, but never the 16 that outgoing PUTs
 * and raw sends had before answers were held. */
TEST_CASE("held answers leave other frames their room", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm33.a", on_put_keep, NULL));
    drain();
    espos_sk_put_token_t tok[4];
    for (int i = 0; i < 4; i++) {
        char id[16];
        snprintf(id, sizeof(id), "req-33%d", i);
        TEST_ASSERT_TRUE(put_frame(id, "{\"path\":\"pm33.a\",\"value\":true}"));
        TEST_ASSERT_NOT_EQUAL(0, s_kept);
        tok[i] = s_kept;
    }
    drain();
    int n = 0;
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
        n++;
    }
    TEST_ASSERT_GREATER_OR_EQUAL(16, n);
    for (int i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(tok[i], 200, NULL));
    }
    drain();
    TEST_ASSERT_EQUAL(4, frames_with("\"statusCode\":200"));
    s_kept = 0;
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm33.a"));
    drain();
    stream_down();
}

/* espos_sk_flush() waits on this: an answer given and not yet written is
 * still owed, whether queued, kept for room or being written. */
TEST_CASE("an answer counts as owed until it was written", "[inbound][putmeta]")
{
    stream_up();
    drain();
    TEST_ASSERT_FALSE(espos_sk_inbound_frames_owed());
    while (espos_sk_send_raw("{\"filler\":1}") == ESP_OK) {
    }
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_respond("req-34", "COMPLETED", 200, NULL));
    TEST_ASSERT_TRUE(espos_sk_inbound_frames_owed());
    char *f;
    int left = QUEUE_FREE;
    while (left-- > 0 && (f = espos_sk_inbound_take_frame()) != NULL) {
        free(f);
    }
    f = espos_sk_inbound_take_frame(); /* the kept answer, now being written */
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_NOT_NULL(strstr(f, "req-34"));
    free(f);
    TEST_ASSERT_TRUE(espos_sk_inbound_frames_owed());
    TEST_ASSERT_NULL(espos_sk_inbound_take_frame()); /* asked again: it went */
    TEST_ASSERT_FALSE(espos_sk_inbound_frames_owed());
    stream_down();
}

/* A worker asks before it acts: a request given up is no longer live. */
TEST_CASE("a deferred request is live until answered or given up", "[inbound][putmeta]")
{
    stream_up();
    espos_sk_inbound_tick(1000);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm35.a", on_put_keep, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm35.b", on_put_fail, NULL));
    drain();
    TEST_ASSERT_FALSE(espos_sk_put_live(0));

    TEST_ASSERT_TRUE(put_frame("req-35a", "{\"path\":\"pm35.a\",\"value\":true}"));
    espos_sk_put_token_t answered = s_kept;
    TEST_ASSERT_TRUE(espos_sk_put_live(answered));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(answered, 200, NULL));
    TEST_ASSERT_FALSE(espos_sk_put_live(answered));

    TEST_ASSERT_TRUE(put_frame("req-35b", "{\"path\":\"pm35.a\",\"value\":true},{\"path\":\"pm35.b\",\"value\":true}"));
    TEST_ASSERT_FALSE(espos_sk_put_live(s_kept)); /* the other path failed */
    drain(); /* on_put_fail filled the queue */

    TEST_ASSERT_TRUE(put_frame("req-35c", "{\"path\":\"pm35.a\",\"value\":true}"));
    espos_sk_put_token_t expiring = s_kept;
    TEST_ASSERT_NOT_EQUAL(0, expiring);
    espos_sk_inbound_tick(1000 + 59000);
    TEST_ASSERT_TRUE(espos_sk_put_live(expiring));
    /* the server gave up at 60 s; the answer is still kept until 65 s */
    espos_sk_inbound_tick(1000 + 61000);
    TEST_ASSERT_FALSE(espos_sk_put_live(expiring));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(expiring, 200, NULL));
    drain();

    TEST_ASSERT_TRUE(put_frame("req-35d", "{\"path\":\"pm35.a\",\"value\":true}"));
    espos_sk_put_token_t dropped = s_kept;
    /* closing: answers are refused at once, but still count as owed until
     * the queues are cleared, so a flush sees the drop and not success */
    espos_sk_inbound_revoke();
    TEST_ASSERT_FALSE(espos_sk_put_live(dropped));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, espos_sk_put_complete(dropped, 200, NULL));
    TEST_ASSERT_TRUE(espos_sk_inbound_frames_owed());
    espos_sk_inbound_set_connected(false);
    TEST_ASSERT_FALSE(espos_sk_put_live(dropped));
    TEST_ASSERT_FALSE(espos_sk_inbound_frames_owed());
    s_kept = 0;
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm35.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm35.b"));
    drain();
    stream_down();
}

static bool s_seen_live;
static bool s_seen_owed;

static esp_err_t on_put_owed(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    s_seen_owed = espos_sk_inbound_frames_owed();
    return ESP_OK;
}

/* A flush before sleeping must wait for a handler still at work, or the
 * device sleeps on a change it made and never confirmed. */
TEST_CASE("a running handler counts as owed", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm37.state", on_put_owed, NULL));
    drain();
    s_seen_owed = false;
    TEST_ASSERT_TRUE(put_frame("req-37", "{\"path\":\"pm37.state\",\"value\":true}"));
    TEST_ASSERT_TRUE(s_seen_owed);
    drain();
    TEST_ASSERT_FALSE(espos_sk_inbound_frames_owed());
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm37.state"));
    drain();
    stream_down();
}

static esp_err_t on_put_invalid(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t on_put_peek(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    s_seen_live = espos_sk_put_live(s_kept);
    return ESP_OK;
}

/* A worker asking while the request's later paths still run already sees
 * a failure of an earlier one; a deferral still at work counts for flush. */
TEST_CASE("a path's failure ends the deferral at once", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm36.a", on_put_keep, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm36.b", on_put_invalid, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm36.c", on_put_peek, NULL));
    drain();
    s_seen_live = true;
    s_kept = 0;
    TEST_ASSERT_TRUE(put_frame("req-36a", "{\"path\":\"pm36.a\",\"value\":true},{\"path\":\"pm36.b\",\"value\":true},"
                                          "{\"path\":\"pm36.c\",\"value\":true}"));
    TEST_ASSERT_NOT_EQUAL(0, s_kept); /* the first path did defer */
    TEST_ASSERT_FALSE(s_seen_live);
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":400"));
    TEST_ASSERT_FALSE(espos_sk_inbound_frames_owed());

    TEST_ASSERT_TRUE(put_frame("req-36b", "{\"path\":\"pm36.a\",\"value\":true}"));
    drain();
    TEST_ASSERT_TRUE(espos_sk_inbound_frames_owed()); /* the worker is still at it */
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_complete(s_kept, 200, NULL));
    s_kept = 0;
    drain();
    TEST_ASSERT_FALSE(espos_sk_inbound_frames_owed());
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm36.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm36.b"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm36.c"));
    drain();
    stream_down();
}

static char s_put_state[16];
static int s_put_calls;

static void on_put_result(const char *request_id, const char *state, int status_code, const char *message, void *arg)
{
    (void)request_id;
    (void)status_code;
    (void)message;
    (void)arg;
    snprintf(s_put_state, sizeof(s_put_state), "%s", state);
    s_put_calls++;
}

/* A device that defers its answer sends PENDING first and the final answer
 * up to 60 s later; the sending side must still be waiting for it. */
TEST_CASE("a PENDING answer extends the wait for the final one", "[inbound][putmeta]")
{
    stream_up();
    drain();
    s_put_calls = 0;
    uint32_t t0 = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put("pm38.state", "true", on_put_result, NULL));
    drain();
    TEST_ASSERT_EQUAL(1, s_n);
    const char *at = strstr(s_frames[0], "\"requestId\":\"");
    TEST_ASSERT_NOT_NULL(at);
    at += strlen("\"requestId\":\"");
    char id[48] = { 0 };
    const char *end = strchr(at, '"');
    TEST_ASSERT_NOT_NULL(end);
    memcpy(id, at, (size_t)(end - at));

    /* PENDING a second after the PUT: the wait counts from it, not from
     * the PUT, so it still runs at 65.5 s after the PUT */
    vTaskDelay(pdMS_TO_TICKS(1000));
    char reply[160];
    snprintf(reply, sizeof(reply), "{\"requestId\":\"%s\",\"state\":\"PENDING\",\"statusCode\":202}", id);
    char err[64];
    espos_sk_inbound_handle_frame(reply, strlen(reply), err, sizeof(err));
    TEST_ASSERT_EQUAL(1, s_put_calls);
    TEST_ASSERT_EQUAL_STRING("PENDING", s_put_state);

    espos_sk_inbound_tick(t0 + 30000); /* past the 10 s for a first answer */
    TEST_ASSERT_EQUAL(1, s_put_calls);
    espos_sk_inbound_tick(t0 + 65500);
    TEST_ASSERT_EQUAL(1, s_put_calls);
    snprintf(reply, sizeof(reply), "{\"requestId\":\"%s\",\"state\":\"COMPLETED\",\"statusCode\":200}", id);
    espos_sk_inbound_handle_frame(reply, strlen(reply), err, sizeof(err));
    TEST_ASSERT_EQUAL(2, s_put_calls);
    TEST_ASSERT_EQUAL_STRING("COMPLETED", s_put_state);

    /* and one that never comes still ends */
    uint32_t t1 = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put("pm38.state", "false", on_put_result, NULL));
    drain();
    at = strstr(s_frames[0], "\"requestId\":\"") + strlen("\"requestId\":\"");
    end = strchr(at, '"');
    memset(id, 0, sizeof(id));
    memcpy(id, at, (size_t)(end - at));
    snprintf(reply, sizeof(reply), "{\"requestId\":\"%s\",\"state\":\"PENDING\",\"statusCode\":202}", id);
    espos_sk_inbound_handle_frame(reply, strlen(reply), err, sizeof(err));
    TEST_ASSERT_EQUAL(3, s_put_calls);
    espos_sk_inbound_tick(t1 + 30000);
    TEST_ASSERT_EQUAL(3, s_put_calls);
    espos_sk_inbound_tick(t1 + 70000);
    TEST_ASSERT_EQUAL(4, s_put_calls);
    TEST_ASSERT_EQUAL_STRING("TIMEOUT", s_put_state);
    stream_down();
}

static int s_admit_calls;

static esp_err_t on_put_admit_count(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    s_admit_calls++;
    return ESP_OK;
}

/* A device about to sleep takes no new PUT: it would be cut off or never
 * confirmed. The client hears 503 instead of nothing. */
TEST_CASE("a closed admission answers 503 without the handler", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm39.state", on_put_admit_count, NULL));
    drain();
    s_admit_calls = 0;
    espos_sk_put_admit(false);
    TEST_ASSERT_TRUE(put_frame("req-39a", "{\"path\":\"pm39.state\",\"value\":true}"));
    TEST_ASSERT_EQUAL(0, s_admit_calls);
    drain();
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":503"));
    espos_sk_put_admit(true);
    TEST_ASSERT_TRUE(put_frame("req-39b", "{\"path\":\"pm39.state\",\"value\":true}"));
    TEST_ASSERT_EQUAL(1, s_admit_calls);
    drain();
    /* a reconnect while going to sleep does not take PUTs again */
    espos_sk_put_admit(false);
    stream_up();
    drain();
    TEST_ASSERT_TRUE(put_frame("req-39c", "{\"path\":\"pm39.state\",\"value\":true}"));
    TEST_ASSERT_EQUAL(1, s_admit_calls);
    espos_sk_put_admit(true);
    drain();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm39.state"));
    drain();
    stream_down();
}

static esp_err_t on_put_close(const char *path, const char *value_json, void *arg)
{
    (void)path;
    (void)value_json;
    (void)arg;
    s_admit_calls++;
    espos_sk_put_admit(false);
    return ESP_OK;
}

/* Admission is decided once per request: closing it while one runs must not
 * answer "not applied" for a request whose first path already acted. */
TEST_CASE("a request admitted before the close runs all its paths", "[inbound][putmeta]")
{
    stream_up();
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm41.a", on_put_close, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_register("pm41.b", on_put_admit_count, NULL));
    drain();
    s_admit_calls = 0;
    TEST_ASSERT_TRUE(put_frame("req-41", "{\"path\":\"pm41.a\",\"value\":true},{\"path\":\"pm41.b\",\"value\":true}"));
    TEST_ASSERT_EQUAL(2, s_admit_calls);
    drain();
    TEST_ASSERT_EQUAL(0, frames_with("\"statusCode\":503"));
    TEST_ASSERT_EQUAL(1, frames_with("\"statusCode\":200"));
    espos_sk_put_admit(true);
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm41.a"));
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_put_handler_unregister("pm41.b"));
    drain();
    stream_down();
}
