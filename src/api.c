/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * HTTP API client for reservation cancellation
 */

#include "api.h"
#include "wifi.h"
#include "config.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "api";

api_result_t api_cancel_reservation(const char *badge_uid,
                                    const char *api_url,
                                    const char *api_token)
{
    if (!wifi_is_connected()) {
        ESP_LOGW(TAG, "Cannot make request - WiFi disconnected");
        return API_RESULT_NETWORK_ERROR;
    }

    char url[256];
    snprintf(url, sizeof(url), "%s%s", api_url, API_CANCEL_ENDPOINT);

    ESP_LOGI(TAG, "POST %s", url);
    ESP_LOGD(TAG, "Badge UID: %s", badge_uid);

    // Build JSON body
    char post_data[128];
    snprintf(post_data, sizeof(post_data), "{\"badge_uid\":\"%s\"}", badge_uid);

    char auth_header[256];
    snprintf(auth_header, sizeof(auth_header), "Bearer %s", api_token);

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .method = HTTP_METHOD_POST,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "Failed to initialize HTTP client");
        return API_RESULT_NETWORK_ERROR;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth_header);
    esp_http_client_set_post_field(client, post_data, strlen(post_data));

    esp_err_t err = esp_http_client_perform(client);
    api_result_t result;

    if (err == ESP_OK) {
        int status_code = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "Response: %d", status_code);

        if (status_code == 200) {
            result = API_RESULT_SUCCESS;
        } else if (status_code == 404) {
            result = API_RESULT_NOT_FOUND;
        } else {
            result = API_RESULT_ERROR;
        }
    } else {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
        result = API_RESULT_NETWORK_ERROR;
    }

    esp_http_client_cleanup(client);
    return result;
}
