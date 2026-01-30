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
 * - USB Host Task (Core 0): Handles USB HID input, accumulates badge characters
 * - Main Task (Core 1): WiFi, HTTP requests, LED feedback
 * - Communication via FreeRTOS queue
 * 
 * When a badge is scanned at the exit, this device sends an API request
 * to cancel the reservation associated with that badge.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Adafruit_NeoPixel.h>
#include <atomic>

// FreeRTOS (included with ESP32 Arduino)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

// ESP-IDF USB Host includes
#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/hid_usage_keyboard.h"

#include "config.h"

// =============================================================================
// Data Structures
// =============================================================================

// Badge event passed through queue from USB task to main task
struct BadgeEvent {
    char uid[BADGE_MAX_LENGTH + 1];
    TickType_t timestamp;
};

// API request result
enum class ApiResult {
    SUCCESS,
    NOT_FOUND,
    ERROR,
    NETWORK_ERROR
};

// LED state machine states
enum class LedState {
    IDLE,
    WIFI_DISCONNECTED,
    PROCESSING,
    FEEDBACK_SUCCESS,
    FEEDBACK_NOT_FOUND,
    FEEDBACK_ERROR
};

// =============================================================================
// Global State (carefully synchronized)
// =============================================================================

// FreeRTOS queue for badge events
QueueHandle_t badgeQueue = NULL;

// WiFi connection state (atomic for thread-safe access)
std::atomic<bool> wifiConnected{false};

