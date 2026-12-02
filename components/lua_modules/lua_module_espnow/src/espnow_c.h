/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* C-side hooks into the ESP-NOW Lua module. Kept free of Lua.h so that
 * non-Lua components (e.g. the HTTP server) can call into ESP-NOW without
 * pulling the Lua headers onto their include path. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Observer invoked from the ESP-NOW receive callback for every frame.
 * Runs in the esp_now receive task context — keep the handler short and
 * do not call blocking APIs. May be NULL (default) to disable. */
typedef void (*espnow_recv_observer_t)(const uint8_t *mac, const uint8_t *data, int len);
void espnow_set_recv_observer(espnow_recv_observer_t cb);

/* Send a raw ESP-NOW frame from C. The peer is added automatically on the
 * module's interface if not already present. Requires espnow.init() to have
 * run from Lua; otherwise returns ESP_ERR_INVALID_STATE. */
esp_err_t espnow_send_raw(const char *mac_str, const char *data, size_t len);

/* Iterate learned peers (mirrors esp_now_fetch_peer). Set restart=true to
 * begin; returns ESP_ERR_NOT_FOUND when exhausted. The broadcast peer may be
 * returned — callers should filter ff:ff:ff:ff:ff:ff. */
esp_err_t espnow_fetch_peer(bool restart, uint8_t mac_out[6]);
