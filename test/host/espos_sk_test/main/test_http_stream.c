/* SPDX-FileCopyrightText: 2026 Jean-Laurent Girod
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sk_http_stream.h"
#include "unity.h"

typedef struct {
    size_t bytes, calls, fail_on;
} sink_t;

static esp_err_t write_bytes(void *ctx, const char *data, size_t len)
{
    sink_t *sink = ctx;
    TEST_ASSERT_NOT_NULL(data);
    sink->calls++;
    if (sink->calls == sink->fail_on) return ESP_FAIL;
    sink->bytes += len;
    return ESP_OK;
}

static esp_err_t emit(void *arg, espos_sk_http_write_fn write, void *ctx)
{
    (void)arg;
    /* Even a producer that ignores a failed write cannot send more. */
    write(ctx, "ab", 2);
    write(ctx, "cde", 3);
    return write(ctx, "f", 1);
}

TEST_CASE("a streamed HTTP body must match its declared length", "[http_stream]")
{
    espos_sk_http_stream_t stream = { .length = 6, .emit = emit };
    sink_t sink = { 0 };
    TEST_ASSERT_EQUAL(ESP_OK, espos_sk_http_stream_emit(&stream, write_bytes, &sink));
    TEST_ASSERT_EQUAL_UINT(6, sink.bytes);
    TEST_ASSERT_EQUAL_UINT(3, sink.calls);

    sink = (sink_t) { 0 };
    stream.length = 4;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, espos_sk_http_stream_emit(&stream, write_bytes, &sink));
    TEST_ASSERT_EQUAL_UINT(2, sink.bytes);
    TEST_ASSERT_EQUAL_UINT(1, sink.calls);

    sink = (sink_t) { 0 };
    stream.length = 7;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, espos_sk_http_stream_emit(&stream, write_bytes, &sink));
    TEST_ASSERT_EQUAL_UINT(6, sink.bytes);
}

TEST_CASE("a failed HTTP write stops the stream", "[http_stream]")
{
    const espos_sk_http_stream_t stream = { .length = 6, .emit = emit };
    sink_t sink = { .fail_on = 2 };
    TEST_ASSERT_EQUAL(ESP_FAIL, espos_sk_http_stream_emit(&stream, write_bytes, &sink));
    TEST_ASSERT_EQUAL_UINT(2, sink.calls);
    TEST_ASSERT_EQUAL_UINT(2, sink.bytes);
}
