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
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "wifi_provisioning/manager.h"
#include "wifi_provisioning/scheme_ble.h"

#include "driver/gpio.h"
#include "cJSON.h"

#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/hid_usage_keyboard.h"

#include "led_strip.h"

#include "config.h"

// =============================================================================
// Logging Tags
// =============================================================================

static const char *TAG = "BADGE";
static const char *TAG_USB = "USB";
static const char *TAG_WIFI = "WIFI";
static const char *TAG_API = "API";
static const char *TAG_LED = "LED";
static const char *TAG_HTTP = "HTTP";
static const char *TAG_PROV = "PROV";

// =============================================================================
// Log Ring Buffer
// =============================================================================

#define LOG_BUFFER_SIZE 8192
static char log_buffer[LOG_BUFFER_SIZE];
static size_t log_buffer_head = 0;
static size_t log_buffer_len = 0;
static portMUX_TYPE log_buffer_mux = portMUX_INITIALIZER_UNLOCKED;

// Original vprintf function for chaining
static vprintf_like_t original_vprintf = NULL;

static void log_buffer_append(const char *str, size_t len)
{
    portENTER_CRITICAL(&log_buffer_mux);
    for (size_t i = 0; i < len; i++) {
        log_buffer[log_buffer_head] = str[i];
        log_buffer_head = (log_buffer_head + 1) % LOG_BUFFER_SIZE;
        if (log_buffer_len < LOG_BUFFER_SIZE) {
            log_buffer_len++;
        }
    }
    portEXIT_CRITICAL(&log_buffer_mux);
}

static int custom_vprintf(const char *fmt, va_list args)
{
    // First, call original vprintf to output to serial
    int ret = 0;
    if (original_vprintf) {
        va_list args_copy;
        va_copy(args_copy, args);
        ret = original_vprintf(fmt, args_copy);
        va_end(args_copy);
    }
    
    // Format and append to ring buffer
    char temp[256];
    int len = vsnprintf(temp, sizeof(temp), fmt, args);
    if (len > 0) {
        if (len >= sizeof(temp)) {
            len = sizeof(temp) - 1;
        }
        log_buffer_append(temp, len);
    }
    
    return ret;
}

static size_t log_buffer_read(char *out, size_t max_len)
{
    portENTER_CRITICAL(&log_buffer_mux);
    size_t len = log_buffer_len < max_len ? log_buffer_len : max_len;
    size_t start = (log_buffer_head + LOG_BUFFER_SIZE - log_buffer_len) % LOG_BUFFER_SIZE;
    
    for (size_t i = 0; i < len; i++) {
        out[i] = log_buffer[(start + i) % LOG_BUFFER_SIZE];
    }
    portEXIT_CRITICAL(&log_buffer_mux);
    return len;
}

// =============================================================================
// NVS Configuration Functions (forward declarations)
// =============================================================================

static bool nvs_load_config(void);
static bool nvs_save_config(void);
static void nvs_erase_config(void);
static bool nvs_is_provisioned(void);

// =============================================================================
// Data Structures
// =============================================================================

// Badge event passed through queue from USB task to main task
typedef struct {
    char uid[BADGE_MAX_LENGTH + 1];
    TickType_t timestamp;
} badge_event_t;

// API request result
typedef enum {
    API_RESULT_SUCCESS,
    API_RESULT_NOT_FOUND,
    API_RESULT_ERROR,
    API_RESULT_NETWORK_ERROR
} api_result_t;

// LED state machine states
typedef enum {
    LED_STATE_IDLE,
    LED_STATE_WIFI_DISCONNECTED,
    LED_STATE_PROCESSING,
    LED_STATE_FEEDBACK_SUCCESS,
    LED_STATE_FEEDBACK_NOT_FOUND,
    LED_STATE_FEEDBACK_ERROR
} led_state_t;

// HID Host event
typedef struct {
    hid_host_device_handle_t handle;
    hid_host_driver_event_t event;
    void *arg;
} hid_host_event_t;

// =============================================================================
// Global State
// =============================================================================

// FreeRTOS queues
static QueueHandle_t badge_queue = NULL;
static QueueHandle_t hid_event_queue = NULL;

// WiFi event group
static EventGroupHandle_t wifi_event_group = NULL;
#define WIFI_CONNECTED_BIT BIT0

// LED strip handle
static led_strip_handle_t led_strip = NULL;

// HTTP server handle
static httpd_handle_t http_server = NULL;

// Badge buffer for accumulating keystrokes
static char badge_buffer[BADGE_MAX_LENGTH + 1];
static size_t badge_buffer_idx = 0;

// =============================================================================
// NVS Configuration Storage
// =============================================================================

#define NVS_NAMESPACE "badge_config"
#define NVS_KEY_PROVISIONED "provisioned"
#define NVS_KEY_WIFI_SSID "wifi_ssid"
#define NVS_KEY_WIFI_PASS "wifi_pass"
#define NVS_KEY_API_URL "api_url"
#define NVS_KEY_API_TOKEN "api_token"

// Runtime configuration (loaded from NVS or defaults)
static char config_wifi_ssid[33] = {0};
static char config_wifi_pass[65] = {0};
static char config_api_url[129] = {0};
static char config_api_token[129] = {0};
static bool config_is_provisioned = false;

