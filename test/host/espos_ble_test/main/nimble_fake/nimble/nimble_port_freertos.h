/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

typedef void TaskFunction_t_nimble(void *arg);
void nimble_port_freertos_init(TaskFunction_t_nimble *host_task_fn);
void nimble_port_freertos_deinit(void);
