/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The clock ble_nimble.c reads, set by the linux host test.
 */
#pragma once

#include <stdint.h>

int64_t esp_timer_get_time(void);