// =============================================================================
// HID Scancode to ASCII Conversion
// =============================================================================

static const uint8_t keycode_to_ascii[57][2] = {
    {0, 0},         // 0x00: Reserved
    {0, 0},         // 0x01: Rollover
    {0, 0},         // 0x02: POST Fail
    {0, 0},         // 0x03: Error Undefined
    {'a', 'A'},     // 0x04: A
    {'b', 'B'},     // 0x05: B
    {'c', 'C'},     // 0x06: C
    {'d', 'D'},     // 0x07: D
    {'e', 'E'},     // 0x08: E
    {'f', 'F'},     // 0x09: F
    {'g', 'G'},     // 0x0A: G
    {'h', 'H'},     // 0x0B: H
    {'i', 'I'},     // 0x0C: I
    {'j', 'J'},     // 0x0D: J
    {'k', 'K'},     // 0x0E: K
    {'l', 'L'},     // 0x0F: L
    {'m', 'M'},     // 0x10: M
    {'n', 'N'},     // 0x11: N
    {'o', 'O'},     // 0x12: O
    {'p', 'P'},     // 0x13: P
    {'q', 'Q'},     // 0x14: Q
    {'r', 'R'},     // 0x15: R
    {'s', 'S'},     // 0x16: S
    {'t', 'T'},     // 0x17: T
    {'u', 'U'},     // 0x18: U
    {'v', 'V'},     // 0x19: V
    {'w', 'W'},     // 0x1A: W
    {'x', 'X'},     // 0x1B: X
    {'y', 'Y'},     // 0x1C: Y
    {'z', 'Z'},     // 0x1D: Z
    {'1', '!'},     // 0x1E: 1
    {'2', '@'},     // 0x1F: 2
    {'3', '#'},     // 0x20: 3
    {'4', '$'},     // 0x21: 4
    {'5', '%'},     // 0x22: 5
    {'6', '^'},     // 0x23: 6
    {'7', '&'},     // 0x24: 7
    {'8', '*'},     // 0x25: 8
    {'9', '('},     // 0x26: 9
    {'0', ')'},     // 0x27: 0
    {'\n', '\n'},   // 0x28: Enter
    {0, 0},         // 0x29: Escape
    {'\b', '\b'},   // 0x2A: Backspace
    {'\t', '\t'},   // 0x2B: Tab
    {' ', ' '},     // 0x2C: Space
    {'-', '_'},     // 0x2D: -
    {'=', '+'},     // 0x2E: =
    {'[', '{'},     // 0x2F: [
    {']', '}'},     // 0x30: ]
    {'\\', '|'},    // 0x31: Backslash
    {'#', '~'},     // 0x32: # (Non-US)
    {';', ':'},     // 0x33: ;
    {'\'', '"'},    // 0x34: '
    {'`', '~'},     // 0x35: `
    {',', '<'},     // 0x36: ,
    {'.', '>'},     // 0x37: .
    {'/', '?'},     // 0x38: /
};

static char scancode_to_char(uint8_t scancode, bool shifted)
{
    if (scancode >= sizeof(keycode_to_ascii) / sizeof(keycode_to_ascii[0])) {
        return 0;
    }
    return keycode_to_ascii[scancode][shifted ? 1 : 0];
}

static bool is_modifier_shift(uint8_t modifier)
{
    return ((modifier & HID_LEFT_SHIFT) == HID_LEFT_SHIFT) ||
           ((modifier & HID_RIGHT_SHIFT) == HID_RIGHT_SHIFT);
}

// =============================================================================
// Badge Buffer Management
// =============================================================================

static void badge_buffer_reset(void)
{
    badge_buffer_idx = 0;
    badge_buffer[0] = '\0';
}

static void badge_buffer_append(char c)
{
    if (badge_buffer_idx < BADGE_MAX_LENGTH) {
        badge_buffer[badge_buffer_idx++] = c;
        badge_buffer[badge_buffer_idx] = '\0';
    }
}

static void badge_complete(void)
{
    if (badge_buffer_idx == 0) {
        return;  // Empty badge, ignore
    }
    
    badge_event_t event;
    strncpy(event.uid, badge_buffer, BADGE_MAX_LENGTH);
    event.uid[BADGE_MAX_LENGTH] = '\0';
    
    // Convert to uppercase (API expects uppercase)
    for (size_t i = 0; event.uid[i]; i++) {
        event.uid[i] = toupper((unsigned char)event.uid[i]);
    }
    
    event.timestamp = xTaskGetTickCount();
    
    // Send to queue (overwrite if full - latest badge wins)
    if (BADGE_QUEUE_DEPTH == 1) {
        xQueueOverwrite(badge_queue, &event);
    } else {
        xQueueSend(badge_queue, &event, 0);
    }
    
    ESP_LOGI(TAG_USB, "Badge queued: %s", event.uid);
    
    badge_buffer_reset();
}

// =============================================================================
// HID Host Keyboard Callback
// =============================================================================

static uint8_t prev_keys[HID_KEYBOARD_KEY_MAX] = {0};

static bool key_found(const uint8_t *src, uint8_t key, unsigned int length)
{
    for (unsigned int i = 0; i < length; i++) {
        if (src[i] == key) {
            return true;
        }
    }
    return false;
}

