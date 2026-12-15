# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
idf_component_register(
    SRCS main.c
    INCLUDE_DIRS "."
    # espos_wifi_priv.h, for the band-scan hooks the harness drives
    PRIV_INCLUDE_DIRS "../../../../components/espos_wifi/src"
    PRIV_REQUIRES espos_config espos_httpd espos_wifi espos_sk espos_ota espos_power nvs_flash esp_partition esp_system espressif__cjson)

espos_config_add_descriptor(config/app.json)