// NeoPixel LED (only accessed from main task)
Adafruit_NeoPixel led(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

// USB Host state
static hid_host_device_handle_t hidDeviceHandle = NULL;

// =============================================================================
// Serial Logging (thread-safe via Serial's internal mutex)
// =============================================================================

void logInfo(const char* tag, const char* message) {
    Serial.printf("[%s] %s\n", tag, message);
}

void logInfo(const char* tag, const String& message) {
    Serial.printf("[%s] %s\n", tag, message.c_str());
}

void logDebug(const char* tag, const char* message) {
#if DEBUG_VERBOSE
    Serial.printf("[%s] %s\n", tag, message);
#endif
}

void logDebug(const char* tag, const String& message) {
#if DEBUG_VERBOSE
    Serial.printf("[%s] %s\n", tag, message.c_str());
#endif
}

// =============================================================================
// LED Functions (called from main task only)
// =============================================================================

void setLedColor(uint32_t color) {
    led.setPixelColor(0, color);
    led.show();
}

// Non-blocking blink based on elapsed time
void blinkLed(uint32_t color, unsigned long now, unsigned long intervalMs) {
    bool on = (now / intervalMs) % 2 == 0;
    setLedColor(on ? color : COLOR_OFF);
}

// Non-blocking pulse (fade in/out effect approximation)
void pulseLed(uint32_t color, unsigned long now, unsigned long periodMs) {
    // Simple on/off pulse for now (true fade would need more computation)
    unsigned long phase = now % periodMs;
    bool on = phase < (periodMs / 2);
    setLedColor(on ? color : COLOR_OFF);
}

// Non-blocking flash pattern based on elapsed time since state started
void flashLed(uint32_t color, unsigned long elapsedMs, int flashCount) {
    unsigned long cycleTime = LED_FLASH_DURATION_MS + LED_FLASH_GAP_MS;
    unsigned long totalTime = cycleTime * flashCount;
    
    if (elapsedMs >= totalTime) {
        setLedColor(COLOR_OFF);
        return;
    }
    
    unsigned long posInCycle = elapsedMs % cycleTime;
    bool on = posInCycle < LED_FLASH_DURATION_MS;
    setLedColor(on ? color : COLOR_OFF);
}

// =============================================================================
// LED State Machine (called from main task only)
// =============================================================================

bool isFeedbackState(LedState state) {
    return state == LedState::FEEDBACK_SUCCESS ||
           state == LedState::FEEDBACK_NOT_FOUND ||
           state == LedState::FEEDBACK_ERROR;
}

LedState apiResultToLedState(ApiResult result) {
    switch (result) {
        case ApiResult::SUCCESS:      return LedState::FEEDBACK_SUCCESS;
        case ApiResult::NOT_FOUND:    return LedState::FEEDBACK_NOT_FOUND;
        default:                      return LedState::FEEDBACK_ERROR;
    }
}

const char* ledStateToString(LedState state) {
    switch (state) {
        case LedState::IDLE:              return "IDLE";
        case LedState::WIFI_DISCONNECTED: return "WIFI_DISCONNECTED";
        case LedState::PROCESSING:        return "PROCESSING";
        case LedState::FEEDBACK_SUCCESS:  return "FEEDBACK_SUCCESS";
        case LedState::FEEDBACK_NOT_FOUND: return "FEEDBACK_NOT_FOUND";
        case LedState::FEEDBACK_ERROR:    return "FEEDBACK_ERROR";
        default:                          return "UNKNOWN";
    }
}

const char* apiResultToString(ApiResult result) {
    switch (result) {
        case ApiResult::SUCCESS:       return "SUCCESS";
        case ApiResult::NOT_FOUND:     return "NOT_FOUND";
        case ApiResult::ERROR:         return "ERROR";
        case ApiResult::NETWORK_ERROR: return "NETWORK_ERROR";
        default:                       return "UNKNOWN";
    }
}

void updateLed(LedState state, unsigned long stateStartedAt, unsigned long now) {
    unsigned long elapsed = now - stateStartedAt;
    
    switch (state) {
        case LedState::IDLE:
            setLedColor(COLOR_IDLE);
            break;
            
        case LedState::WIFI_DISCONNECTED:
            pulseLed(COLOR_WIFI_DISC, now, 1000);
            break;
            
        case LedState::PROCESSING:
            blinkLed(COLOR_PROCESSING, now, LED_PROCESSING_BLINK_MS);
            break;
            
        case LedState::FEEDBACK_SUCCESS:
            flashLed(COLOR_SUCCESS, elapsed, 2);
            break;
            
        case LedState::FEEDBACK_NOT_FOUND:
            flashLed(COLOR_NOT_FOUND, elapsed, 2);
            break;
            
        case LedState::FEEDBACK_ERROR:
            flashLed(COLOR_ERROR, elapsed, 3);
            break;
    }
}

// =============================================================================
// WiFi Management (called from main task)
// =============================================================================

static unsigned long lastWifiAttempt = 0;
static unsigned long wifiRetryDelay = WIFI_INITIAL_RETRY_DELAY_MS;

void onWifiEvent(WiFiEvent_t event) {
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
            wifiConnected.store(true);
            wifiRetryDelay = WIFI_INITIAL_RETRY_DELAY_MS;
            logInfo("WIFI", "Connected! IP: " + WiFi.localIP().toString());
            break;
            
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            wifiConnected.store(false);
            logInfo("WIFI", "Disconnected");
            break;
            
        default:
            break;
    }
}

void connectWifi() {
    logInfo("WIFI", "Connecting to " WIFI_SSID "...");
    
    WiFi.mode(WIFI_STA);
    WiFi.onEvent(onWifiEvent);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    
    // Wait for initial connection with timeout
    unsigned long startTime = millis();
    while (!wifiConnected.load() && (millis() - startTime) < WIFI_CONNECT_TIMEOUT_MS) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    
    if (!wifiConnected.load()) {
        logInfo("WIFI", "Initial connection timeout, will retry in background");
    }
}

void maintainWifi() {
    if (wifiConnected.load()) {
        return;
    }
    
    unsigned long now = millis();
    if (now - lastWifiAttempt < wifiRetryDelay) {
        return;
    }
    
    lastWifiAttempt = now;
    logDebug("WIFI", "Attempting reconnection...");
    WiFi.reconnect();
    
    // Exponential backoff
    wifiRetryDelay = min(wifiRetryDelay * 2, (unsigned long)WIFI_MAX_RETRY_DELAY_MS);
}