static void hid_host_keyboard_report_callback(const uint8_t *data, int length)
{
    if (length < sizeof(hid_keyboard_input_report_boot_t)) {
        return;
    }
    
    hid_keyboard_input_report_boot_t *kb_report = (hid_keyboard_input_report_boot_t *)data;
    bool shifted = is_modifier_shift(kb_report->modifier.val);
    
    // Process each key slot
    for (int i = 0; i < HID_KEYBOARD_KEY_MAX; i++) {
        uint8_t key = kb_report->key[i];
        if (key <= HID_KEY_ERROR_UNDEFINED) {
            continue;
        }
        
        // Check if this is a new key press (not in previous report)
        if (!key_found(prev_keys, key, HID_KEYBOARD_KEY_MAX)) {
            if (key == HID_KEY_ENTER) {
                badge_complete();
            } else {
                char c = scancode_to_char(key, shifted);
                if (c != 0 && c != '\n' && c != '\b' && c != '\t') {
                    badge_buffer_append(c);
                    ESP_LOGD(TAG_USB, "Key: %c (0x%02X)", c, key);
                }
            }
        }
    }
    
    memcpy(prev_keys, kb_report->key, HID_KEYBOARD_KEY_MAX);
}

// =============================================================================
// HID Host Interface Callback
// =============================================================================

static void hid_host_interface_callback(hid_host_device_handle_t hid_device_handle,
                                        const hid_host_interface_event_t event,
                                        void *arg)
{
    uint8_t data[64] = {0};
    size_t data_length = 0;
    hid_host_dev_params_t dev_params;
    
    ESP_ERROR_CHECK(hid_host_device_get_params(hid_device_handle, &dev_params));
    
    switch (event) {
    case HID_HOST_INTERFACE_EVENT_INPUT_REPORT:
        ESP_ERROR_CHECK(hid_host_device_get_raw_input_report_data(hid_device_handle,
                                                                  data, 64, &data_length));
        if (dev_params.proto == HID_PROTOCOL_KEYBOARD) {
            hid_host_keyboard_report_callback(data, data_length);
        }
        break;
        
    case HID_HOST_INTERFACE_EVENT_DISCONNECTED:
        ESP_LOGI(TAG_USB, "HID Device DISCONNECTED");
        ESP_ERROR_CHECK(hid_host_device_close(hid_device_handle));
        break;
        
    case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
        ESP_LOGW(TAG_USB, "HID Transfer error");
        break;
        
    default:
        ESP_LOGD(TAG_USB, "HID Interface event: %d", event);
        break;
    }
}

// =============================================================================
// HID Host Device Event Handler
// =============================================================================

static void hid_host_device_event_handler(hid_host_device_handle_t hid_device_handle,
                                          const hid_host_driver_event_t event,
                                          void *arg)
{
    hid_host_dev_params_t dev_params;
    ESP_ERROR_CHECK(hid_host_device_get_params(hid_device_handle, &dev_params));
    
    switch (event) {
    case HID_HOST_DRIVER_EVENT_CONNECTED:
        ESP_LOGI(TAG_USB, "HID Device CONNECTED (proto=%d)", dev_params.proto);
        
        if (dev_params.proto == HID_PROTOCOL_KEYBOARD) {
            const hid_host_device_config_t dev_config = {
                .callback = hid_host_interface_callback,
                .callback_arg = NULL
            };
            
            ESP_ERROR_CHECK(hid_host_device_open(hid_device_handle, &dev_config));
            
            if (dev_params.sub_class == HID_SUBCLASS_BOOT_INTERFACE) {
                ESP_ERROR_CHECK(hid_class_request_set_protocol(hid_device_handle, HID_REPORT_PROTOCOL_BOOT));
                ESP_ERROR_CHECK(hid_class_request_set_idle(hid_device_handle, 0, 0));
            }
            
            ESP_ERROR_CHECK(hid_host_device_start(hid_device_handle));
            ESP_LOGI(TAG_USB, "Keyboard device started");
        }
        break;
        
    default:
        break;
    }
}

// =============================================================================
// HID Host Device Callback (from ISR context)
// =============================================================================

static void hid_host_device_callback(hid_host_device_handle_t hid_device_handle,
                                     const hid_host_driver_event_t event,
                                     void *arg)
{
    hid_host_event_t evt = {
        .handle = hid_device_handle,
        .event = event,
        .arg = arg
    };
    
    if (hid_event_queue) {
        xQueueSend(hid_event_queue, &evt, 0);
    }
}

// =============================================================================
// USB Host Library Task
// =============================================================================

// Semaphore to signal USB host library is ready
static SemaphoreHandle_t usb_host_ready_sem = NULL;

static void usb_lib_task(void *arg)
{
    ESP_LOGI(TAG_USB, "USB Host library task started on core %d", xPortGetCoreID());
    
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    
    // Signal that USB host library is ready
    xSemaphoreGive(usb_host_ready_sem);
    
    while (true) {
        uint32_t event_flags;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            ESP_LOGD(TAG_USB, "No USB clients");
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            ESP_LOGD(TAG_USB, "All USB devices freed");
        }
    }
}

// =============================================================================
// HID Host Task
// =============================================================================

