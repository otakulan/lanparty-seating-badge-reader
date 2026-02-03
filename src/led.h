/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * LED strip control and state machine
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize LED strip hardware
 */
void led_init(void);

/**
 * @brief Set LED color from hex value (0xRRGGBB)
 * @param color RGB color value
 */
void led_set_color_hex(uint32_t color);

/**
 * @brief Update LED based on current state (call from main loop)
 * @param state Current LED state
 * @param state_started_ms Timestamp when state started
 * @param now_ms Current timestamp
 */
void led_update(led_state_t state, uint32_t state_started_ms, uint32_t now_ms);

/**
 * @brief Update LED for provisioning mode (cyan pulse)
 * @param now_ms Current timestamp
 */
void led_update_provisioning(uint32_t now_ms);

/**
 * @brief Check if state is a feedback state (success/not_found/error)
 * @param state LED state to check
 * @return true if feedback state
 */
bool led_is_feedback_state(led_state_t state);

/**
 * @brief Convert API result to LED feedback state
 * @param result API result
 * @return Corresponding LED state
 */
led_state_t led_state_from_api_result(api_result_t result);

#ifdef __cplusplus
}
#endif