// =============================================================================
// API Client (called from main task)
// =============================================================================

ApiResult cancelReservation(const String& badgeUid) {
    if (!wifiConnected.load()) {
        logInfo("API", "Cannot make request - WiFi disconnected");
        return ApiResult::NETWORK_ERROR;
    }
    
    HTTPClient http;
    String url = String(API_BASE_URL) + API_CANCEL_ENDPOINT;
    
    logInfo("API", "POST " + url);
    logDebug("API", "Badge UID: " + badgeUid);
    
    http.begin(url);
    http.setTimeout(HTTP_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", "Bearer " API_BEARER_TOKEN);
    
    // Build JSON request body
    JsonDocument doc;
    doc["badge_uid"] = badgeUid;
    
    String requestBody;
    serializeJson(doc, requestBody);
    logDebug("API", "Request body: " + requestBody);
    
    int httpCode = http.POST(requestBody);
    
    if (httpCode < 0) {
        logInfo("API", "Request failed: " + http.errorToString(httpCode));
        http.end();
        return ApiResult::NETWORK_ERROR;
    }
    
    String response = http.getString();
    logInfo("API", "Response: " + String(httpCode) + " - " + response);
    
    http.end();
    
    if (httpCode == 200) {
        return ApiResult::SUCCESS;
    }
    
    if (httpCode == 404) {
        return ApiResult::NOT_FOUND;
    }
    
    return ApiResult::ERROR;
}

// =============================================================================
// HID Keyboard Scancode to ASCII Conversion
// =============================================================================

const uint8_t hidToAscii[57][2] = {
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

char scancodeToChar(uint8_t scancode, bool shifted) {
    if (scancode >= sizeof(hidToAscii) / sizeof(hidToAscii[0])) {
        return 0;
    }
    return hidToAscii[scancode][shifted ? 1 : 0];
}

// =============================================================================
// USB Host Task - Badge Buffer (local to USB task, no synchronization needed)
// =============================================================================

static char usbBadgeBuffer[BADGE_MAX_LENGTH + 1];
static size_t usbBadgeIndex = 0;
static uint8_t usbPrevKeys[6] = {0};

void usbBadgeBufferReset() {
    usbBadgeIndex = 0;
    usbBadgeBuffer[0] = '\0';
}

void usbBadgeBufferAppend(char c) {
    if (usbBadgeIndex < BADGE_MAX_LENGTH) {
        usbBadgeBuffer[usbBadgeIndex++] = c;
        usbBadgeBuffer[usbBadgeIndex] = '\0';
    }
}

void usbBadgeComplete() {
    if (usbBadgeIndex == 0) {
        return;  // Empty badge, ignore
    }
    
    // Create badge event
    BadgeEvent event;
    strncpy(event.uid, usbBadgeBuffer, BADGE_MAX_LENGTH);
    event.uid[BADGE_MAX_LENGTH] = '\0';
    
    // Convert to uppercase (API expects uppercase)
    for (size_t i = 0; event.uid[i]; i++) {
        event.uid[i] = toupper(event.uid[i]);
    }
    
    event.timestamp = xTaskGetTickCount();
    
    // Send to queue (overwrite if full - latest badge wins)
    if (BADGE_QUEUE_DEPTH == 1) {
        xQueueOverwrite(badgeQueue, &event);
    } else {
        // For queue depth > 1, try to send, drop if full
        xQueueSend(badgeQueue, &event, 0);
    }
    
    logInfo("USB", "Badge queued: " + String(event.uid));
    
    // Reset buffer for next badge
    usbBadgeBufferReset();
}

void processHidKeyboardReport(const uint8_t* data, size_t length) {
    if (length < 8) return;
    
    uint8_t modifiers = data[0];
    bool shifted = (modifiers & 0x22) != 0;  // Left or Right Shift
    
    // Process each key slot (bytes 2-7)
    for (int i = 2; i < 8; i++) {
        uint8_t key = data[i];
        if (key == 0) continue;
        
        // Check if this is a new key press (not in previous report)
        bool isNewKey = true;
        for (int j = 0; j < 6; j++) {
            if (usbPrevKeys[j] == key) {
                isNewKey = false;
                break;
            }
        }
        
        if (isNewKey) {
            if (key == 0x28) {  // Enter key
                usbBadgeComplete();
            } else {
                char c = scancodeToChar(key, shifted);
                if (c != 0 && c != '\n' && c != '\b' && c != '\t') {
                    usbBadgeBufferAppend(c);
                    logDebug("USB", "Key: " + String(c));
                }
            }
        }
    }
    
    // Save current keys for next comparison
    memcpy(usbPrevKeys, &data[2], 6);
}

// =============================================================================
// USB Host HID Callbacks
// =============================================================================

void hidHostInterfaceCallback(hid_host_device_handle_t hid_device_handle,
                               const hid_host_interface_event_t event,
                               void *arg) {
    switch (event) {
        case HID_HOST_INTERFACE_EVENT_INPUT_REPORT: {
            uint8_t report[64];
            size_t report_length = sizeof(report);
            
            if (hid_host_device_get_raw_input_report_data(hid_device_handle, 
                                                          report, 
                                                          report_length,
                                                          &report_length) == ESP_OK) {
                processHidKeyboardReport(report, report_length);
            }
            break;
        }
        
        case HID_HOST_INTERFACE_EVENT_DISCONNECTED:
            logInfo("USB", "HID device disconnected");
            if (hidDeviceHandle) {
                hid_host_device_close(hidDeviceHandle);
                hidDeviceHandle = NULL;
            }
            break;
            
        case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
            logDebug("USB", "Transfer error");
            break;
            
        default:
            break;
    }
}

void hidHostDeviceCallback(hid_host_device_handle_t hid_device_handle,
                            const hid_host_driver_event_t event,
                            void *arg) {
    hid_host_dev_params_t dev_params;
    ESP_ERROR_CHECK_WITHOUT_ABORT(hid_host_device_get_params(hid_device_handle, &dev_params));
    
    switch (event) {
        case HID_HOST_DRIVER_EVENT_CONNECTED:
            logInfo("USB", "HID device connected");
            
            if (dev_params.proto == HID_PROTOCOL_KEYBOARD) {
                const hid_host_device_config_t dev_config = {
                    .callback = hidHostInterfaceCallback,
                    .callback_arg = NULL
                };
                
                if (hid_host_device_open(hid_device_handle, &dev_config) == ESP_OK) {
                    hidDeviceHandle = hid_device_handle;
                    
                    // Set boot protocol for keyboard
                    hid_class_request_set_protocol(hid_device_handle, HID_REPORT_PROTOCOL_BOOT);
                    hid_class_request_set_idle(hid_device_handle, 0, 0);
                    
                    if (hid_host_device_start(hid_device_handle) == ESP_OK) {
                        logInfo("USB", "Keyboard device started");
                    }
                }
            }
            break;
            
        default:
            break;
    }
}

// =============================================================================
// USB Host Task
// =============================================================================

void usbHostTask(void *arg) {
    logInfo("USB_TASK", "Starting USB Host task on core " + String(xPortGetCoreID()));
    
    // Initialize badge buffer
    usbBadgeBufferReset();
    
    // Install USB Host library
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    
    esp_err_t err = usb_host_install(&host_config);
    if (err != ESP_OK) {
        logInfo("USB_TASK", "Failed to install USB Host: " + String(esp_err_to_name(err)));
        vTaskDelete(NULL);
        return;
    }
    
    // Install HID Host driver
    const hid_host_driver_config_t hid_host_config = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = USB_HOST_TASK_CORE,
        .callback = hidHostDeviceCallback,
        .callback_arg = NULL
    };
    
    err = hid_host_install(&hid_host_config);
    if (err != ESP_OK) {
        logInfo("USB_TASK", "Failed to install HID Host: " + String(esp_err_to_name(err)));
        usb_host_uninstall();
        vTaskDelete(NULL);
        return;
    }
    
    logInfo("USB_TASK", "USB Host initialized, waiting for HID device...");
    
    // Main USB event loop
    while (true) {
        uint32_t event_flags;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            logDebug("USB_TASK", "No USB clients");
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            logDebug("USB_TASK", "All USB devices freed");
        }
    }
}