static void hid_host_task(void *arg)
{
    ESP_LOGI(TAG_USB, "HID Host task started on core %d", xPortGetCoreID());
    
    // Wait for USB host library to be ready
    xSemaphoreTake(usb_host_ready_sem, portMAX_DELAY);
    
    // Install HID Host driver
    const hid_host_driver_config_t hid_host_config = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = USB_HOST_TASK_CORE,
        .callback = hid_host_device_callback,
        .callback_arg = NULL
    };
    
    ESP_ERROR_CHECK(hid_host_install(&hid_host_config));
    
    hid_event_queue = xQueueCreate(10, sizeof(hid_host_event_t));
    
    ESP_LOGI(TAG_USB, "Waiting for HID device...");
    
    hid_host_event_t evt;
    while (true) {
        if (xQueueReceive(hid_event_queue, &evt, portMAX_DELAY)) {
            hid_host_device_event_handler(evt.handle, evt.event, evt.arg);
        }
    }
}

// =============================================================================
// LED Functions
// =============================================================================

static void led_set_color(uint8_t r, uint8_t g, uint8_t b)
{
    if (led_strip) {
        led_strip_set_pixel(led_strip, 0, r, g, b);
        led_strip_refresh(led_strip);
    }
}

static void led_set_color_hex(uint32_t color)
{
    uint8_t r = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8) & 0xFF;
    uint8_t b = color & 0xFF;
    // Scale by brightness
    r = (r * LED_BRIGHTNESS) / 255;
    g = (g * LED_BRIGHTNESS) / 255;
    b = (b * LED_BRIGHTNESS) / 255;
    led_set_color(r, g, b);
}

static void led_init(void)
{
    led_strip_config_t strip_config = {
        .strip_gpio_num = LED_PIN,
        .max_leds = LED_COUNT,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model = LED_MODEL_WS2812,
        .flags.invert_out = false,
    };
    
    led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,  // 10 MHz
        .mem_block_symbols = 64,
        .flags.with_dma = false,
    };
    
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
    led_set_color_hex(COLOR_OFF);
    ESP_LOGI(TAG_LED, "LED initialized");
}

static void led_update(led_state_t state, uint32_t state_started_ms, uint32_t now_ms)
{
    uint32_t elapsed = now_ms - state_started_ms;
    
    switch (state) {
    case LED_STATE_IDLE:
        led_set_color_hex(COLOR_IDLE);
        break;
        
    case LED_STATE_WIFI_DISCONNECTED:
        // Pulse purple
        if ((now_ms / 500) % 2 == 0) {
            led_set_color_hex(COLOR_WIFI_DISC);
        } else {
            led_set_color_hex(COLOR_OFF);
        }
        break;
        
    case LED_STATE_PROCESSING:
        // Blink blue
        if ((now_ms / LED_PROCESSING_BLINK_MS) % 2 == 0) {
            led_set_color_hex(COLOR_PROCESSING);
        } else {
            led_set_color_hex(COLOR_OFF);
        }
        break;
        
    case LED_STATE_FEEDBACK_SUCCESS: {
        // Flash green 2x
        uint32_t cycle = LED_FLASH_DURATION_MS + LED_FLASH_GAP_MS;
        uint32_t total = cycle * 2;
        if (elapsed < total) {
            uint32_t pos = elapsed % cycle;
            led_set_color_hex(pos < LED_FLASH_DURATION_MS ? COLOR_SUCCESS : COLOR_OFF);
        } else {
            led_set_color_hex(COLOR_OFF);
        }
        break;
    }
    
    case LED_STATE_FEEDBACK_NOT_FOUND: {
        // Flash orange 2x
        uint32_t cycle = LED_FLASH_DURATION_MS + LED_FLASH_GAP_MS;
        uint32_t total = cycle * 2;
        if (elapsed < total) {
            uint32_t pos = elapsed % cycle;
            led_set_color_hex(pos < LED_FLASH_DURATION_MS ? COLOR_NOT_FOUND : COLOR_OFF);
        } else {
            led_set_color_hex(COLOR_OFF);
        }
        break;
    }
    
    case LED_STATE_FEEDBACK_ERROR: {
        // Flash red 3x
        uint32_t cycle = LED_FLASH_DURATION_MS + LED_FLASH_GAP_MS;
        uint32_t total = cycle * 3;
        if (elapsed < total) {
            uint32_t pos = elapsed % cycle;
            led_set_color_hex(pos < LED_FLASH_DURATION_MS ? COLOR_ERROR : COLOR_OFF);
        } else {
            led_set_color_hex(COLOR_OFF);
        }
        break;
    }
    }
}

static bool led_is_feedback_state(led_state_t state)
{
    return state == LED_STATE_FEEDBACK_SUCCESS ||
           state == LED_STATE_FEEDBACK_NOT_FOUND ||
           state == LED_STATE_FEEDBACK_ERROR;
}

static led_state_t api_result_to_led_state(api_result_t result)
{
    switch (result) {
    case API_RESULT_SUCCESS:      return LED_STATE_FEEDBACK_SUCCESS;
    case API_RESULT_NOT_FOUND:    return LED_STATE_FEEDBACK_NOT_FOUND;
    default:                      return LED_STATE_FEEDBACK_ERROR;
    }
}

