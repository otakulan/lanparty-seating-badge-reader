/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * USB HID badge reader driver
 */
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize badge reader and start USB tasks
 * 
 * This creates the USB Host library task and HID Host task on Core 0.
 * Badge events are sent to the returned queue when a complete badge scan
 * is received (terminated by Enter key).
 * 
 * @return QueueHandle_t Badge event queue, or NULL on failure
 */
QueueHandle_t badge_reader_init(void);

#ifdef __cplusplus
}
#endif