// =============================================================================
// Main Task
// =============================================================================

void mainTask(void *arg) {
    logInfo("MAIN_TASK", "Starting main task on core " + String(xPortGetCoreID()));
    
    // Initialize LED
    led.begin();
    led.setBrightness(LED_BRIGHTNESS);
    setLedColor(COLOR_WIFI_DISC);
    
    // LED state machine
    LedState ledState = LedState::WIFI_DISCONNECTED;
    unsigned long ledStateStarted = millis();
    
    // Connect to WiFi
    connectWifi();
    
    // Update LED based on WiFi status
    if (wifiConnected.load()) {
        ledState = LedState::IDLE;
        ledStateStarted = millis();
    }
    
    logInfo("MAIN_TASK", "Entering main loop, waiting for badge scans...");
    
    // Main event loop
    while (true) {
        unsigned long now = millis();
        
        // 1. WiFi maintenance (non-blocking)
        maintainWifi();
        
        // 2. Check for badge event (with short timeout for LED responsiveness)
        BadgeEvent event;
        bool hasBadge = (xQueueReceive(badgeQueue, &event, 
                                        pdMS_TO_TICKS(MAIN_TASK_POLL_MS)) == pdTRUE);
        
        if (hasBadge) {
            // Immediately start processing (interrupts any feedback state)
            ledState = LedState::PROCESSING;
            ledStateStarted = millis();
            now = ledStateStarted;  // Update now for accurate LED timing
            updateLed(ledState, ledStateStarted, now);
            
            logInfo("MAIN_TASK", "Processing badge: " + String(event.uid));
            
            // Make HTTP request (blocking, but we're on dedicated core)
            ApiResult result = cancelReservation(String(event.uid));
            
            // Transition to feedback state
            ledState = apiResultToLedState(result);
            ledStateStarted = millis();
            logInfo("MAIN_TASK", "Result: " + String(apiResultToString(result)));
        }
        
        // 3. LED state transitions (time-based)
        now = millis();  // Refresh timestamp
        
        if (isFeedbackState(ledState)) {
            // Check if feedback duration has elapsed
            if (now - ledStateStarted >= FEEDBACK_DURATION_MS) {
                ledState = wifiConnected.load() ? LedState::IDLE 
                                                 : LedState::WIFI_DISCONNECTED;
                ledStateStarted = now;
                logDebug("MAIN_TASK", "LED state -> " + String(ledStateToString(ledState)));
            }
        } else if (ledState == LedState::IDLE && !wifiConnected.load()) {
            // WiFi lost while idle
            ledState = LedState::WIFI_DISCONNECTED;
            ledStateStarted = now;
            logDebug("MAIN_TASK", "LED state -> WIFI_DISCONNECTED");
        } else if (ledState == LedState::WIFI_DISCONNECTED && wifiConnected.load()) {
            // WiFi reconnected
            ledState = LedState::IDLE;
            ledStateStarted = now;
            logDebug("MAIN_TASK", "LED state -> IDLE");
        }
        
        // 4. Update LED (handles animations based on state + elapsed time)
        updateLed(ledState, ledStateStarted, now);
    }
}