// =============================================================================
// NVS Configuration Functions
// =============================================================================

static bool nvs_is_provisioned(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    
    uint8_t provisioned = 0;
    esp_err_t err = nvs_get_u8(nvs, NVS_KEY_PROVISIONED, &provisioned);
    nvs_close(nvs);
    
    return (err == ESP_OK && provisioned == 1);
}

static bool nvs_load_config(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG_PROV, "No config in NVS");
        return false;
    }
    
    size_t len;
    
    len = sizeof(config_wifi_ssid);
    if (nvs_get_str(nvs, NVS_KEY_WIFI_SSID, config_wifi_ssid, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }
    
    len = sizeof(config_wifi_pass);
    if (nvs_get_str(nvs, NVS_KEY_WIFI_PASS, config_wifi_pass, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }
    
    len = sizeof(config_api_url);
    if (nvs_get_str(nvs, NVS_KEY_API_URL, config_api_url, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }
    
    len = sizeof(config_api_token);
    if (nvs_get_str(nvs, NVS_KEY_API_TOKEN, config_api_token, &len) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }
    
    nvs_close(nvs);
    
    config_is_provisioned = true;
    ESP_LOGI(TAG_PROV, "Config loaded: SSID=%s, API=%s", config_wifi_ssid, config_api_url);
    return true;
}

static bool nvs_save_config(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_PROV, "Failed to open NVS: %s", esp_err_to_name(err));
        return false;
    }
    
    nvs_set_str(nvs, NVS_KEY_WIFI_SSID, config_wifi_ssid);
    nvs_set_str(nvs, NVS_KEY_WIFI_PASS, config_wifi_pass);
    nvs_set_str(nvs, NVS_KEY_API_URL, config_api_url);
    nvs_set_str(nvs, NVS_KEY_API_TOKEN, config_api_token);
    nvs_set_u8(nvs, NVS_KEY_PROVISIONED, 1);
    
    err = nvs_commit(nvs);
    nvs_close(nvs);
    
    if (err != ESP_OK) {
        ESP_LOGE(TAG_PROV, "Failed to commit NVS: %s", esp_err_to_name(err));
        return false;
    }
    
    ESP_LOGI(TAG_PROV, "Config saved to NVS");
    return true;
}

static void nvs_erase_config(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_erase_all(nvs);
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG_PROV, "Config erased from NVS");
    }
    
    // Clear runtime config
    memset(config_wifi_ssid, 0, sizeof(config_wifi_ssid));
    memset(config_wifi_pass, 0, sizeof(config_wifi_pass));
    memset(config_api_url, 0, sizeof(config_api_url));
    memset(config_api_token, 0, sizeof(config_api_token));
    config_is_provisioned = false;
}

// =============================================================================
// Factory Reset (BOOT Button)
// =============================================================================

#define FACTORY_RESET_BUTTON_GPIO 0   // BOOT button on ESP32-S3-DevKitC
#define FACTORY_RESET_HOLD_TIME_MS 5000

static bool check_factory_reset_button(void)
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
    
    ESP_LOGW(TAG_PROV, "BOOT button pressed - hold for %d seconds to factory reset", 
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
            ESP_LOGW(TAG_PROV, "Factory reset triggered!");
            led_set_color_hex(COLOR_ERROR);  // Solid red
            
            nvs_erase_config();
            
            vTaskDelay(pdMS_TO_TICKS(1000));  // Show solid red for 1 second
            
            ESP_LOGI(TAG_PROV, "Rebooting into provisioning mode...");
            esp_restart();
        }
        
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    
    // Button released before timeout
    led_set_color_hex(COLOR_OFF);
    ESP_LOGI(TAG_PROV, "Button released - normal boot");
    return false;
}

// =============================================================================
// BLE Provisioning
// =============================================================================

// Custom service UUID: a3c87500-8ed3-4bdf-8a39-a01bebede295
// Stored in little-endian (LSB first)
static uint8_t custom_service_uuid[16] = {
    0x95, 0xe2, 0xed, 0xeb, 0x1b, 0xa0, 0x39, 0x8a,
    0xdf, 0x4b, 0xd3, 0x8e, 0x00, 0x75, 0xc8, 0xa3
};

