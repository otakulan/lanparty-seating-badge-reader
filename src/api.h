/*
 * SPDX-FileCopyrightText: 2024 LAN Party Seating
 * SPDX-License-Identifier: MIT
 *
 * HTTP API client for reservation cancellation
 */
#pragma once

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Cancel a reservation by badge UID
 * @param badge_uid Badge UID string (uppercase)
 * @param api_url API base URL (e.g., "http://192.168.1.100:4000")
 * @param api_token Bearer token for authentication
 * @return API result code
 */
api_result_t api_cancel_reservation(const char *badge_uid,
                                    const char *api_url,
                                    const char *api_token);

#ifdef __cplusplus
}
#endif