// =============================================================================
// Debug: Serial Input Simulation (for testing without USB HID)
// =============================================================================

#if DEBUG_SERIAL_INPUT
void serialInputTask(void *arg) {
    static char serialBuffer[BADGE_MAX_LENGTH + 1];
    static size_t serialIndex = 0;
    
    logInfo("SERIAL_TASK", "Serial input simulation enabled");
    
    while (true) {
        while (Serial.available()) {
            char c = Serial.read();
            
            if (c == '\n' || c == '\r') {
                if (serialIndex > 0) {
                    // Create badge event
                    BadgeEvent event;
                    strncpy(event.uid, serialBuffer, BADGE_MAX_LENGTH);
                    event.uid[serialIndex] = '\0';
                    
                    // Convert to uppercase
                    for (size_t i = 0; event.uid[i]; i++) {
                        event.uid[i] = toupper(event.uid[i]);
                    }
                    
                    event.timestamp = xTaskGetTickCount();
                    
                    if (BADGE_QUEUE_DEPTH == 1) {
                        xQueueOverwrite(badgeQueue, &event);
                    } else {
                        xQueueSend(badgeQueue, &event, 0);
                    }
                    
                    logInfo("SERIAL", "Badge queued: " + String(event.uid));
                    
                    serialIndex = 0;
                    serialBuffer[0] = '\0';
                }
            } else if (c >= 32 && c <= 126 && serialIndex < BADGE_MAX_LENGTH) {
                serialBuffer[serialIndex++] = c;
                serialBuffer[serialIndex] = '\0';
            }
        }
        
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
#endif

// =============================================================================
// Arduino Entry Points
// =============================================================================

void setup() {
    // Initialize serial
    Serial.begin(115200);
    vTaskDelay(pdMS_TO_TICKS(1000));  // Wait for serial to stabilize
    
    Serial.println();
    Serial.println("========================================");
    Serial.println("  ESP32-S3 Badge Exit Scanner v2.0");
    Serial.println("  LAN Party Seating System");
    Serial.println("  FreeRTOS Multi-Task Architecture");
    Serial.println("========================================");
    Serial.println();
    
    logInfo("BOOT", "Initializing...");
    logInfo("BOOT", "Queue depth: " + String(BADGE_QUEUE_DEPTH));
    
    // Create badge queue
    if (BADGE_QUEUE_DEPTH == 1) {
        // For depth 1, use a queue that supports overwrite
        badgeQueue = xQueueCreate(1, sizeof(BadgeEvent));
    } else {
        badgeQueue = xQueueCreate(BADGE_QUEUE_DEPTH, sizeof(BadgeEvent));
    }
    
    if (badgeQueue == NULL) {
        logInfo("BOOT", "FATAL: Failed to create badge queue");
        while (true) { vTaskDelay(1000); }
    }
    
    // Create main task (handles WiFi, HTTP, LED)
    BaseType_t result = xTaskCreatePinnedToCore(
        mainTask,
        "main_task",
        MAIN_TASK_STACK_SIZE,
        NULL,
        MAIN_TASK_PRIORITY,
        NULL,
        MAIN_TASK_CORE
    );
    
    if (result != pdPASS) {
        logInfo("BOOT", "FATAL: Failed to create main task");
        while (true) { vTaskDelay(1000); }
    }
    
#if DEBUG_SERIAL_INPUT
    // Create serial input task for testing
    xTaskCreatePinnedToCore(
        serialInputTask,
        "serial_input",
        4096,
        NULL,
        1,
        NULL,
        1
    );
    logInfo("BOOT", "Serial input simulation enabled - type badge UIDs and press Enter");
#else
    // Create USB Host task (handles HID input)
    result = xTaskCreatePinnedToCore(
        usbHostTask,
        "usb_host",
        USB_HOST_TASK_STACK_SIZE,
        NULL,
        USB_HOST_TASK_PRIORITY,
        NULL,
        USB_HOST_TASK_CORE
    );
    
    if (result != pdPASS) {
        logInfo("BOOT", "FATAL: Failed to create USB host task");
        while (true) { vTaskDelay(1000); }
    }
#endif
    
    logInfo("BOOT", "All tasks created successfully");
    logInfo("BOOT", "Deleting Arduino loop task");
}

void loop() {
    // Arduino loop not used - delete this task to free resources
    vTaskDelete(NULL);
}
