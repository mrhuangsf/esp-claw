/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lua_module_espnow.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cap_lua.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "lauxlib.h"

#define LUA_ESPNOW_QUEUE_LEN     16
#define LUA_ESPNOW_PROCESS_MAX   8
#define LUA_ESPNOW_MAC_LEN       6
#define LUA_ESPNOW_LMK_LEN       16
#define LUA_ESPNOW_CHANNEL_MIN   1
#define LUA_ESPNOW_CHANNEL_MAX   14
#define LUA_ESPNOW_POLL_MIN_MS   10
#define LUA_ESPNOW_POLL_MAX_MS   10000
#define LUA_ESPNOW_POLL_DEFAULT  200
#define LUA_ESPNOW_PROCESS_MAX_ARG 64

static const char *TAG = "lua_espnow";

typedef enum {
    LUA_ESPNOW_EVENT_RECV,
    LUA_ESPNOW_EVENT_SEND,
} lua_espnow_event_type_t;

typedef struct {
    lua_espnow_event_type_t type;
    uint8_t mac[LUA_ESPNOW_MAC_LEN];
    esp_now_send_status_t status;
    uint16_t len;
    uint8_t data[ESP_NOW_MAX_DATA_LEN];
} lua_espnow_event_t;

static bool s_initialized;
static QueueHandle_t s_queue;
static wifi_interface_t s_ifidx = WIFI_IF_STA;
static int s_recv_ref = LUA_NOREF;
static int s_send_ref = LUA_NOREF;
static atomic_uint s_rx_count;
static atomic_uint s_tx_ok;
static atomic_uint s_tx_fail;
static atomic_uint s_dropped;
static espnow_recv_observer_t s_recv_observer;

static void lua_espnow_enqueue(const lua_espnow_event_t *event)
{
    if (!event || !s_initialized || !s_queue) {
        return;
    }
    if (xQueueSend(s_queue, event, 0) != pdTRUE) {
        unsigned dropped = atomic_fetch_add(&s_dropped, 1) + 1;
        if (dropped == 1 || dropped % 16 == 0) {
            ESP_LOGW(TAG, "event queue full, dropped=%u", dropped);
        }
    }
}

static void lua_espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len)
{
    if (!recv_info || !data || len <= 0 || len > ESP_NOW_MAX_DATA_LEN) {
        return;
    }
    lua_espnow_event_t event = {
        .type = LUA_ESPNOW_EVENT_RECV,
        .len = (uint16_t)len,
    };
    memcpy(event.mac, recv_info->src_addr, LUA_ESPNOW_MAC_LEN);
    memcpy(event.data, data, (size_t)len);
    atomic_fetch_add(&s_rx_count, 1);
    if (s_recv_observer) {
        s_recv_observer(recv_info->src_addr, data, len);
    }
    lua_espnow_enqueue(&event);
}

static void lua_espnow_send_cb(const esp_now_send_info_t *tx_info, esp_now_send_status_t status)
{
    if (!tx_info || !tx_info->des_addr) {
        return;
    }
    lua_espnow_event_t event = {
        .type = LUA_ESPNOW_EVENT_SEND,
        .status = status,
    };
    memcpy(event.mac, tx_info->des_addr, LUA_ESPNOW_MAC_LEN);
    if (status == ESP_NOW_SEND_SUCCESS) {
        atomic_fetch_add(&s_tx_ok, 1);
    } else {
        atomic_fetch_add(&s_tx_fail, 1);
    }
    lua_espnow_enqueue(&event);
}

static void lua_espnow_push_mac(lua_State *L, const uint8_t mac[LUA_ESPNOW_MAC_LEN])
{
    char text[18];
    snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    lua_pushstring(L, text);
}

