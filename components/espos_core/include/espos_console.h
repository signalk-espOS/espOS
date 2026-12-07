/*
 * SPDX-FileCopyrightText: 2026 Marcel Verpaalen
 * SPDX-License-Identifier: Apache-2.0
 *
 * espos_console — an opt-in config console on the IDF console port
 * (CONFIG_ESPOS_CONSOLE): read and change settings and provision WiFi over
 * the USB cable, for a device that cannot get onto a network. Works on
 * USB-Serial-JTAG (ESP32-S3/C3/C6 native USB), USB-CDC and UART0, whichever
 * the firmware's console is; on a UART console with the USB-Serial-JTAG
 * secondary output (the ESP32-S3 default) it reads both ports.
 *
 * Commands, reply format and the API-key rule: docs/provisioning.md,
 * "Serial console".
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start the console task. espos_init() calls this when CONFIG_ESPOS_CONSOLE
 * is on; an application that brings espOS up piecemeal calls it after
 * espos_config_init(). Idempotent.
 *
 * Installs the console's blocking stdin driver (esp_stdio_install_io_driver),
 * so an application must not run its own esp_console REPL on the same port.
 *
 * ESP_ERR_NOT_SUPPORTED when the option is off, on the linux target, or with
 * CONFIG_ESP_CONSOLE_NONE.
 */
esp_err_t espos_console_start(void);

#ifdef __cplusplus
}
#endif
