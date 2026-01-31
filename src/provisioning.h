/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * BLE provisioning mode
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Check if factory reset button is held during boot
 * 
 * If BOOT button is held for 5 seconds, erases NVS config and reboots.
 * Shows red LED flashing during the countdown.
 * 
 * @return true if factory reset was triggered (device will reboot)
 */
bool provisioning_check_factory_reset(void);

/**
 * @brief Start BLE provisioning mode
 * 
 * This function does NOT return. It initializes BLE provisioning,
 * shows cyan LED pulse, and waits for WebBluetooth client to connect
 * and provide WiFi + API configuration.
 * 
 * After successful provisioning, the device reboots automatically.
 */
void provisioning_start(void);

#ifdef __cplusplus
}
#endif