static int lua_espnow_hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* Accepts a 6-byte binary string or "aa:bb:cc:dd:ee:ff" style hex text. */
static void lua_espnow_parse_mac(lua_State *L, int index, uint8_t mac[LUA_ESPNOW_MAC_LEN])
{
    size_t len = 0;
    const char *value = luaL_checklstring(L, index, &len);
    if (len == LUA_ESPNOW_MAC_LEN) {
        memcpy(mac, value, LUA_ESPNOW_MAC_LEN);
        return;
    }

    size_t digits = 0;
    int high = -1;
    for (size_t i = 0; i < len; i++) {
        char c = value[i];
        if (c == ':' || c == '-' || c == '.' || c == ' ') {
            continue;
        }
        int nibble = lua_espnow_hex_value(c);
        if (nibble < 0) {
            luaL_error(L, "invalid MAC address");
        }
        if (high < 0) {
            high = nibble;
        } else {
            if (digits >= LUA_ESPNOW_MAC_LEN) {
                luaL_error(L, "invalid MAC address");
            }
            mac[digits++] = (uint8_t)((high << 4) | nibble);
            high = -1;
        }
    }
    if (digits != LUA_ESPNOW_MAC_LEN || high >= 0) {
        luaL_error(L, "invalid MAC address");
    }
}

static wifi_interface_t lua_espnow_parse_ifidx(lua_State *L, int index, wifi_interface_t fallback)
{
    if (lua_isnil(L, index)) {
        return fallback;
    }
    if (lua_isinteger(L, index)) {
        lua_Integer value = lua_tointeger(L, index);
        if (value == WIFI_IF_STA || value == WIFI_IF_AP) {
            return (wifi_interface_t)value;
        }
        luaL_error(L, "ifidx must be 0 (sta), 1 (ap), \"sta\", or \"ap\"");
    }
    if (lua_isstring(L, index)) {
        const char *name = lua_tostring(L, index);
        if (strcmp(name, "sta") == 0) {
            return WIFI_IF_STA;
        }
        if (strcmp(name, "ap") == 0) {
            return WIFI_IF_AP;
        }
    }
    luaL_error(L, "ifidx must be 0 (sta), 1 (ap), \"sta\", or \"ap\"");
    return fallback;
}

static wifi_interface_t lua_espnow_default_ifidx(void)
{
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return WIFI_IF_STA;
    }
    uint8_t mac[LUA_ESPNOW_MAC_LEN];
    if (esp_wifi_get_mac(WIFI_IF_AP, mac) == ESP_OK) {
        return WIFI_IF_AP;
    }
    return WIFI_IF_STA;
}

static int lua_espnow_get_integer_field(lua_State *L, int table, const char *name, int fallback)
{
    int value = fallback;
    table = lua_absindex(L, table);
    lua_getfield(L, table, name);
    if (!lua_isnil(L, -1)) {
        value = (int)luaL_checkinteger(L, -1);
    }
    lua_pop(L, 1);
    return value;
}

static bool lua_espnow_get_boolean_field(lua_State *L, int table, const char *name, bool fallback)
{
    bool value = fallback;
    table = lua_absindex(L, table);
    lua_getfield(L, table, name);
    if (!lua_isnil(L, -1)) {
        luaL_checktype(L, -1, LUA_TBOOLEAN);
        value = lua_toboolean(L, -1);
    }
    lua_pop(L, 1);
    return value;
}

static void lua_espnow_release_callbacks(lua_State *L)
{
    if (s_recv_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, s_recv_ref);
        s_recv_ref = LUA_NOREF;
    }
    if (s_send_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, s_send_ref);
        s_send_ref = LUA_NOREF;
    }
}

static void lua_espnow_stop(void)
{
    if (s_initialized) {
        esp_now_register_recv_cb(NULL);
        esp_now_register_send_cb(NULL);
        esp_err_t err = esp_now_deinit();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_now_deinit failed: %s", esp_err_to_name(err));
        }
        s_initialized = false;
    }
    if (s_queue) {
        vQueueDelete(s_queue);
        s_queue = NULL;
    }
}

