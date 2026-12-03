# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
#
# espos_time: the device's wall clock. Core, because everything that wants to
# say WHEN something happened reads it — the delta engine's timestamps, the
# log's prefix, a reset record's `at`.
#
# It depends on espos_httpd (the /time endpoints) and espos_config, and NOT on
# espos_sk: the SignalK fallback is wired from the other side, because
# espos_sk already depends on this component and the reverse would close a
# cycle. What espos_time offers instead is espos_time_set(), which any source
# can call.
#
# The ranking, staleness and ISO 8601 rules are pure C (time_policy.c) behind
# a port; the host builds port_sim.c, which has no SNTP client and no memory
# that survives a process. The SNTP slot layout (sntp_slots.c) is pure C as
# well; only port_idf.c uses it, and the host test compiles it directly.
idf_build_get_property(target IDF_TARGET)
set(srcs src/time_policy.c src/espos_time.c src/api_time.c src/log_wallclock.c)
set(reqs espos_config espos_httpd)
set(priv_reqs espos_event espressif__cjson)
if(target STREQUAL "linux")
    list(APPEND srcs src/port_sim.c)
else()
    list(APPEND srcs src/port_idf.c src/sntp_slots.c)
    # esp_netif carries esp_netif_sntp.h and the client itself; lwip supplies
    # the SNTP implementation behind it; esp_hw_support has the deep-sleep and
    # RTC-memory attributes the carry needs.
    list(APPEND priv_reqs esp_netif lwip esp_timer esp_hw_support esp_system)
endif()
# WHOLE_ARCHIVE, and log_wallclock.c is the whole reason.
#
# That file exists only to provide STRONG definitions of two hooks that
# espos_httpd and espos_log declare weak -- the override direction avoids a
# dependency cycle, since espos_time already depends on espos_httpd for its
# own /time endpoints. But nothing in this component or any other CALLS
# anything in log_wallclock.c, and a linker pulls an object out of a static
# archive only when it resolves an undefined symbol. It never did, so the
# weak stubs stayed and /system/info reported `"synced": false, "source":
# "none"` on a device whose /time endpoint said sntp -- the same firmware
# disagreeing with itself.
#
# Found on hardware, not in a build: both answers are correct-looking on
# their own and only the pair is wrong. `nm` on the image is the proof --
# espos_httpd_wallclock_hook resolved as W (weak) with the T (strong) one
# sitting unused in libespos_time.a.
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS include
    REQUIRES ${reqs}
    PRIV_REQUIRES ${priv_reqs}
    WHOLE_ARCHIVE)

# lwIP's DHCP client hands every ACK's NTP servers to dhcp_set_ntp_servers(),
# which clears the configured servers after them (renewals included) and
# keeps a server from an earlier lease when an ACK carries none. Wrapping that
# call is the one place every ACK can be seen, so port_idf.c lays the slots
# out again each time. The -u keeps __wrap_ in the link however the archive
# is pulled, because once the wrap is on lwIP's call needs it to exist.
if(NOT target STREQUAL "linux" AND CONFIG_LWIP_DHCP_GET_NTP_SRV)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=dhcp_set_ntp_servers" "-u __wrap_dhcp_set_ntp_servers")
endif()

espos_config_add_descriptor(config/time.json)
