/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * USB HID badge reader driver
 */

#include "badge_reader.h"
#include "types.h"
#include "config.h"

#include <string.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "esp_err.h"

#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/hid_usage_keyboard.h"

static const char *TAG = "USB";

// =============================================================================
// Module State
// =============================================================================

static QueueHandle_t s_badge_queue = NULL;
static QueueHandle_t s_hid_event_queue = NULL;
static SemaphoreHandle_t s_usb_host_ready_sem = NULL;

// Badge buffer for accumulating keystrokes
static char s_badge_buffer[BADGE_MAX_LENGTH + 1];
static size_t s_badge_buffer_idx = 0;

// Previous key state for detecting new key presses
static uint8_t s_prev_keys[HID_KEYBOARD_KEY_MAX] = {0};

// =============================================================================
// HID Event Structure
// =============================================================================

typedef struct {
    hid_host_device_handle_t handle;
    hid_host_driver_event_t event;
    void *arg;
} hid_host_event_t;

// =============================================================================
// HID Scancode to ASCII Conversion
// =============================================================================

static const uint8_t s_keycode_to_ascii[57][2] = {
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
    if (scancode >= sizeof(s_keycode_to_ascii) / sizeof(s_keycode_to_ascii[0])) {
        return 0;
    }
    return s_keycode_to_ascii[scancode][shifted ? 1 : 0];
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
    s_badge_buffer_idx = 0;
    s_badge_buffer[0] = '\0';
}

static void badge_buffer_append(char c)
{
    if (s_badge_buffer_idx < BADGE_MAX_LENGTH) {
        s_badge_buffer[s_badge_buffer_idx++] = c;
        s_badge_buffer[s_badge_buffer_idx] = '\0';
    }
}

static void badge_complete(void)
{
    if (s_badge_buffer_idx == 0) {
        return;  // Empty badge, ignore
    }
    
    badge_event_t event;
    strncpy(event.uid, s_badge_buffer, BADGE_MAX_LENGTH);
    event.uid[BADGE_MAX_LENGTH] = '\0';
    
    // Convert to uppercase (API expects uppercase)
    for (size_t i = 0; event.uid[i]; i++) {
        event.uid[i] = toupper((unsigned char)event.uid[i]);
    }
    
    event.timestamp = xTaskGetTickCount();
    
    // Send to queue (overwrite if full - latest badge wins)
    if (BADGE_QUEUE_DEPTH == 1) {
        xQueueOverwrite(s_badge_queue, &event);
    } else {
        xQueueSend(s_badge_queue, &event, 0);
    }
    
    ESP_LOGI(TAG, "Badge queued: %s", event.uid);
    
    badge_buffer_reset();
}

// =============================================================================
// HID Host Keyboard Callback
// =============================================================================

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
    if (length < (int)sizeof(hid_keyboard_input_report_boot_t)) {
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
        if (!key_found(s_prev_keys, key, HID_KEYBOARD_KEY_MAX)) {
            if (key == HID_KEY_ENTER) {
                badge_complete();
            } else {
                char c = scancode_to_char(key, shifted);
                if (c != 0 && c != '\n' && c != '\b' && c != '\t') {
                    badge_buffer_append(c);
                    ESP_LOGD(TAG, "Key: %c (0x%02X)", c, key);
                }
            }
        }
    }
    
    memcpy(s_prev_keys, kb_report->key, HID_KEYBOARD_KEY_MAX);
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
        ESP_LOGI(TAG, "HID Device DISCONNECTED");
        ESP_ERROR_CHECK(hid_host_device_close(hid_device_handle));
        break;
        
    case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
        ESP_LOGW(TAG, "HID Transfer error");
        break;
        
    default:
        ESP_LOGD(TAG, "HID Interface event: %d", event);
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
        ESP_LOGI(TAG, "HID Device CONNECTED (proto=%d)", dev_params.proto);
        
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
            ESP_LOGI(TAG, "Keyboard device started");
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
    
    if (s_hid_event_queue) {
        xQueueSend(s_hid_event_queue, &evt, 0);
    }
}

// =============================================================================
// USB Host Library Task
// =============================================================================

static void usb_lib_task(void *arg)
{
    ESP_LOGI(TAG, "USB Host library task started on core %d", xPortGetCoreID());
    
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    
    // Signal that USB host library is ready
    xSemaphoreGive(s_usb_host_ready_sem);
    
    while (true) {
        uint32_t event_flags;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            ESP_LOGD(TAG, "No USB clients");
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            ESP_LOGD(TAG, "All USB devices freed");
        }
    }
}

// =============================================================================
// HID Host Task
// =============================================================================

static void hid_host_task(void *arg)
{
    ESP_LOGI(TAG, "HID Host task started on core %d", xPortGetCoreID());
    
    // Wait for USB host library to be ready
    xSemaphoreTake(s_usb_host_ready_sem, portMAX_DELAY);
    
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
    
    s_hid_event_queue = xQueueCreate(10, sizeof(hid_host_event_t));
    
    ESP_LOGI(TAG, "Waiting for HID device...");
    
    hid_host_event_t evt;
    while (true) {
        if (xQueueReceive(s_hid_event_queue, &evt, portMAX_DELAY)) {
            hid_host_device_event_handler(evt.handle, evt.event, evt.arg);
        }
    }
}

// =============================================================================
// Public API
// =============================================================================

QueueHandle_t badge_reader_init(void)
{
    // Create badge queue
    if (BADGE_QUEUE_DEPTH == 1) {
        s_badge_queue = xQueueCreate(1, sizeof(badge_event_t));
    } else {
        s_badge_queue = xQueueCreate(BADGE_QUEUE_DEPTH, sizeof(badge_event_t));
    }
    
    if (!s_badge_queue) {
        ESP_LOGE(TAG, "Failed to create badge queue");
        return NULL;
    }
    
    // Create semaphore for USB host library synchronization
    s_usb_host_ready_sem = xSemaphoreCreateBinary();
    if (!s_usb_host_ready_sem) {
        ESP_LOGE(TAG, "Failed to create USB host semaphore");
        vQueueDelete(s_badge_queue);
        s_badge_queue = NULL;
        return NULL;
    }
    
    // Create USB Host library task (Core 0)
    xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 2, NULL, USB_HOST_TASK_CORE);
    
    // Create HID Host task (Core 0)
    xTaskCreatePinnedToCore(hid_host_task, "hid_host", USB_HOST_TASK_STACK_SIZE,
                            NULL, USB_HOST_TASK_PRIORITY, NULL, USB_HOST_TASK_CORE);
    
    ESP_LOGI(TAG, "Badge reader initialized");
    
    return s_badge_queue;
}
