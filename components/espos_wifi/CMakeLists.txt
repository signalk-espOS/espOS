# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
idf_build_get_property(target IDF_TARGET)
set(srcs src/wifi_sm.c src/wifi_reason.c src/wifi_last_ap.c src/wifi_band.c src/wifi_scanq.c src/wifi_stall.c src/wifi_fresh.c src/wifi_hold.c src/wifi_txp.c src/wifi_ps.c src/wifi_qr.c src/wifi_bssid.c src/espos_wifi.c src/api_wifi.c src/coproc_update.c)
# espos_net is a public requirement: the station is one transport reporting
# into it, and a consumer that reached espos_mdns.h through this component's
# include path (it lived here until 0.7) still finds it there.
set(reqs espos_config espos_httpd espos_net)
# espos_health: the hosted watchdog reports a stale co-processor as a standing
# condition (espOS #164). No cycle -- espos_health requires none of ours, and
# this component already reaches it through espos_httpd.
set(priv_reqs espressif__cjson espos_event espos_health)
if(target STREQUAL "linux")
    # Host: scripted driver stand-in, no esp_wifi/lwIP on the simulator.
    list(APPEND srcs src/port_sim.c src/hosted_watchdog.c)
else()
    list(APPEND srcs src/port_idf.c src/portal_dns.c src/hosted_watchdog.c)
    # esp_coex: 802.15.4 coexistence for Zigbee and Thread builds (port_idf.c).
    # wpa_supplicant: the 802.11k neighbor report for the 5 GHz check.
    list(APPEND priv_reqs esp_wifi esp_coex esp_netif esp_event esp_timer lwip wpa_supplicant)
    # The co-processor update downloads its image and checks its hash
    # (coproc_update.c); compiled to a stub without esp_hosted.
    list(APPEND priv_reqs esp_http_client mbedtls app_update)
    # esp_hosted is only present on co-processor targets (P4 + C6 and
    # friends); the watchdog compiles to stubs without it. Declaring the
    # dependency unconditionally would break every native-radio build, so
    # key off the managed component actually being checked out.
    idf_build_get_property(project_dir PROJECT_DIR)
    if(EXISTS "${project_dir}/managed_components/espressif__esp_hosted/CMakeLists.txt")
        list(APPEND priv_reqs espressif__esp_hosted)
    endif()
endif()
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS include
    REQUIRES ${reqs}
    PRIV_REQUIRES ${priv_reqs})

# IDF's default station handler gives up the address at every disconnect,
# and lwIP then ends every TCP connection bound to it. port_idf.c keeps it
# through a short drop by taking that call over (wifi_hold.c). The -u keeps
# __wrap_ in the link however the archive is pulled, because once the wrap is
# on the handler's call needs it to exist.
if(NOT target STREQUAL "linux")
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=esp_netif_action_disconnected" "-u __wrap_esp_netif_action_disconnected")
endif()

espos_config_add_descriptor(config/wifi.json)
