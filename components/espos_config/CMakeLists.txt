# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
set(ESPOS_CONFIG_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/gen")
set(ESPOS_CONFIG_GEN_C "${ESPOS_CONFIG_GEN_DIR}/espos_config_gen.c")
set(ESPOS_CONFIG_GEN_H "${ESPOS_CONFIG_GEN_DIR}/include/espos_cfg_keys.h")
set(ESPOS_CONFIG_GEN_SCHEMA "${ESPOS_CONFIG_GEN_DIR}/espos_config_schema.json")
# The generator ships inside the component so a registry-installed copy is
# self-contained; nothing here may reach outside CMAKE_CURRENT_LIST_DIR.
set(ESPOS_CONFIG_GEN_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/tools/espos_gen_config.py")
# The include dir must exist at configure time for idf_component_register.
file(MAKE_DIRECTORY "${ESPOS_CONFIG_GEN_DIR}/include")

set(srcs
    src/espos_config.c
    src/espos_config_json.c
    src/backend_mem.c
    src/b64.c
    "${ESPOS_CONFIG_GEN_C}")

# The NVS backend needs nvs_flash; it builds for every chip target and (with
# the file-backed flash emulation) for the linux host too.
list(APPEND srcs src/backend_nvs.c)

# bootloader_support lends its entropy source for the boot id; the linux host
# has no such component and draws from the OS instead.
set(priv_requires espressif__cjson espos_health esp_hw_support)
if(NOT IDF_TARGET STREQUAL "linux")
    list(APPEND priv_requires bootloader_support)
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS include "${ESPOS_CONFIG_GEN_DIR}/include"
    REQUIRES nvs_flash
    PRIV_REQUIRES ${priv_requires})

# Generate schema + tables from every descriptor registered via
# espos_config_add_descriptor(). The list is read at generate time.
idf_build_get_property(python PYTHON)
idf_build_get_property(descriptors ESPOS_CONFIG_DESCRIPTORS GENERATOR_EXPRESSION)
# Default overrides (espos_config_set_default) go through a file, one per line,
# rather than the command line, which has a length limit on some hosts.
idf_build_get_property(default_overrides ESPOS_CONFIG_DEFAULTS GENERATOR_EXPRESSION)
set(ESPOS_CONFIG_GEN_DEFAULTS "${ESPOS_CONFIG_GEN_DIR}/default_overrides.txt")
file(GENERATE OUTPUT "${ESPOS_CONFIG_GEN_DEFAULTS}" CONTENT "$<JOIN:${default_overrides},\n>\n")
add_custom_command(
    OUTPUT "${ESPOS_CONFIG_GEN_C}" "${ESPOS_CONFIG_GEN_H}" "${ESPOS_CONFIG_GEN_SCHEMA}"
    COMMAND ${python} "${ESPOS_CONFIG_GEN_SCRIPT}"
            --schema-out "${ESPOS_CONFIG_GEN_SCHEMA}"
            --c-out "${ESPOS_CONFIG_GEN_C}"
            --h-out "${ESPOS_CONFIG_GEN_H}"
            --defaults-file "${ESPOS_CONFIG_GEN_DEFAULTS}"
            "${descriptors}"
    DEPENDS "${ESPOS_CONFIG_GEN_SCRIPT}" "${descriptors}" "${ESPOS_CONFIG_GEN_DEFAULTS}"
    COMMENT "espos_config: generating schema and descriptor tables"
    COMMAND_EXPAND_LISTS
    VERBATIM)
add_custom_target(espos_config_generate DEPENDS "${ESPOS_CONFIG_GEN_C}" "${ESPOS_CONFIG_GEN_H}")
add_dependencies(${COMPONENT_LIB} espos_config_generate)
set_source_files_properties("${ESPOS_CONFIG_GEN_C}" PROPERTIES GENERATED TRUE)