// Custom endpoint handler for API configuration
static esp_err_t api_config_endpoint_handler(uint32_t session_id,
                                              const uint8_t *inbuf, ssize_t inlen,
                                              uint8_t **outbuf, ssize_t *outlen,
                                              void *priv_data)
{
    if (!inbuf || inlen <= 0) {
        ESP_LOGW(TAG_PROV, "api-config: empty request");
        const char *resp = "ERROR: empty request";
        *outbuf = (uint8_t *)strdup(resp);
        *outlen = strlen(resp);
        return ESP_OK;
    }
    
    ESP_LOGI(TAG_PROV, "api-config received: %.*s", (int)inlen, (char *)inbuf);
    
    // Parse JSON: {"api_url": "...", "api_token": "..."}
    cJSON *root = cJSON_ParseWithLength((const char *)inbuf, inlen);
    if (!root) {
        ESP_LOGE(TAG_PROV, "api-config: JSON parse error");
        const char *resp = "ERROR: invalid JSON";
        *outbuf = (uint8_t *)strdup(resp);
        *outlen = strlen(resp);
        return ESP_OK;
    }
    
    cJSON *api_url = cJSON_GetObjectItem(root, "api_url");
    cJSON *api_token = cJSON_GetObjectItem(root, "api_token");
    
    if (!api_url || !cJSON_IsString(api_url) || 
        !api_token || !cJSON_IsString(api_token)) {
        ESP_LOGE(TAG_PROV, "api-config: missing api_url or api_token");
        cJSON_Delete(root);
        const char *resp = "ERROR: missing api_url or api_token";
        *outbuf = (uint8_t *)strdup(resp);
        *outlen = strlen(resp);
        return ESP_OK;
    }
    
    // Store in runtime config (will be saved to NVS after WiFi connects)
    strncpy(config_api_url, api_url->valuestring, sizeof(config_api_url) - 1);
    strncpy(config_api_token, api_token->valuestring, sizeof(config_api_token) - 1);
    
    ESP_LOGI(TAG_PROV, "API config received: url=%s", config_api_url);
    
    cJSON_Delete(root);
    
    const char *resp = "OK";
    *outbuf = (uint8_t *)strdup(resp);
    *outlen = strlen(resp);
    return ESP_OK;
}

// Provisioning event handler
static void prov_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_PROV_EVENT) {
        switch (event_id) {
        case WIFI_PROV_START:
            ESP_LOGI(TAG_PROV, "Provisioning started");
            break;
            
        case WIFI_PROV_CRED_RECV: {
            wifi_sta_config_t *wifi_sta_cfg = (wifi_sta_config_t *)event_data;
            ESP_LOGI(TAG_PROV, "Received WiFi credentials - SSID: %s", 
                     (const char *)wifi_sta_cfg->ssid);
            
            // Store in runtime config
            strncpy(config_wifi_ssid, (const char *)wifi_sta_cfg->ssid, 
                    sizeof(config_wifi_ssid) - 1);
            strncpy(config_wifi_pass, (const char *)wifi_sta_cfg->password, 
                    sizeof(config_wifi_pass) - 1);
            break;
        }
        
        case WIFI_PROV_CRED_FAIL: {
            wifi_prov_sta_fail_reason_t *reason = (wifi_prov_sta_fail_reason_t *)event_data;
            ESP_LOGE(TAG_PROV, "Provisioning failed: %s",
                     (*reason == WIFI_PROV_STA_AUTH_ERROR) ? 
                     "WiFi auth error" : "WiFi AP not found");
            break;
        }
        
        case WIFI_PROV_CRED_SUCCESS:
            ESP_LOGI(TAG_PROV, "Provisioning successful!");
            
            // Save all config to NVS
            if (nvs_save_config()) {
                ESP_LOGI(TAG_PROV, "Config saved - rebooting in 2 seconds...");
                vTaskDelay(pdMS_TO_TICKS(2000));
                esp_restart();
            }
            break;
            
        case WIFI_PROV_END:
            ESP_LOGI(TAG_PROV, "Provisioning ended");
            wifi_prov_mgr_deinit();  // Free BLE memory
            break;
            
        default:
            break;
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG_PROV, "Connected with IP: " IPSTR, IP2STR(&event->ip_info.ip));
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG_PROV, "WiFi disconnected during provisioning");
        esp_wifi_connect();
    }
}

// LED update for provisioning mode (slow cyan pulse)
static void led_update_provisioning(uint32_t now_ms)
{
    // Slow pulse: 1 second on, 1 second off
    uint32_t phase = (now_ms / 1000) % 2;
    if (phase == 0) {
        led_set_color_hex(0x00FFFF);  // Cyan
    } else {
        led_set_color_hex(0x002222);  // Dim cyan
    }
}

static void start_provisioning_mode(void)
{
    ESP_LOGI(TAG_PROV, "========================================");
    ESP_LOGI(TAG_PROV, "  PROVISIONING MODE");
    ESP_LOGI(TAG_PROV, "  Connect via Bluetooth to configure");
    ESP_LOGI(TAG_PROV, "========================================");
    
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
    wifi_prov_scheme_ble_set_service_uuid(custom_service_uuid);
    
    // Create custom endpoint for API config (must be done BEFORE starting)
    wifi_prov_mgr_endpoint_create("api-config");
    
    // Generate device name with last 4 hex digits of MAC
    char device_name[32];
    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    snprintf(device_name, sizeof(device_name), "%s%02X%02X", 
             PROV_DEVICE_NAME_PREFIX, mac[4], mac[5]);
    
    ESP_LOGI(TAG_PROV, "Starting BLE provisioning as '%s'", device_name);
    
    // Start provisioning with Security 0 (no encryption, no PoP)
    ESP_ERROR_CHECK(wifi_prov_mgr_start_provisioning(
        WIFI_PROV_SECURITY_0,
        NULL,           // No PoP for Security 0
        device_name,
        NULL            // Service key (unused for BLE)
    ));
    
    // Register custom endpoint handler (must be done AFTER starting)
    wifi_prov_mgr_endpoint_register("api-config", api_config_endpoint_handler, NULL);
    
    ESP_LOGI(TAG_PROV, "Provisioning started - waiting for client...");
    
    // Run LED animation while waiting
    while (true) {
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        led_update_provisioning(now);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// =============================================================================
// WiFi Functions
// =============================================================================

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT) {
        if (event_id == WIFI_EVENT_STA_START) {
            esp_wifi_connect();
        } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
            ESP_LOGI(TAG_WIFI, "Disconnected, reconnecting...");
            esp_wifi_connect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG_WIFI, "Connected! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    wifi_event_group = xEventGroupCreate();
    
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));
    
    // Use runtime config (from NVS) or fallback to compile-time config
    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    
    const char *ssid_to_use = config_is_provisioned ? config_wifi_ssid : WIFI_SSID;
    const char *pass_to_use = config_is_provisioned ? config_wifi_pass : WIFI_PASSWORD;
    
    strncpy((char *)wifi_config.sta.ssid, ssid_to_use, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, pass_to_use, sizeof(wifi_config.sta.password) - 1);
    
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    
    ESP_LOGI(TAG_WIFI, "WiFi initialized, connecting to %s...", ssid_to_use);
}

