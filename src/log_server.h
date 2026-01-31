/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * Log ring buffer capture and HTTP server for viewing
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize log capture (hook into ESP log system)
 * Call early in app_main before any logging
 */
void log_server_init(void);

/**
 * @brief Start HTTP server for log viewing
 * Call after WiFi is connected
 */
void log_server_start(void);

#ifdef __cplusplus
}
#endif
