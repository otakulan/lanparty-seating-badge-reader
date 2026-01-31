/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * BLE provisioning mode
 */

#include "provisioning.h"
#include "nvs_config.h"
#include "led.h"
#include "config.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"

#include "wifi_provisioning/manager.h"
#include "wifi_provisioning/scheme_ble.h"

#include "driver/gpio.h"
#include "cJSON.h"

static const char *TAG = "PROV";

// =============================================================================
// Constants
// =============================================================================

#define FACTORY_RESET_BUTTON_GPIO 0   // BOOT button on ESP32-S3-DevKitC
#define FACTORY_RESET_HOLD_TIME_MS 5000

// Custom service UUID: a3c87500-8ed3-4bdf-8a39-a01bebede295
// Stored in little-endian (LSB first)
static uint8_t s_custom_service_uuid[16] = {
    0x95, 0xe2, 0xed, 0xeb, 0x1b, 0xa0, 0x39, 0x8a,
    0xdf, 0x4b, 0xd3, 0x8e, 0x00, 0x75, 0xc8, 0xa3
};

// =============================================================================
// Custom Endpoint Handler for API Configuration
// =============================================================================

static esp_err_t api_config_endpoint_handler(uint32_t session_id,
                                              const uint8_t *inbuf, ssize_t inlen,
                                              uint8_t **outbuf, ssize_t *outlen,
                                              void *priv_data)
{
    if (!inbuf || inlen <= 0) {
        ESP_LOGW(TAG, "api-config: empty request");
        const char *resp = "ERROR: empty request";
        *outbuf = (uint8_t *)strdup(resp);
        *outlen = strlen(resp);
        return ESP_OK;
    }
    
    ESP_LOGI(TAG, "api-config received: %.*s", (int)inlen, (char *)inbuf);
    
    // Parse JSON: {"api_url": "...", "api_token": "..."}
    cJSON *root = cJSON_ParseWithLength((const char *)inbuf, inlen);
    if (!root) {
        ESP_LOGE(TAG, "api-config: JSON parse error");
        const char *resp = "ERROR: invalid JSON";
        *outbuf = (uint8_t *)strdup(resp);
        *outlen = strlen(resp);
        return ESP_OK;
    }
    
    cJSON *api_url = cJSON_GetObjectItem(root, "api_url");
    cJSON *api_token = cJSON_GetObjectItem(root, "api_token");
    
    if (!api_url || !cJSON_IsString(api_url) || 
        !api_token || !cJSON_IsString(api_token)) {
        ESP_LOGE(TAG, "api-config: missing api_url or api_token");
        cJSON_Delete(root);
        const char *resp = "ERROR: missing api_url or api_token";
        *outbuf = (uint8_t *)strdup(resp);
        *outlen = strlen(resp);
        return ESP_OK;
    }
    
    // Store in runtime config (will be saved to NVS after WiFi connects)
    nvs_config_set_api(api_url->valuestring, api_token->valuestring);
    
    ESP_LOGI(TAG, "API config received: url=%s", api_url->valuestring);
    
    cJSON_Delete(root);
    
    const char *resp = "OK";
    *outbuf = (uint8_t *)strdup(resp);
    *outlen = strlen(resp);
    return ESP_OK;
}

// =============================================================================
// Provisioning Event Handler
// =============================================================================

static void prov_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_PROV_EVENT) {
        switch (event_id) {
        case WIFI_PROV_START:
            ESP_LOGI(TAG, "Provisioning started");
            break;
            
        case WIFI_PROV_CRED_RECV: {
            wifi_sta_config_t *wifi_sta_cfg = (wifi_sta_config_t *)event_data;
            ESP_LOGI(TAG, "Received WiFi credentials - SSID: %s", 
                     (const char *)wifi_sta_cfg->ssid);
            
            // Store in runtime config
            nvs_config_set_wifi((const char *)wifi_sta_cfg->ssid,
                               (const char *)wifi_sta_cfg->password);
            break;
        }
        
        case WIFI_PROV_CRED_FAIL: {
            wifi_prov_sta_fail_reason_t *reason = (wifi_prov_sta_fail_reason_t *)event_data;
            ESP_LOGE(TAG, "Provisioning failed: %s",
                     (*reason == WIFI_PROV_STA_AUTH_ERROR) ? 
                     "WiFi auth error" : "WiFi AP not found");
            break;
        }
        
        case WIFI_PROV_CRED_SUCCESS:
            ESP_LOGI(TAG, "Provisioning successful!");
            
            // Save all config to NVS
            if (nvs_config_save()) {
                ESP_LOGI(TAG, "Config saved - rebooting in 2 seconds...");
                vTaskDelay(pdMS_TO_TICKS(2000));
                esp_restart();
            }
            break;
            
        case WIFI_PROV_END:
            ESP_LOGI(TAG, "Provisioning ended");
            wifi_prov_mgr_deinit();  // Free BLE memory
            break;
            
        default:
            break;
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Connected with IP: " IPSTR, IP2STR(&event->ip_info.ip));
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "WiFi disconnected during provisioning");
        esp_wifi_connect();
    }
}

