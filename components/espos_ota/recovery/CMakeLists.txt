# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
#
# The recovery app of the safeboot layout (partitions/4mb-safeboot.csv,
# docs/ota.md "Safeboot"). It lives in the factory slot and does one job:
# install into ota_0 what the app handed over, then boot the app. A firmware
# project builds it once per chip and signs it with ITS OWN key, because the
# recovery checks every image against the key it is signed with.
#
#   idf.py -DIDF_TARGET=esp32 -DESPOS_RECOVERY_SIGNING_KEY=/path/key.pem build
#
# A board that reaches the network over Ethernet also passes the component
# and the board's settings: -DESPOS_RECOVERY_COMPONENTS=espos_eth
# -DESPOS_EXTRA_SDKCONFIG_DEFAULTS=<the board's defaults file>.
cmake_minimum_required(VERSION 3.22)
include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/espos_project.cmake")

# Everything that is not needed to reach the network and write a slot.
# espos_sk alone is ~64 KB; its dependents name it in their manifests, so they
# have to go too or the component manager brings it back.
set(EXCLUDE_COMPONENTS espos_sk espos_sk_flow espos_flow espos_devices espos_sensors espos_formulas espos_tone)

set(_espos_recovery_key "")
if(ESPOS_RECOVERY_SIGNING_KEY)
    set(_espos_recovery_key SIGNING_KEY "${ESPOS_RECOVERY_SIGNING_KEY}")
endif()
set(_espos_recovery_components "")
if(ESPOS_RECOVERY_COMPONENTS)
    set(_espos_recovery_components COMPONENTS ${ESPOS_RECOVERY_COMPONENTS})
endif()
# main/ must require them too, and IDF reads its requirements in a child
# CMake run that sees the environment but not this cache.
set(ENV{ESPOS_RECOVERY_COMPONENTS} "${ESPOS_RECOVERY_COMPONENTS}")
espos_project_prologue(NAME "espos-recovery" PARTITIONS "${ESPOS_PARTITIONS_DIR}/4mb-safeboot.csv"
                       ${_espos_recovery_key} ${_espos_recovery_components})
project(espos-recovery)
# No espos_project_ui_partition(): the recovery serves the UI built into it,
# and `idf.py flash` here must not overwrite the app's storage partition.

# IDF's own size check passes while any app slot fits, and ota_0 is the larger
# one: check the slot the recovery is flashed into.
idf_build_get_property(_espos_build_dir BUILD_DIR)
idf_build_get_property(_espos_project_bin PROJECT_BIN)
partition_table_add_check_size_target(espos_recovery_fits_factory
    DEPENDS gen_project_binary
    BINARY_PATH "${_espos_build_dir}/${_espos_project_bin}"
    PARTITION_TYPE app
    PARTITION_SUBTYPE factory)
add_dependencies(app espos_recovery_fits_factory)
