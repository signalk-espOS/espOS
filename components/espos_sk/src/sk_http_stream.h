/* SPDX-FileCopyrightText: 2026 Jean-Laurent Girod
 * SPDX-License-Identifier: Apache-2.0
 *
 * Enforce the advertised Content-Length before any bytes reach the transport.
 * Kept independent of esp_http_client for the host tests.
 */
#pragma once

#include "espos_sk_http.h"

typedef struct {
    size_t remaining;
    espos_sk_http_write_fn write;
    void *write_arg;
    esp_err_t err;
} sk_http_stream_sink_t;

static inline esp_err_t sk_http_stream_write(const char *data, size_t len, void *arg)
{
    sk_http_stream_sink_t *sink = arg;
    if (sink->err != ESP_OK || !len) return sink->err;
    if (!data) return sink->err = ESP_ERR_INVALID_ARG;
    if (len > sink->remaining) return sink->err = ESP_ERR_INVALID_SIZE;
    sink->err = sink->write(data, len, sink->write_arg);
    if (sink->err == ESP_OK) sink->remaining -= len;
    return sink->err;
}

static inline esp_err_t espos_sk_http_stream_emit(const espos_sk_http_stream_t *stream,
                                                  espos_sk_http_write_fn write, void *write_arg)
{
    sk_http_stream_sink_t sink = { .remaining = stream->length, .write = write, .write_arg = write_arg };
    esp_err_t err = stream->emit(sk_http_stream_write, &sink, stream->arg);
    if (sink.err != ESP_OK) return sink.err;
    if (err != ESP_OK) return err;
    return sink.remaining ? ESP_ERR_INVALID_SIZE : ESP_OK;
}