// =============================================================================
// Factory Reset Check
// =============================================================================

bool provisioning_check_factory_reset(void)
{
    // Configure BOOT button as input
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << FACTORY_RESET_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    
    // Check if button is pressed (active low)
    if (gpio_get_level(FACTORY_RESET_BUTTON_GPIO) != 0) {
        return false;  // Button not pressed
    }
    
    ESP_LOGW(TAG, "BOOT button pressed - hold for %d seconds to factory reset", 
             FACTORY_RESET_HOLD_TIME_MS / 1000);
    
    // Initialize LED early for feedback
    led_init();
    
    // Wait and check if still held
    uint32_t start = xTaskGetTickCount() * portTICK_PERIOD_MS;
    uint32_t held_time = 0;
    
    while (gpio_get_level(FACTORY_RESET_BUTTON_GPIO) == 0) {
        held_time = (xTaskGetTickCount() * portTICK_PERIOD_MS) - start;
        
        // Fast red blink while held
        if ((held_time / 100) % 2 == 0) {
            led_set_color_hex(COLOR_ERROR);
        } else {
            led_set_color_hex(COLOR_OFF);
        }
        
        if (held_time >= FACTORY_RESET_HOLD_TIME_MS) {
            // Factory reset triggered!
            ESP_LOGW(TAG, "Factory reset triggered!");
            led_set_color_hex(COLOR_ERROR);  // Solid red
            
            nvs_config_erase();
            
            vTaskDelay(pdMS_TO_TICKS(1000));  // Show solid red for 1 second
            
            ESP_LOGI(TAG, "Rebooting into provisioning mode...");
            esp_restart();
        }
        
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    
    // Button released before timeout
    led_set_color_hex(COLOR_OFF);
    ESP_LOGI(TAG, "Button released - normal boot");
    return false;
}

// =============================================================================
// Start Provisioning Mode
// =============================================================================

void provisioning_start(void)
{
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "  PROVISIONING MODE");
    ESP_LOGI(TAG, "  Connect via Bluetooth to configure");
    ESP_LOGI(TAG, "========================================");
    
    // Initialize LED
    led_init();
    
    // Initialize networking stack
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    
    // Register provisioning event handlers
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, 
                                                &prov_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, 
                                                &prov_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, 
                                                &prov_event_handler, NULL));
    
    // Initialize provisioning manager
    wifi_prov_mgr_config_t prov_config = {
        .scheme = wifi_prov_scheme_ble,
        .scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
    };
    ESP_ERROR_CHECK(wifi_prov_mgr_init(prov_config));
    
    // Set custom service UUID
    wifi_prov_scheme_ble_set_service_uuid(s_custom_service_uuid);
    
    // Create custom endpoint for API config (must be done BEFORE starting)
    wifi_prov_mgr_endpoint_create("api-config");
    
    // Generate device name with last 4 hex digits of MAC
    char device_name[32];
    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    snprintf(device_name, sizeof(device_name), "%s%02X%02X", 
             PROV_DEVICE_NAME_PREFIX, mac[4], mac[5]);
    
    ESP_LOGI(TAG, "Starting BLE provisioning as '%s'", device_name);
    
    // Start provisioning with Security 0 (no encryption, no PoP)
    ESP_ERROR_CHECK(wifi_prov_mgr_start_provisioning(
        WIFI_PROV_SECURITY_0,
        NULL,           // No PoP for Security 0
        device_name,
        NULL            // Service key (unused for BLE)
    ));
    
    // Register custom endpoint handler (must be done AFTER starting)
    wifi_prov_mgr_endpoint_register("api-config", api_config_endpoint_handler, NULL);
    
    ESP_LOGI(TAG, "Provisioning started - waiting for client...");
    
    // Run LED animation while waiting (this never returns)
    while (true) {
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        led_update_provisioning(now);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
