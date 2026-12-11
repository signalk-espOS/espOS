# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
set(ota_src "${CMAKE_CURRENT_LIST_DIR}/../../../../components/espos_ota")
idf_component_register(
    SRCS test_main.c test_manifest.c test_safeboot.c "${ota_src}/src/manifest.c" "${ota_src}/src/safeboot.c"
    INCLUDE_DIRS "." "${ota_src}/include" "${ota_src}/src"
    PRIV_REQUIRES unity espressif__cjson
    WHOLE_ARCHIVE)
