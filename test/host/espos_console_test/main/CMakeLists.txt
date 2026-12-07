# SPDX-FileCopyrightText: 2026 Marcel Verpaalen
# SPDX-License-Identifier: Apache-2.0
# Compiles the command core directly: it is pure C behind an operations
# table, so no espos_config, espos_wifi or console driver is needed.
set(core_src "${CMAKE_CURRENT_LIST_DIR}/../../../../components/espos_core/src")
idf_component_register(
    SRCS test_main.c test_console.c "${core_src}/console_cmd.c"
    INCLUDE_DIRS "." "${core_src}"
    PRIV_REQUIRES unity
    WHOLE_ARCHIVE)