static bool wifi_is_connected(void)
{
    return (xEventGroupGetBits(wifi_event_group) & WIFI_CONNECTED_BIT) != 0;
}

// =============================================================================
// HTTP API Functions
// =============================================================================

static api_result_t cancel_reservation(const char *badge_uid)
{
    if (!wifi_is_connected()) {
        ESP_LOGW(TAG_API, "Cannot make request - WiFi disconnected");
        return API_RESULT_NETWORK_ERROR;
    }
    
    // Use runtime config or fallback to compile-time config
    const char *api_url = config_is_provisioned ? config_api_url : API_BASE_URL;
    const char *api_token = config_is_provisioned ? config_api_token : API_BEARER_TOKEN;
    
    char url[256];
    snprintf(url, sizeof(url), "%s%s", api_url, API_CANCEL_ENDPOINT);
    
    ESP_LOGI(TAG_API, "POST %s", url);
    ESP_LOGD(TAG_API, "Badge UID: %s", badge_uid);
    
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
        ESP_LOGE(TAG_API, "Failed to initialize HTTP client");
        return API_RESULT_NETWORK_ERROR;
    }
    
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth_header);
    esp_http_client_set_post_field(client, post_data, strlen(post_data));
    
    esp_err_t err = esp_http_client_perform(client);
    api_result_t result;
    
    if (err == ESP_OK) {
        int status_code = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG_API, "Response: %d", status_code);
        
        if (status_code == 200) {
            result = API_RESULT_SUCCESS;
        } else if (status_code == 404) {
            result = API_RESULT_NOT_FOUND;
        } else {
            result = API_RESULT_ERROR;
        }
    } else {
        ESP_LOGE(TAG_API, "HTTP request failed: %s", esp_err_to_name(err));
        result = API_RESULT_NETWORK_ERROR;
    }
    
    esp_http_client_cleanup(client);
    return result;
}

// =============================================================================
// HTTP Server Handlers
// =============================================================================

// Status page handler
static esp_err_t http_root_handler(httpd_req_t *req)
{
    char response[1024];
    int len = snprintf(response, sizeof(response),
        "<!DOCTYPE html><html><head>"
        "<meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Badge Scanner</title>"
        "<style>body{font-family:monospace;background:#111;color:#0f0;padding:20px;}"
        "a{color:#0ff;}</style></head><body>"
        "<h1>ESP32-S3 Badge Scanner</h1>"
        "<p>WiFi: %s</p>"
        "<p>IP: " IPSTR "</p>"
        "<p><a href=\"/logs\">View Logs</a> | <a href=\"/test\">Test Badge Scan</a></p>"
        "</body></html>",
        wifi_is_connected() ? "Connected" : "Disconnected",
        IP2STR(&((esp_netif_ip_info_t){0}).ip));
    
    // Get actual IP
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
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
                "<p><a href=\"/logs\">View Logs</a> | <a href=\"/test\">Test Badge Scan</a></p>"
                "</body></html>",
                wifi_is_connected() ? "Connected" : "Disconnected",
                IP2STR(&ip_info.ip));
        }
    }
    
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, response, len);
    return ESP_OK;
}

