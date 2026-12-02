/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "lua.h"

#include "espnow_c.h"

int luaopen_espnow(lua_State *L);
esp_err_t lua_module_espnow_register(void);
