# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
idf_build_get_property(target IDF_TARGET)
set(srcs src/manifest.c src/safeboot.c src/espos_ota.c src/api_ota.c)
set(priv_reqs espressif__cjson esp_http_client espos_event nvs_flash)
if(target STREQUAL "linux")
    list(APPEND srcs src/port_sim.c)
else()
    list(APPEND srcs src/port_idf.c)
    list(APPEND priv_reqs esp_https_ota app_update esp_app_format esp_partition esp_timer mbedtls bootloader_support)
endif()
# "Is the network up" comes from espos_net, so OTA works over any transport.
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS include
    REQUIRES espos_config espos_httpd espos_net
    PRIV_REQUIRES ${priv_reqs})

# The one WiFi-specific question left in the confirm policy — no station
# configured at all, so confirm a new image after a grace period rather than
# roll back — is asked only when espos_wifi is in the build. Optional, so a
# firmware without WiFi (Ethernet, the H-series) links OTA unchanged.
# Namespace-tolerant component checks (espOS #138). Its own copy, because a
# component installed from the registry cannot reach a sibling's directory,
# and this component does not require espos_core. The file guards against
# being included twice.
include("${CMAKE_CURRENT_LIST_DIR}/cmake/espos_components.cmake")

espos_optional_requires(PRIVATE espos_wifi)
# espos_has_component(), not `IN_LIST BUILD_COMPONENTS` -- see espOS #138: that
# list holds namespaced target names for a registry install, so the bare name
# never matched and the no-station-configured grace period never applied.
espos_has_component(_have_wifi espos_wifi)
if(_have_wifi)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESPOS_OTA_HAVE_WIFI=1)
endif()

espos_config_add_descriptor(config/ota.json)
