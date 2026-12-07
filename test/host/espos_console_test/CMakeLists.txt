# SPDX-FileCopyrightText: 2026 Marcel Verpaalen
# SPDX-License-Identifier: Apache-2.0
#
# Host (linux target) unit tests for the serial config console's command core
# (espos_core/src/console_cmd.c): line assembly, tokenising, auth, dispatch
# and the reply protocol, with config and WiFi stubbed. Build & run:
#
#   idf.py --preview set-target linux && idf.py build && ./build/espos_console_test.elf
#
cmake_minimum_required(VERSION 3.22)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(COMPONENTS main)
project(espos_console_test)
