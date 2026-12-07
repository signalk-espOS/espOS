/*
 * SPDX-FileCopyrightText: 2026 Marcel Verpaalen
 * SPDX-License-Identifier: Apache-2.0
 *
 * The serial config console's device side: the reader task(s) and the
 * operations that bind console_cmd.c to espos_config and espos_wifi.
 *
 * Input. esp_stdio_install_io_driver() puts the firmware's primary console
 * (UART, USB-Serial-JTAG or USB-CDC, whichever Kconfig chose) into blocking,
 * driver-backed mode -- the same call esp_console's REPL makes -- and a task
 * reads stdin a byte at a time. On the ESP32-S3's default configuration the
 * primary console is UART0 and the native USB port is only a SECONDARY
 * output, which IDF does not read; yet that USB port is the only cable many
 * boards have. So when CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG is set,
 * a second task polls /dev/secondary without a driver (the RX FIFO is read
 * directly; USB flow control holds the host back while the FIFO is full, so
 * nothing is lost to the polling interval).
 *
 * Output goes to stdout, so it reaches the primary console and the
 * secondary mirror alike. One fwrite per reply line keeps a log line from
 * another task out of the middle of it.
 */
#include "espos_console.h"

#include "sdkconfig.h"

#if CONFIG_ESPOS_CONSOLE && !CONFIG_IDF_TARGET_LINUX && !CONFIG_ESP_CONSOLE_NONE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_stdio.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "console_cmd.h"
#include "espos_cfg_keys.h"
#include "espos_config.h"

#if ESPOS_HAVE_WIFI && CONFIG_ESPOS_WIFI
#define HAVE_WIFI 1
#include "espos_wifi.h"
#else
#define HAVE_WIFI 0
#endif

static const char *TAG = "espos_console";

#define STR_(x) #x
#define STR(x)  STR_(x)

static struct {
    bool started;
    SemaphoreHandle_t lock; /* one command at a time, whichever port it came from */
    espos_console_t console;
} s;

/* ------------------------------------------------------------ operations */

static void op_write(void *ctx, const char *buf, size_t len)
{
    (void)ctx;
    fwrite(buf, 1, len, stdout);
    fflush(stdout);
}

static esp_err_t op_config_export(void *ctx, const char *ns, char **out_json)
{
    (void)ctx;
    return espos_config_export_json(ns, /*include_secrets=*/false, out_json);
}

static esp_err_t op_config_import(void *ctx, const char *json, size_t len, char **out_report)
{
    (void)ctx;
    /* ignore_unknown=false, as PUT /api/v1/config: a typo is an error, not a
     * key silently dropped. */
    return espos_config_import_json(json, len, /*ignore_unknown=*/false, NULL, out_report);
}