static int lua_espnow_init(lua_State *L)
{
    if (s_initialized) {
        lua_pushboolean(L, 1);
        return 1;
    }

    wifi_interface_t ifidx = lua_espnow_default_ifidx();
    int channel = 0;
    if (!lua_isnoneornil(L, 1)) {
        luaL_checktype(L, 1, LUA_TTABLE);
        lua_getfield(L, 1, "ifidx");
        ifidx = lua_espnow_parse_ifidx(L, -1, ifidx);
        lua_pop(L, 1);
        channel = lua_espnow_get_integer_field(L, 1, "channel", 0);
        if (channel != 0 && (channel < LUA_ESPNOW_CHANNEL_MIN || channel > LUA_ESPNOW_CHANNEL_MAX)) {
            return luaL_error(L, "channel must be 1..%d or 0 to keep the current channel",
                              LUA_ESPNOW_CHANNEL_MAX);
        }
    }

    s_queue = xQueueCreate(LUA_ESPNOW_QUEUE_LEN, sizeof(lua_espnow_event_t));
    if (!s_queue) {
        lua_pushnil(L);
        lua_pushstring(L, "out of memory");
        return 2;
    }

    esp_err_t err = esp_now_init();
    if (err != ESP_OK) {
        lua_espnow_stop();
        lua_pushnil(L);
        lua_pushfstring(L, "esp_now_init failed: %s (Wi-Fi must be started first)",
                        esp_err_to_name(err));
        return 2;
    }
    s_ifidx = ifidx;
    s_initialized = true;
    err = esp_now_register_recv_cb(lua_espnow_recv_cb);
    if (err == ESP_OK) {
        err = esp_now_register_send_cb(lua_espnow_send_cb);
    }
    if (err != ESP_OK) {
        lua_espnow_stop();
        lua_pushnil(L);
        lua_pushfstring(L, "failed to register ESP-NOW callback: %s", esp_err_to_name(err));
        return 2;
    }

    if (channel != 0) {
        err = esp_wifi_set_channel((uint8_t)channel, WIFI_SECOND_CHAN_NONE);
        if (err != ESP_OK) {
            lua_espnow_stop();
            lua_pushnil(L);
            lua_pushfstring(L, "esp_wifi_set_channel failed: %s", esp_err_to_name(err));
            return 2;
        }
    }

    atomic_store(&s_rx_count, 0);
    atomic_store(&s_tx_ok, 0);
    atomic_store(&s_tx_fail, 0);
    atomic_store(&s_dropped, 0);
    s_initialized = true;
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_deinit(lua_State *L)
{
    lua_espnow_stop();
    lua_espnow_release_callbacks(L);
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_mac(lua_State *L)
{
    wifi_interface_t ifidx = s_initialized ? s_ifidx : lua_espnow_default_ifidx();
    if (!lua_isnoneornil(L, 1)) {
        ifidx = lua_espnow_parse_ifidx(L, 1, ifidx);
    }

    uint8_t mac[LUA_ESPNOW_MAC_LEN];
    esp_err_t err = esp_wifi_get_mac(ifidx, mac);
    if (err != ESP_OK) {
        lua_pushnil(L);
        lua_pushfstring(L, "failed to read %s MAC: %s",
                        ifidx == WIFI_IF_AP ? "AP" : "STA", esp_err_to_name(err));
        return 2;
    }
    lua_espnow_push_mac(L, mac);
    return 1;
}

static int lua_espnow_add_peer(lua_State *L)
{
    uint8_t mac[LUA_ESPNOW_MAC_LEN];
    lua_espnow_parse_mac(L, 1, mac);

    if (!s_initialized) {
        lua_pushnil(L);
        lua_pushstring(L, "espnow.init() must be called first");
        return 2;
    }

    esp_now_peer_info_t peer = {0};
    memcpy(peer.peer_addr, mac, LUA_ESPNOW_MAC_LEN);
    peer.ifidx = s_ifidx;
    peer.channel = 0;
    peer.encrypt = false;

    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_getfield(L, 2, "ifidx");
        peer.ifidx = lua_espnow_parse_ifidx(L, -1, peer.ifidx);
        lua_pop(L, 1);
        peer.channel = (uint8_t)lua_espnow_get_integer_field(L, 2, "channel", 0);
        if (peer.channel > LUA_ESPNOW_CHANNEL_MAX) {
            return luaL_error(L, "channel must be in 0..%d", LUA_ESPNOW_CHANNEL_MAX);
        }
        peer.encrypt = lua_espnow_get_boolean_field(L, 2, "encrypt", false);
        if (peer.encrypt) {
            size_t lmk_len = 0;
            lua_getfield(L, 2, "lmk");
            const char *lmk = luaL_checklstring(L, -1, &lmk_len);
            if (lmk_len != LUA_ESPNOW_LMK_LEN) {
                lua_pop(L, 1);
                return luaL_error(L, "lmk must be exactly %d bytes", LUA_ESPNOW_LMK_LEN);
            }
            memcpy(peer.lmk, lmk, LUA_ESPNOW_LMK_LEN);
            lua_pop(L, 1);
        }
    }

    if (esp_now_is_peer_exist(mac)) {
        esp_now_del_peer(mac);
    }
    esp_err_t err = esp_now_add_peer(&peer);
    if (err != ESP_OK) {
        lua_pushnil(L);
        lua_pushfstring(L, "esp_now_add_peer failed: %s", esp_err_to_name(err));
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_del_peer(lua_State *L)
{
    uint8_t mac[LUA_ESPNOW_MAC_LEN];
    lua_espnow_parse_mac(L, 1, mac);

    if (!s_initialized) {
        lua_pushnil(L);
        lua_pushstring(L, "espnow.init() must be called first");
        return 2;
    }
    if (!esp_now_is_peer_exist(mac)) {
        lua_pushboolean(L, 1);
        return 1;
    }
    esp_err_t err = esp_now_del_peer(mac);
    if (err != ESP_OK) {
        lua_pushnil(L);
        lua_pushfstring(L, "esp_now_del_peer failed: %s", esp_err_to_name(err));
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_send(lua_State *L)
{
    uint8_t mac[LUA_ESPNOW_MAC_LEN];
    lua_espnow_parse_mac(L, 1, mac);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);

    if (!s_initialized) {
        lua_pushnil(L);
        lua_pushstring(L, "espnow.init() must be called first");
        return 2;
    }
    if (len > ESP_NOW_MAX_DATA_LEN) {
        return luaL_error(L, "payload must be at most %d bytes", ESP_NOW_MAX_DATA_LEN);
    }
    if (!esp_now_is_peer_exist(mac)) {
        lua_pushnil(L);
        lua_pushstring(L, "peer not found: call espnow.add_peer() first");
        return 2;
    }

    esp_err_t err = esp_now_send(mac, (const uint8_t *)data, len);
    if (err != ESP_OK) {
        lua_pushnil(L);
        lua_pushfstring(L, "esp_now_send failed: %s", esp_err_to_name(err));
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_channel(lua_State *L)
{
    if (!lua_isnoneornil(L, 1)) {
        int channel = (int)luaL_checkinteger(L, 1);
        if (channel < LUA_ESPNOW_CHANNEL_MIN || channel > LUA_ESPNOW_CHANNEL_MAX) {
            return luaL_error(L, "channel must be in %d..%d",
                              LUA_ESPNOW_CHANNEL_MIN, LUA_ESPNOW_CHANNEL_MAX);
        }
        esp_err_t err = esp_wifi_set_channel((uint8_t)channel, WIFI_SECOND_CHAN_NONE);
        if (err != ESP_OK) {
            lua_pushnil(L);
            lua_pushfstring(L, "esp_wifi_set_channel failed: %s", esp_err_to_name(err));
            return 2;
        }
    }

    uint8_t primary = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    esp_err_t err = esp_wifi_get_channel(&primary, &second);
    if (err != ESP_OK) {
        lua_pushnil(L);
        lua_pushfstring(L, "esp_wifi_get_channel failed: %s", esp_err_to_name(err));
        return 2;
    }
    lua_pushinteger(L, primary);
    return 1;
}

static int lua_espnow_dispatch(lua_State *L, int timeout_ms, int max_events)
{
    int processed = 0;
    while (processed < max_events && s_queue) {
        lua_espnow_event_t event;
        TickType_t wait = (processed == 0 && timeout_ms > 0) ? pdMS_TO_TICKS(timeout_ms) : 0;
        if (xQueueReceive(s_queue, &event, wait) != pdTRUE) {
            break;
        }
        int callback_ref = event.type == LUA_ESPNOW_EVENT_RECV ? s_recv_ref : s_send_ref;
        if (callback_ref != LUA_NOREF) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, callback_ref);
            lua_espnow_push_mac(L, event.mac);
            if (event.type == LUA_ESPNOW_EVENT_RECV) {
                lua_pushlstring(L, (const char *)event.data, event.len);
            } else {
                lua_pushboolean(L, event.status == ESP_NOW_SEND_SUCCESS);
            }
            if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
                const char *message = lua_tostring(L, -1);
                ESP_LOGE(TAG, "event callback failed: %s", message ? message : "unknown");
                lua_pop(L, 1);
            }
        }
        processed++;
    }
    return processed;
}

static int lua_espnow_process_events(lua_State *L)
{
    int timeout_ms = (int)luaL_optinteger(L, 1, 0);
    int max_events = (int)luaL_optinteger(L, 2, LUA_ESPNOW_PROCESS_MAX);
    if (timeout_ms < 0) {
        return luaL_error(L, "timeout_ms must be >= 0");
    }
    if (max_events < 1 || max_events > LUA_ESPNOW_PROCESS_MAX_ARG) {
        return luaL_error(L, "max_events must be in 1..%d", LUA_ESPNOW_PROCESS_MAX_ARG);
    }
    lua_pushinteger(L, lua_espnow_dispatch(L, timeout_ms, max_events));
    return 1;
}

static int lua_espnow_run(lua_State *L)
{
    int poll_ms = LUA_ESPNOW_POLL_DEFAULT;
    if (!lua_isnoneornil(L, 1)) {
        luaL_checktype(L, 1, LUA_TTABLE);
        poll_ms = lua_espnow_get_integer_field(L, 1, "poll_ms", LUA_ESPNOW_POLL_DEFAULT);
    }
    if (poll_ms < LUA_ESPNOW_POLL_MIN_MS || poll_ms > LUA_ESPNOW_POLL_MAX_MS) {
        return luaL_error(L, "poll_ms must be in %d..%d",
                          LUA_ESPNOW_POLL_MIN_MS, LUA_ESPNOW_POLL_MAX_MS);
    }
    while (!cap_lua_runtime_stop_requested(L)) {
        (void)lua_espnow_dispatch(L, poll_ms, LUA_ESPNOW_PROCESS_MAX);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_on_recv(lua_State *L)
{
    if (lua_isnoneornil(L, 1)) {
        if (s_recv_ref != LUA_NOREF) {
            luaL_unref(L, LUA_REGISTRYINDEX, s_recv_ref);
            s_recv_ref = LUA_NOREF;
        }
        lua_pushboolean(L, 1);
        return 1;
    }
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (s_recv_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, s_recv_ref);
    }
    lua_pushvalue(L, 1);
    s_recv_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_on_send(lua_State *L)
{
    if (lua_isnoneornil(L, 1)) {
        if (s_send_ref != LUA_NOREF) {
            luaL_unref(L, LUA_REGISTRYINDEX, s_send_ref);
            s_send_ref = LUA_NOREF;
        }
        lua_pushboolean(L, 1);
        return 1;
    }
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (s_send_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, s_send_ref);
    }
    lua_pushvalue(L, 1);
    s_send_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_espnow_stats(lua_State *L)
{
    lua_newtable(L);
    lua_pushboolean(L, s_initialized);
    lua_setfield(L, -2, "initialized");
    lua_pushstring(L, s_ifidx == WIFI_IF_AP ? "ap" : "sta");
    lua_setfield(L, -2, "ifidx");
    lua_pushinteger(L, (lua_Integer)atomic_load(&s_rx_count));
    lua_setfield(L, -2, "received");
    lua_pushinteger(L, (lua_Integer)atomic_load(&s_tx_ok));
    lua_setfield(L, -2, "sent_ok");
    lua_pushinteger(L, (lua_Integer)atomic_load(&s_tx_fail));
    lua_setfield(L, -2, "sent_fail");
    lua_pushinteger(L, (lua_Integer)atomic_load(&s_dropped));
    lua_setfield(L, -2, "dropped");
    if (s_queue) {
        lua_pushinteger(L, (lua_Integer)uxQueueMessagesWaiting(s_queue));
        lua_setfield(L, -2, "queued");
    }
    uint8_t primary = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&primary, &second) == ESP_OK) {
        lua_pushinteger(L, primary);
        lua_setfield(L, -2, "channel");
    }
    return 1;
}

static void lua_espnow_exit_cleanup(lua_State *L)
{
    lua_espnow_stop();
    lua_espnow_release_callbacks(L);
}

int luaopen_espnow(lua_State *L)
{
    static const luaL_Reg functions[] = {
        {"init", lua_espnow_init},
        {"deinit", lua_espnow_deinit},
        {"mac", lua_espnow_mac},
        {"add_peer", lua_espnow_add_peer},
        {"del_peer", lua_espnow_del_peer},
        {"send", lua_espnow_send},
        {"channel", lua_espnow_channel},
        {"on_recv", lua_espnow_on_recv},
        {"on_send", lua_espnow_on_send},
        {"process_events", lua_espnow_process_events},
        {"run", lua_espnow_run},
        {"stats", lua_espnow_stats},
        {NULL, NULL},
    };

    lua_newtable(L);
    luaL_setfuncs(L, functions, 0);
    return 1;
}

esp_err_t lua_module_espnow_register(void)
{
    esp_err_t err = cap_lua_register_module("espnow", luaopen_espnow);
    return err == ESP_OK ? cap_lua_register_exit_cleanup(lua_espnow_exit_cleanup) : err;
}

/* ---------------- C-side hooks (for non-Lua consumers) ---------------- */

static bool espnow_parse_mac_text(const char *text, uint8_t mac[LUA_ESPNOW_MAC_LEN])
{
    if (!text || !mac) {
        return false;
    }
    size_t digits = 0;
    int high = -1;
    for (const char *p = text; *p; p++) {
        char c = *p;
        if (c == ':' || c == '-' || c == '.' || c == ' ') {
            continue;
        }
        int nibble;
        if (c >= '0' && c <= '9') {
            nibble = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            nibble = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            nibble = c - 'A' + 10;
        } else {
            return false;
        }
        if (high < 0) {
            high = nibble;
        } else {
            if (digits >= LUA_ESPNOW_MAC_LEN) {
                return false;
            }
            mac[digits++] = (uint8_t)((high << 4) | nibble);
            high = -1;
        }
    }
    return digits == LUA_ESPNOW_MAC_LEN && high < 0;
}

void espnow_set_recv_observer(espnow_recv_observer_t cb)
{
    s_recv_observer = cb;
}

esp_err_t espnow_send_raw(const char *mac_str, const char *data, size_t len)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!mac_str || !data || len == 0 || len > ESP_NOW_MAX_DATA_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t mac[LUA_ESPNOW_MAC_LEN];
    if (!espnow_parse_mac_text(mac_str, mac)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_now_is_peer_exist(mac)) {
        esp_now_peer_info_t peer = {0};
        memcpy(peer.peer_addr, mac, LUA_ESPNOW_MAC_LEN);
        peer.ifidx = s_ifidx;
        peer.channel = 0;
        peer.encrypt = false;
        esp_err_t err = esp_now_add_peer(&peer);
        if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
            return err;
        }
    }
    return esp_now_send(mac, (const uint8_t *)data, len);
}

esp_err_t espnow_fetch_peer(bool restart, uint8_t mac_out[LUA_ESPNOW_MAC_LEN])
{
    if (!mac_out) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_now_peer_info_t peer;
    esp_err_t err = esp_now_fetch_peer(restart, &peer);
    if (err != ESP_OK) {
        return err;
    }
    memcpy(mac_out, peer.peer_addr, LUA_ESPNOW_MAC_LEN);
    return ESP_OK;
}
