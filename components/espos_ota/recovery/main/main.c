/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The whole recovery is espos_start(): WiFi from the app's own settings in
 * NVS, the web server and the OTA API. espos_ota sees that it runs from the
 * factory slot of a safeboot table and installs the handed-over image.
 */
#include "esp_err.h"
#include "espos.h"

void app_main(void)
{
    ESP_ERROR_CHECK(espos_start(NULL));
}
