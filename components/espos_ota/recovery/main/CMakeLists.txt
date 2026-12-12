# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
# ESPOS_RECOVERY_COMPONENTS (see ../CMakeLists.txt) are required here as well:
# the prologue only keeps them in reach, and a minimal build links what main
# requires. espos_start() starts each one it finds linked.
set(_espos_recovery_extra "$ENV{ESPOS_RECOVERY_COMPONENTS}")
idf_component_register(SRCS main.c PRIV_REQUIRES espos_core espos_ota ${_espos_recovery_extra})
