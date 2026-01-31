/**
 * ESP32-S3 Badge Exit Scanner
 * 
 * LAN Party Seating System
 * 
 * Hardware: ESP32-S3-DevKitC-1-N16R8
 * - UART port: USB power brick (power + serial debug)
 * - USB port: USB HID badge reader (USB Host mode)
 * 
 * Architecture:
 * - USB Host Task (Core 0): Handles USB HID input via usb_host_hid component
 * - Main Task (Core 1): WiFi, HTTP requests, LED feedback
 * - Communication via FreeRTOS queue
 * 
 * When a badge is scanned at the exit, this device sends an API request
 * to cancel the reservation associated with that badge.
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "config.h"
#include "types.h"
#include "led.h"
#include "wifi.h"
#include "api.h"
#include "nvs_config.h"
#include "log_server.h"
#include "badge_reader.h"
#include "provisioning.h"

static const char *TAG = "BADGE";

// Badge queue handle
static QueueHandle_t s_badge_queue = NULL;

// =============================================================================
// Main Task
// =============================================================================

static void main_task(void *arg)
{
    ESP_LOGI(TAG, "Main task started on core %d", xPortGetCoreID());
    
    // Initialize LED
    led_init();
    
    led_state_t led_state = LED_STATE_WIFI_DISCONNECTED;
    uint32_t led_state_started = xTaskGetTickCount() * portTICK_PERIOD_MS;
    
    // Use runtime config or fallback to compile-time config
    const char *ssid = g_config_is_provisioned ? g_config_wifi_ssid : WIFI_SSID;
    const char *pass = g_config_is_provisioned ? g_config_wifi_pass : WIFI_PASSWORD;
    
    // Initialize WiFi
    wifi_init(ssid, pass);
    
    // Wait for initial WiFi connection with timeout
    EventBits_t bits = xEventGroupWaitBits(wifi_get_event_group(), WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
    
    if (bits & WIFI_CONNECTED_BIT) {
        led_state = LED_STATE_IDLE;
        led_state_started = xTaskGetTickCount() * portTICK_PERIOD_MS;
        
        // Start HTTP server for log viewing
        log_server_start();
    } else {
        ESP_LOGW(TAG, "Initial connection timeout, will retry in background");
    }
    
    ESP_LOGI(TAG, "Entering main loop, waiting for badge scans...");
    
    // Use runtime config or fallback to compile-time config for API
    const char *api_url = g_config_is_provisioned ? g_config_api_url : API_BASE_URL;
    const char *api_token = g_config_is_provisioned ? g_config_api_token : API_BEARER_TOKEN;
    
    badge_event_t event;
    while (true) {
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        
        // Check for badge event
        if (xQueueReceive(s_badge_queue, &event, pdMS_TO_TICKS(MAIN_TASK_POLL_MS)) == pdTRUE) {
            // Start processing
            led_state = LED_STATE_PROCESSING;
            led_state_started = xTaskGetTickCount() * portTICK_PERIOD_MS;
            now = led_state_started;
            led_update(led_state, led_state_started, now);
            
            ESP_LOGI(TAG, "Processing badge: %s", event.uid);
            
            // Make HTTP request
            api_result_t result = api_cancel_reservation(event.uid, api_url, api_token);
            
            // Transition to feedback state
            led_state = led_state_from_api_result(result);
            led_state_started = xTaskGetTickCount() * portTICK_PERIOD_MS;
            
            const char *result_str[] = {"SUCCESS", "NOT_FOUND", "ERROR", "NETWORK_ERROR"};
            ESP_LOGI(TAG, "Result: %s", result_str[result]);
        }
        
        // LED state transitions
        now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        
        if (led_is_feedback_state(led_state)) {
            if (now - led_state_started >= FEEDBACK_DURATION_MS) {
                led_state = wifi_is_connected() ? LED_STATE_IDLE : LED_STATE_WIFI_DISCONNECTED;
                led_state_started = now;
            }
        } else if (led_state == LED_STATE_IDLE && !wifi_is_connected()) {
            led_state = LED_STATE_WIFI_DISCONNECTED;
            led_state_started = now;
        } else if (led_state == LED_STATE_WIFI_DISCONNECTED && wifi_is_connected()) {
            led_state = LED_STATE_IDLE;
            led_state_started = now;
        }
        
        // Update LED
        led_update(led_state, led_state_started, now);
    }
}

// =============================================================================
// Application Entry Point
// =============================================================================

void app_main(void)
{
    // Set up custom log handler to capture logs for web interface
    log_server_init();
    
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "  ESP32-S3 Badge Exit Scanner v5.0");
    ESP_LOGI(TAG, "  LAN Party Seating System");
    ESP_LOGI(TAG, "  Modular ESP-IDF Framework");
    ESP_LOGI(TAG, "========================================");
    
    // Initialize NVS (required for WiFi and config storage)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    
    // Check for factory reset button (BOOT button held for 5 seconds)
    provisioning_check_factory_reset();
    
    // Check if device is provisioned
    bool is_provisioned = nvs_config_is_provisioned();
    
    if (is_provisioned) {
        // Load config from NVS
        if (!nvs_config_load()) {
            ESP_LOGW(TAG, "Failed to load config - entering provisioning mode");
            is_provisioned = false;
        }
    }
    
    if (!is_provisioned) {
        // Enter provisioning mode (does not return)
        provisioning_start();
        return;  // Should never reach here
    }
    
    // =========================================================================
    // Normal Operation Mode
    // =========================================================================
    
    ESP_LOGI(TAG, "Starting normal operation mode");
    ESP_LOGI(TAG, "  WiFi: %s", g_config_wifi_ssid);
    ESP_LOGI(TAG, "  API: %s", g_config_api_url);
    ESP_LOGI(TAG, "  Web logs: http://<ip>/logs");
    ESP_LOGI(TAG, "  Factory reset: Hold BOOT button for 5 seconds");
    
    // Initialize badge reader (creates USB tasks and returns queue)
    s_badge_queue = badge_reader_init();
    if (!s_badge_queue) {
        ESP_LOGE(TAG, "Failed to initialize badge reader");
        return;
    }
    
    // Create Main task (Core 1)
    xTaskCreatePinnedToCore(main_task, "main", MAIN_TASK_STACK_SIZE,
                            NULL, MAIN_TASK_PRIORITY, NULL, MAIN_TASK_CORE);
    
    ESP_LOGI(TAG, "All tasks created successfully");
}
