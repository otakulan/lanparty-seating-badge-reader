/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * NVS configuration storage
 */

#include "nvs_config.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "nvs_config";

#define NVS_NAMESPACE       "badge_config"
#define NVS_KEY_PROVISIONED "provisioned"
#define NVS_KEY_WIFI_SSID   "wifi_ssid"
#define NVS_KEY_WIFI_PASS   "wifi_pass"
#define NVS_KEY_API_URL     "api_url"
#define NVS_KEY_API_TOKEN   "api_token"

// Runtime configuration globals
char g_config_wifi_ssid[33] = {0};
char g_config_wifi_pass[65] = {0};
char g_config_api_url[129] = {0};
char g_config_api_token[129] = {0};
bool g_config_is_provisioned = false;

// ----------------------------------------------------------------------------
// Public API
// ----------------------------------------------------------------------------

bool nvs_config_is_provisioned(void) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }

    uint8_t provisioned = 0;
    esp_err_t err = nvs_get_u8(nvs, NVS_KEY_PROVISIONED, &provisioned);
    nvs_close(nvs);

    return (err == ESP_OK && provisioned == 1);
}

bool nvs_config_load(void) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No config in NVS");
        return false;
    }

    size_t len;

    len = sizeof(g_config_wifi_ssid);
    if (nvs_get_str(nvs, NVS_KEY_WIFI_SSID, g_config_wifi_ssid, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }

    len = sizeof(g_config_wifi_pass);
    if (nvs_get_str(nvs, NVS_KEY_WIFI_PASS, g_config_wifi_pass, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }

    len = sizeof(g_config_api_url);
    if (nvs_get_str(nvs, NVS_KEY_API_URL, g_config_api_url, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }

    len = sizeof(g_config_api_token);
    if (nvs_get_str(nvs, NVS_KEY_API_TOKEN, g_config_api_token, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }

    nvs_close(nvs);

    g_config_is_provisioned = true;
    ESP_LOGI(TAG, "Config loaded: SSID=%s, API=%s", g_config_wifi_ssid, g_config_api_url);
    return true;
}

bool nvs_config_save(void) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
        return false;
    }

    nvs_set_str(nvs, NVS_KEY_WIFI_SSID, g_config_wifi_ssid);
    nvs_set_str(nvs, NVS_KEY_WIFI_PASS, g_config_wifi_pass);
    nvs_set_str(nvs, NVS_KEY_API_URL, g_config_api_url);
    nvs_set_str(nvs, NVS_KEY_API_TOKEN, g_config_api_token);
    nvs_set_u8(nvs, NVS_KEY_PROVISIONED, 1);

    err = nvs_commit(nvs);
    nvs_close(nvs);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to commit NVS: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Config saved to NVS");
    return true;
}

void nvs_config_erase(void) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_erase_all(nvs);
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG, "Config erased from NVS");
    }

    // Clear runtime config
    memset(g_config_wifi_ssid, 0, sizeof(g_config_wifi_ssid));
    memset(g_config_wifi_pass, 0, sizeof(g_config_wifi_pass));
    memset(g_config_api_url, 0, sizeof(g_config_api_url));
    memset(g_config_api_token, 0, sizeof(g_config_api_token));
    g_config_is_provisioned = false;
}

void nvs_config_set_wifi(const char *ssid, const char *password) {
    strncpy(g_config_wifi_ssid, ssid, sizeof(g_config_wifi_ssid) - 1);
    strncpy(g_config_wifi_pass, password, sizeof(g_config_wifi_pass) - 1);
}

void nvs_config_set_api(const char *url, const char *token) {
    strncpy(g_config_api_url, url, sizeof(g_config_api_url) - 1);
    strncpy(g_config_api_token, token, sizeof(g_config_api_token) - 1);
}
