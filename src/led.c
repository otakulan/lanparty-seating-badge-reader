/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * LED strip control and state machine
 */

#include "led.h"

#include "esp_log.h"

#include "config.h"
#include "led_strip.h"

static const char *TAG = "led";

static led_strip_handle_t s_led_strip = NULL;

// ----------------------------------------------------------------------------
// Internal functions
// ----------------------------------------------------------------------------

static void led_set_color(uint8_t r, uint8_t g, uint8_t b) {
    if (s_led_strip) {
        led_strip_set_pixel(s_led_strip, 0, r, g, b);
        led_strip_refresh(s_led_strip);
    }
}

// ----------------------------------------------------------------------------
// Public API
// ----------------------------------------------------------------------------

void led_init(void) {
    if (s_led_strip != NULL) {
        return;  // Already initialized
    }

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

    ESP_ERROR_CHECK (led_strip_new_rmt_device(&strip_config, &rmt_config, &s_led_strip))
        ;
    led_set_color_hex(COLOR_OFF);
    ESP_LOGI(TAG, "LED initialized on GPIO %d", LED_PIN);
}

void led_set_color_hex(uint32_t color) {
    uint8_t r = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8) & 0xFF;
    uint8_t b = color & 0xFF;
    // Scale by brightness
    r = (r * LED_BRIGHTNESS) / 255;
    g = (g * LED_BRIGHTNESS) / 255;
    b = (b * LED_BRIGHTNESS) / 255;
    led_set_color(r, g, b);
}

void led_update(led_state_t state, uint32_t state_started_ms, uint32_t now_ms) {
    uint32_t elapsed = now_ms - state_started_ms;

    switch (state) {
    case LED_STATE_IDLE:
        led_set_color_hex(COLOR_IDLE);
        break;

    case LED_STATE_PROVISIONING:
        led_update_provisioning(now_ms);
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

void led_update_provisioning(uint32_t now_ms) {
    // Slow pulse: 1 second on, 1 second off
    uint32_t phase = (now_ms / 1000) % 2;
    if (phase == 0) {
        led_set_color_hex(0x00FFFF);  // Cyan
    } else {
        led_set_color_hex(0x002222);  // Dim cyan
    }
}

bool led_is_feedback_state(led_state_t state) {
    return state == LED_STATE_FEEDBACK_SUCCESS || state == LED_STATE_FEEDBACK_NOT_FOUND ||
           state == LED_STATE_FEEDBACK_ERROR;
}

led_state_t led_state_from_api_result(api_result_t result) {
    switch (result) {
    case API_RESULT_SUCCESS:
        return LED_STATE_FEEDBACK_SUCCESS;
    case API_RESULT_NOT_FOUND:
        return LED_STATE_FEEDBACK_NOT_FOUND;
    default:
        return LED_STATE_FEEDBACK_ERROR;
    }
}
