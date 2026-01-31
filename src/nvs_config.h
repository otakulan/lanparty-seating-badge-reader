/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * NVS configuration storage
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Runtime configuration (populated from NVS or set during provisioning)
extern char g_config_wifi_ssid[33];
extern char g_config_wifi_pass[65];
extern char g_config_api_url[129];
extern char g_config_api_token[129];
extern bool g_config_is_provisioned;

/**
 * @brief Check if device has been provisioned
 * @return true if provisioned
 */
bool nvs_config_is_provisioned(void);

/**
 * @brief Load configuration from NVS
 * @return true on success
 */
bool nvs_config_load(void);

/**
 * @brief Save current configuration to NVS
 * @return true on success
 */
bool nvs_config_save(void);

/**
 * @brief Erase all configuration from NVS
 */
void nvs_config_erase(void);

/**
 * @brief Set WiFi credentials (call before nvs_config_save)
 * @param ssid WiFi network name
 * @param password WiFi password
 */
void nvs_config_set_wifi(const char *ssid, const char *password);

/**
 * @brief Set API configuration (call before nvs_config_save)
 * @param url API base URL
 * @param token Bearer token
 */
void nvs_config_set_api(const char *url, const char *token);

#ifdef __cplusplus
}
#endif