// Logs page handler
static esp_err_t http_logs_handler(httpd_req_t *req)
{
    // Header with auto-refresh
    const char *header = 
        "<!DOCTYPE html><html><head>"
        "<meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<meta http-equiv=\"refresh\" content=\"2\">"
        "<title>Badge Scanner Logs</title>"
        "<style>body{font-family:monospace;background:#111;color:#0f0;padding:20px;font-size:12px;}"
        "pre{white-space:pre-wrap;word-wrap:break-word;}"
        "a{color:#0ff;}</style></head><body>"
        "<p><a href=\"/\">Home</a> | <a href=\"/test\">Test Badge</a> | Auto-refresh: 2s</p>"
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

// Test badge scan handler
static esp_err_t http_test_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG_HTTP, "Test badge scan triggered via HTTP");
    
    // Queue a test badge
    badge_event_t event;
    snprintf(event.uid, sizeof(event.uid), "TEST%04X", (unsigned int)(esp_random() & 0xFFFF));
    event.timestamp = xTaskGetTickCount();
    
    if (BADGE_QUEUE_DEPTH == 1) {
        xQueueOverwrite(badge_queue, &event);
    } else {
        xQueueSend(badge_queue, &event, 0);
    }
    
    ESP_LOGI(TAG_HTTP, "Test badge queued: %s", event.uid);
    
    // Redirect back to logs
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/logs");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static void http_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    
    ESP_LOGI(TAG_HTTP, "Starting HTTP server on port %d", config.server_port);
    
    if (httpd_start(&http_server, &config) == ESP_OK) {
        // Register handlers
        httpd_uri_t root = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = http_root_handler
        };
        httpd_register_uri_handler(http_server, &root);
        
        httpd_uri_t logs = {
            .uri = "/logs",
            .method = HTTP_GET,
            .handler = http_logs_handler
        };
        httpd_register_uri_handler(http_server, &logs);
        
        httpd_uri_t test = {
            .uri = "/test",
            .method = HTTP_GET,
            .handler = http_test_handler
        };
        httpd_register_uri_handler(http_server, &test);
        
        ESP_LOGI(TAG_HTTP, "HTTP server started");
    } else {
        ESP_LOGE(TAG_HTTP, "Failed to start HTTP server");
    }
}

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
    
    // Initialize WiFi
    wifi_init();
    
    // Wait for initial WiFi connection with timeout
    EventBits_t bits = xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
    
    if (bits & WIFI_CONNECTED_BIT) {
        led_state = LED_STATE_IDLE;
        led_state_started = xTaskGetTickCount() * portTICK_PERIOD_MS;
        
        // Start HTTP server for log viewing
        http_server_start();
    } else {
        ESP_LOGW(TAG_WIFI, "Initial connection timeout, will retry in background");
    }
    
    ESP_LOGI(TAG, "Entering main loop, waiting for badge scans...");
    
    badge_event_t event;
    while (true) {
        uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        
        // Check for badge event
        if (xQueueReceive(badge_queue, &event, pdMS_TO_TICKS(MAIN_TASK_POLL_MS)) == pdTRUE) {
            // Start processing
            led_state = LED_STATE_PROCESSING;
            led_state_started = xTaskGetTickCount() * portTICK_PERIOD_MS;
            now = led_state_started;
            led_update(led_state, led_state_started, now);
            
            ESP_LOGI(TAG, "Processing badge: %s", event.uid);
            
            // Make HTTP request
            api_result_t result = cancel_reservation(event.uid);
            
            // Transition to feedback state
            led_state = api_result_to_led_state(result);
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
    original_vprintf = esp_log_set_vprintf(custom_vprintf);
    
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "  ESP32-S3 Badge Exit Scanner v4.0");
    ESP_LOGI(TAG, "  LAN Party Seating System");
    ESP_LOGI(TAG, "  ESP-IDF Framework with BLE Prov");
    ESP_LOGI(TAG, "========================================");
    
    // Initialize NVS (required for WiFi and config storage)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    
    // Check for factory reset button (BOOT button held for 5 seconds)
    check_factory_reset_button();
    
    // Check if device is provisioned
    bool is_provisioned = nvs_is_provisioned();
    
    if (is_provisioned) {
        // Load config from NVS
        if (!nvs_load_config()) {
            ESP_LOGW(TAG, "Failed to load config - entering provisioning mode");
            is_provisioned = false;
        }
    }
    
    if (!is_provisioned) {
        // Enter provisioning mode (does not return)
        start_provisioning_mode();
        return;  // Should never reach here
    }
    
    // =========================================================================
    // Normal Operation Mode
    // =========================================================================
    
    ESP_LOGI(TAG, "Starting normal operation mode");
    ESP_LOGI(TAG, "  WiFi: %s", config_wifi_ssid);
    ESP_LOGI(TAG, "  API: %s", config_api_url);
    ESP_LOGI(TAG, "  Web logs: http://<ip>/logs");
    ESP_LOGI(TAG, "  Factory reset: Hold BOOT button for 5 seconds");
    
    // Create badge queue
    if (BADGE_QUEUE_DEPTH == 1) {
        badge_queue = xQueueCreate(1, sizeof(badge_event_t));
    } else {
        badge_queue = xQueueCreate(BADGE_QUEUE_DEPTH, sizeof(badge_event_t));
    }
    
    if (!badge_queue) {
        ESP_LOGE(TAG, "Failed to create badge queue");
        return;
    }
    
    // Create semaphore for USB host library synchronization
    usb_host_ready_sem = xSemaphoreCreateBinary();
    if (!usb_host_ready_sem) {
        ESP_LOGE(TAG, "Failed to create USB host semaphore");
        return;
    }
    
    // Create USB Host library task (Core 0)
    xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 2, NULL, USB_HOST_TASK_CORE);
    
    // Create HID Host task (Core 0)
    xTaskCreatePinnedToCore(hid_host_task, "hid_host", USB_HOST_TASK_STACK_SIZE, 
                            NULL, USB_HOST_TASK_PRIORITY, NULL, USB_HOST_TASK_CORE);
    
    // Create Main task (Core 1)
    xTaskCreatePinnedToCore(main_task, "main", MAIN_TASK_STACK_SIZE,
                            NULL, MAIN_TASK_PRIORITY, NULL, MAIN_TASK_CORE);
    
    ESP_LOGI(TAG, "All tasks created successfully");
}
