/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * Shared type definitions for Badge Exit Scanner
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Badge event passed through queue from USB task to main task
 */
typedef struct {
    char uid[BADGE_MAX_LENGTH + 1];
    TickType_t timestamp;
} badge_event_t;

/**
 * @brief API request result codes
 */
typedef enum {
    API_RESULT_SUCCESS,       /**< 200 OK - reservation cancelled */
    API_RESULT_NOT_FOUND,     /**< 404 - no active reservation */
    API_RESULT_ERROR,         /**< Other HTTP errors */
    API_RESULT_NETWORK_ERROR  /**< Connection failed */
} api_result_t;

/**
 * @brief LED state machine states
 */
typedef enum {
    LED_STATE_IDLE,               /**< Dim green - ready */
    LED_STATE_PROVISIONING,       /**< Cyan pulse - BLE setup */
    LED_STATE_WIFI_DISCONNECTED,  /**< Purple pulse - no network */
    LED_STATE_PROCESSING,         /**< Blue blink - HTTP in progress */
    LED_STATE_FEEDBACK_SUCCESS,   /**< Green flash 2x */
    LED_STATE_FEEDBACK_NOT_FOUND, /**< Orange flash 2x */
    LED_STATE_FEEDBACK_ERROR      /**< Red flash 3x */
} led_state_t;

#ifdef __cplusplus
}
#endif
