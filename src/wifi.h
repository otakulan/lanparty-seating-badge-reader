/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * WiFi connection management
 */
#pragma once

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_CONNECTED_BIT BIT0

/**
 * @brief Initialize WiFi in station mode
 * @param ssid WiFi network name
 * @param password WiFi password
 */
void wifi_init(const char *ssid, const char *password);

/**
 * @brief Check if WiFi is connected
 * @return true if connected
 */
bool wifi_is_connected(void);

/**
 * @brief Get WiFi event group handle
 * @return Event group handle
 */
EventGroupHandle_t wifi_get_event_group(void);

#ifdef __cplusplus
}
#endif
