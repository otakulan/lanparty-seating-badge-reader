/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * Log ring buffer capture and HTTP server for viewing
 */

#include "log_server.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"

#include "wifi.h"

static const char *TAG = "log_server";

// Log ring buffer
#define LOG_BUFFER_SIZE 8192
static char s_log_buffer[LOG_BUFFER_SIZE];
static size_t s_log_buffer_head = 0;
static size_t s_log_buffer_len = 0;
static portMUX_TYPE s_log_buffer_mux = portMUX_INITIALIZER_UNLOCKED;

// Original vprintf function for chaining
static vprintf_like_t s_original_vprintf = NULL;

// HTTP server handle
static httpd_handle_t s_http_server = NULL;

// ----------------------------------------------------------------------------
// Log buffer functions
// ----------------------------------------------------------------------------

static void log_buffer_append(const char *str, size_t len) {
    portENTER_CRITICAL(&s_log_buffer_mux);
    for (size_t i = 0; i < len; i++) {
        s_log_buffer[s_log_buffer_head] = str[i];
        s_log_buffer_head = (s_log_buffer_head + 1) % LOG_BUFFER_SIZE;
        if (s_log_buffer_len < LOG_BUFFER_SIZE) {
            s_log_buffer_len++;
        }
    }
    portEXIT_CRITICAL(&s_log_buffer_mux);
}

static size_t log_buffer_read(char *out, size_t max_len) {
    portENTER_CRITICAL(&s_log_buffer_mux);
    size_t len = s_log_buffer_len < max_len ? s_log_buffer_len : max_len;
    size_t start = (s_log_buffer_head + LOG_BUFFER_SIZE - s_log_buffer_len) % LOG_BUFFER_SIZE;

    for (size_t i = 0; i < len; i++) {
        out[i] = s_log_buffer[(start + i) % LOG_BUFFER_SIZE];
    }
    portEXIT_CRITICAL(&s_log_buffer_mux);
    return len;
}

static int custom_vprintf(const char *fmt, va_list args) {
    // First, call original vprintf to output to serial
    int ret = 0;
    if (s_original_vprintf) {
        va_list args_copy;
        va_copy(args_copy, args);
        ret = s_original_vprintf(fmt, args_copy);
        va_end(args_copy);
    }

    // Format and append to ring buffer
    char temp[256];
    int len = vsnprintf(temp, sizeof(temp), fmt, args);
    if (len > 0) {
        if (len >= (int)sizeof(temp)) {
            len = sizeof(temp) - 1;
        }
        log_buffer_append(temp, len);
    }

    return ret;
}

// ----------------------------------------------------------------------------
// HTTP handlers
// ----------------------------------------------------------------------------

static esp_err_t http_root_handler(httpd_req_t *req) {
    char response[1024];
    int len;

    // Get actual IP
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info = {0};
    if (netif) {
        esp_netif_get_ip_info(netif, &ip_info);
    }

    len = snprintf(response, sizeof(response),
                   "<!DOCTYPE html><html><head>"
                   "<meta charset=\"utf-8\">"
                   "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                   "<title>Badge Scanner</title>"
                   "<style>body{font-family:monospace;background:#111;color:#0f0;padding:20px;}"
                   "a{color:#0ff;}</style></head><body>"
                   "<h1>ESP32-S3 Badge Scanner</h1>"
                   "<p>WiFi: %s</p>"
                   "<p>IP: " IPSTR "</p>"
                   "<p><a href=\"/logs\">View Logs</a></p>"
                   "</body></html>",
                   wifi_is_connected() ? "Connected" : "Disconnected", IP2STR(&ip_info.ip));

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, response, len);
    return ESP_OK;
}

static esp_err_t http_logs_handler(httpd_req_t *req) {
    const char *header =
        "<!DOCTYPE html><html><head>"
        "<meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<meta http-equiv=\"refresh\" content=\"2\">"
        "<title>Badge Scanner Logs</title>"
        "<style>body{font-family:monospace;background:#111;color:#0f0;padding:20px;font-size:12px;}"
        "pre{white-space:pre-wrap;word-wrap:break-word;}"
        "a{color:#0ff;}</style></head><body>"
        "<p><a href=\"/\">Home</a> | Auto-refresh: 2s</p>"
        "<pre>";
    const char *footer = "</pre></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send_chunk(req, header, strlen(header));

    // Send log buffer
    char *log_chunk = malloc(LOG_BUFFER_SIZE + 1);
    if (log_chunk) {
        size_t len = log_buffer_read(log_chunk, LOG_BUFFER_SIZE);
        log_chunk[len] = '\0';
        httpd_resp_send_chunk(req, log_chunk, len);
        free(log_chunk);
    }

    httpd_resp_send_chunk(req, footer, strlen(footer));
    httpd_resp_send_chunk(req, NULL, 0);  // End response
    return ESP_OK;
}

// ----------------------------------------------------------------------------
// Public API
// ----------------------------------------------------------------------------

void log_server_init(void) {
    s_original_vprintf = esp_log_set_vprintf(custom_vprintf);
}

void log_server_start(void) {
    if (s_http_server != NULL) {
        return;  // Already started
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;

    ESP_LOGI(TAG, "Starting HTTP server on port %d", config.server_port);

    if (httpd_start(&s_http_server, &config) == ESP_OK) {
        httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = http_root_handler};
        httpd_register_uri_handler(s_http_server, &root);

        httpd_uri_t logs = {.uri = "/logs", .method = HTTP_GET, .handler = http_logs_handler};
        httpd_register_uri_handler(s_http_server, &logs);

        ESP_LOGI(TAG, "HTTP server started");
    } else {
        ESP_LOGE(TAG, "Failed to start HTTP server");
    }
}
