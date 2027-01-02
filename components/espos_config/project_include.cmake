# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
#
# Included by the IDF build system for every project that has espos_config in
# its component list, before any component CMakeLists.txt is processed. It
# provides the registration hook that other components call (AFTER their
# idf_component_register) to contribute a config descriptor:
#
#     espos_config_add_descriptor(config/myns.json)
#
# The registered files are merged by this component's tools/espos_gen_config.py
# into the JSON Schema and the C descriptor tables compiled into espos_config.
# Registration is order-independent: the generator command reads the list
# through a generator expression, i.e. after every component has been
# processed (the same mechanism IDF's ldgen uses for linker fragments).

function(espos_config_add_descriptor file)
    if(NOT IS_ABSOLUTE "${file}")
        set(file "${CMAKE_CURRENT_LIST_DIR}/${file}")
    endif()
    if(NOT EXISTS "${file}")
        message(FATAL_ERROR "espos_config_add_descriptor: '${file}' does not exist")
    endif()
    idf_build_set_property(ESPOS_CONFIG_DESCRIPTORS "${file}" APPEND)
endfunction()

# A firmware that ships a component's settings with a different default than
# the component's own descriptor, such as a panel that carries the BLE gateway
# but starts with it off:
#
#     espos_config_set_default(ble enabled false)
#
# The value is JSON (true, 42, 1.5, "\"text\""), checked against the key's
# type and limits like the descriptor's own default, and the schema the web UI
# is built from shows it. Like the descriptors, overrides are collected here
# and read by the generator once every component has been processed, so it can
# be called from any CMakeLists.txt, main/ included.
function(espos_config_set_default ns key value)
    if(NOT ns MATCHES "^[a-z][a-z0-9_]*$" OR NOT key MATCHES "^[a-z][a-z0-9_]*$")
        message(FATAL_ERROR "espos_config_set_default: '${ns}' '${key}' is not a namespace and key name")
    endif()
    # Hex, because a CMake list element cannot hold every JSON text: a ';'
    # splits it and an unmatched '[' swallows the separator after it.
    string(HEX "${value}" hex)
    idf_build_set_property(ESPOS_CONFIG_DEFAULTS "${ns}.${key}=${hex}" APPEND)
endfunction()