static esp_err_t op_wifi_status(void *ctx, espos_console_wifi_t *out)
{
    (void)ctx;
#if HAVE_WIFI
    espos_wifi_status_t st;
    esp_err_t err = espos_wifi_get_status(&st);
    if (err != ESP_OK) {
        return err;
    }
    out->state = espos_wifi_state_str(st.sm.state);
    out->reason = st.sm.reason;
    out->reason_text = espos_wifi_reason_str(st.sm.reason);
    out->rssi = st.rssi;
    if (st.sm.state == ESPOS_WIFI_ST_OBTAINING_IP || st.sm.state == ESPOS_WIFI_ST_CONNECTED) {
        snprintf(out->ssid, sizeof(out->ssid), "%s", st.sm.link.ssid);
    } else {
        out->rssi = 0;
    }
    if (st.sm.state == ESPOS_WIFI_ST_CONNECTED) {
        snprintf(out->ip, sizeof(out->ip), "%s", st.sm.ip.ip);
    }
    return ESP_OK;
#else
    (void)out;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static void op_api_key(void *ctx, char *buf, size_t len)
{
    (void)ctx;
    buf[0] = '\0';
    if (espos_config_get_str(ESPOS_CFG_NS_HTTPD, ESPOS_CFG_HTTPD_API_KEY, buf, len, NULL) != ESP_OK) {
        /* Cannot tell whether a key is set: fail closed. A key nobody can
         * type keeps the console locked rather than open. */
        snprintf(buf, len, "%s", "\x01unreadable");
    }
}

static void op_restart(void *ctx)
{
    (void)ctx;
    fflush(stdout);
    esp_restart();
}

static void op_delay_ms(void *ctx, uint32_t ms)
{
    (void)ctx;
    vTaskDelay(pdMS_TO_TICKS(ms));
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

/* --------------------------------------------------------------- readers */

static void handle_byte(espos_console_line_t *line, int ch)
{
    espos_console_line_result_t r = espos_console_line_feed(line, ch);
    if (r == ESPOS_CONSOLE_LINE_MORE) {
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (r == ESPOS_CONSOLE_LINE_READY) {
        espos_console_exec(&s.console, line->buf);
    } else {
        espos_console_reply_error(&s.console, "line_too_long",
                                  "max " STR(CONFIG_ESPOS_CONSOLE_LINE_MAX) " bytes");
    }
    xSemaphoreGive(s.lock);
    espos_console_line_reset(line);
}

/* Takes the line buffer espos_console_start() allocated, so a console
 * that reports started always has a reader. */
static void primary_task(void *arg)
{
    espos_console_line_t line;
    espos_console_line_init(&line, arg, CONFIG_ESPOS_CONSOLE_LINE_MAX + 1);
    for (;;) {
        int ch = fgetc(stdin);
        if (ch == EOF) {
            /* A USB host that went away reports an error rather than
             * blocking; do not spin on it. */
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        handle_byte(&line, ch);
    }
}

#if CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
static char *alloc_line(espos_console_line_t *line)
{
    char *buf = malloc(CONFIG_ESPOS_CONSOLE_LINE_MAX + 1);
    if (buf) {
        espos_console_line_init(line, buf, CONFIG_ESPOS_CONSOLE_LINE_MAX + 1);
    }
    return buf;
}

static void secondary_task(void *arg)
{
    (void)arg;
    espos_console_line_t line;
    int fd = open("/dev/secondary", O_RDONLY | O_NONBLOCK);
    if (fd < 0 || !alloc_line(&line)) {
        ESP_LOGW(TAG, "USB-Serial-JTAG secondary port not readable; console on the primary port only");
        if (fd >= 0) {
            close(fd);
        }
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        char chunk[64];
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(20)); /* nothing yet, or no host attached */
            continue;
        }
        for (ssize_t i = 0; i < n; i++) {
            handle_byte(&line, (unsigned char)chunk[i]);
        }
        memset(chunk, 0, sizeof(chunk));
    }
}
#endif

esp_err_t espos_console_start(void)
{
    if (s.started) {
        return ESP_OK;
    }
    s.lock = xSemaphoreCreateMutex();
    if (!s.lock) {
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_ESPOS_CONSOLE_REQUIRE_KEY
    espos_console_init(&s.console, &kOps, NULL, true);
#else
    espos_console_init(&s.console, &kOps, NULL, false);
#endif
    char *primary_buf = malloc(CONFIG_ESPOS_CONSOLE_LINE_MAX + 1);
    if (!primary_buf) {
        vSemaphoreDelete(s.lock);
        s.lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    /* Drain what is queued before the driver takes the port over. */
    fflush(stdout);
    fsync(fileno(stdout));
    esp_err_t err = esp_stdio_install_io_driver();
    if (err != ESP_OK) {
        /* Most likely the application installed it already (its own REPL);
         * reading still works then, but two readers would steal each
         * other's bytes, so say so. */
        ESP_LOGW(TAG, "console driver: %s (another reader on this port?)", esp_err_to_name(err));
    }
    if (xTaskCreate(primary_task, "espos_console", CONFIG_ESPOS_CONSOLE_TASK_STACK, primary_buf, 2, NULL) != pdPASS) {
        free(primary_buf);
        vSemaphoreDelete(s.lock);
        s.lock = NULL;
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
    if (xTaskCreate(secondary_task, "espos_console2", CONFIG_ESPOS_CONSOLE_TASK_STACK, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "no task for the USB-Serial-JTAG port; console on the primary port only");
    }
#endif
    s.started = true;
    ESP_LOGI(TAG, "serial config console ready ('help'; replies start with '%s')", ESPOS_CONSOLE_PREFIX);
    return ESP_OK;
}

#else

esp_err_t espos_console_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif
