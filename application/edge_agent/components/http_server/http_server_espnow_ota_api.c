/*
 * SPDX-FileCopyrightText: 2026 mrhuangsf
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Dispatch OTA commands to C3 (and other ESP-NOW peers) and collect their
 * progress reports, all over ESP-NOW. The claw only forwards a command
 * ("ota url=... / tag=... / latest"); each device pulls the firmware itself
 * with its own configured GitHub token, so the claw needs no token.
 *
 *   POST /api/espnow/ota          {"macs":[".."] | "all":true, "url"|"tag"|"latest":..}
 *   GET  /api/espnow/ota/status   per-mac state / progress / message
 */

#include "http_server_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "espnow_c.h"

static const char *TAG = "http_espnow_ota";

#define ESPNOW_OTA_MAX_DEVICES   16
#define ESPNOW_OTA_MAC_LEN       18
#define ESPNOW_OTA_STATE_LEN     16
#define ESPNOW_OTA_MSG_LEN       96
#define ESPNOW_OTA_CMD_MAX       256   /* must stay <= ESPNOW_OTA_MAX_PAYLOAD */
/* ESP-NOW max user payload; esp_now.h defines ESPNOW_OTA_MAX_PAYLOAD == 250.
 * We hard-code it here to avoid pulling esp_wifi/esp_now.h into this component. */
#define ESPNOW_OTA_MAX_PAYLOAD   250

/* 下发后迟迟等不到 ack 就重发：ESP-NOW 单播只保证尽力而为，丢一帧就永远卡住。 */
#define ESPNOW_OTA_ACK_TIMEOUT_MS  2500
#define ESPNOW_OTA_MAX_RETRY       3
#define ESPNOW_OTA_RETRY_PERIOD_US (1000 * 1000)

typedef struct {
    bool used;
    char mac[ESPNOW_OTA_MAC_LEN];
    char state[ESPNOW_OTA_STATE_LEN];
    int progress;
    char message[ESPNOW_OTA_MSG_LEN];
    uint32_t updated_ms;
    char cmd[ESPNOW_OTA_CMD_MAX];
    uint8_t retries;
} espnow_ota_dev_t;

static espnow_ota_dev_t s_devices[ESPNOW_OTA_MAX_DEVICES];
static SemaphoreHandle_t s_lock;
static esp_timer_handle_t s_retry_timer;

static void format_mac(const uint8_t *m, char *out, size_t out_size)
{
    snprintf(out, out_size, "%02x:%02x:%02x:%02x:%02x:%02x",
             m[0], m[1], m[2], m[3], m[4], m[5]);
}

static bool is_broadcast(const uint8_t *m)
{
    for (int i = 0; i < 6; i++) {
        if (m[i] != 0xff) {
            return false;
        }
    }
    return true;
}

static uint32_t now_ms(void)
{
    return (uint32_t)((uint64_t)xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static bool dev_lock(void)
{
    return s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE;
}

static void dev_unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static espnow_ota_dev_t *find_or_create_locked(const char *mac)
{
    for (int i = 0; i < ESPNOW_OTA_MAX_DEVICES; i++) {
        if (s_devices[i].used && strcmp(s_devices[i].mac, mac) == 0) {
            return &s_devices[i];
        }
    }
    for (int i = 0; i < ESPNOW_OTA_MAX_DEVICES; i++) {
        if (!s_devices[i].used) {
            memset(&s_devices[i], 0, sizeof(s_devices[i]));
            s_devices[i].used = true;
            strlcpy(s_devices[i].mac, mac, sizeof(s_devices[i].mac));
            strlcpy(s_devices[i].state, "idle", sizeof(s_devices[i].state));
            return &s_devices[i];
        }
    }
    return NULL;
}

static void set_state(const char *mac, const char *state, int progress, const char *message)
{
    if (!dev_lock()) {
        return;
    }
    espnow_ota_dev_t *d = find_or_create_locked(mac);
    if (d) {
        strlcpy(d->state, state, sizeof(d->state));
        if (progress >= 0) {
            d->progress = progress;
        }
        if (message) {
            strlcpy(d->message, message, sizeof(d->message));
        }
        d->updated_ms = now_ms();
    }
    dev_unlock();
}

/* 记录这次下发用的命令，供未收到 ack 时重发。 */
static void set_dispatched(const char *mac, const char *cmd)
{
    if (!dev_lock()) {
        return;
    }
    espnow_ota_dev_t *d = find_or_create_locked(mac);
    if (d) {
        strlcpy(d->state, "pending", sizeof(d->state));
        d->progress = 0;
        strlcpy(d->message, "dispatched", sizeof(d->message));
        strlcpy(d->cmd, cmd, sizeof(d->cmd));
        d->retries = 0;
        d->updated_ms = now_ms();
    }
    dev_unlock();
}

/* 收到 ack/回包即停止重发，但保留命令原文以便后续设备重试用。 */
static void mark_acked(const char *mac, const char *state, const char *message)
{
    if (!dev_lock()) {
        return;
    }
    espnow_ota_dev_t *d = find_or_create_locked(mac);
    if (d) {
        strlcpy(d->state, state, sizeof(d->state));
        strlcpy(d->message, message, sizeof(d->message));
        d->retries = 0;
        d->updated_ms = now_ms();
    }
    dev_unlock();
}

/* 每秒扫一遍仍停在 dispatched 的设备，超时未 ack 就重发，重试用尽标 no_response。 */
static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (!dev_lock()) {
        return;
    }
    uint32_t now = now_ms();
    for (int i = 0; i < ESPNOW_OTA_MAX_DEVICES; i++) {
        espnow_ota_dev_t *d = &s_devices[i];
        if (!d->used || strcmp(d->state, "pending") != 0) {
            continue;
        }
        bool waiting_ack = strcmp(d->message, "dispatched") == 0 ||
                           strncmp(d->message, "retry ", 6) == 0;
        if (!waiting_ack || !d->cmd[0]) {
            continue;
        }
        if (now - d->updated_ms < ESPNOW_OTA_ACK_TIMEOUT_MS) {
            continue;
        }
        if (d->retries < ESPNOW_OTA_MAX_RETRY) {
            if (espnow_send_raw(d->mac, d->cmd, strlen(d->cmd)) == ESP_OK) {
                d->retries++;
                snprintf(d->message, sizeof(d->message), "retry %u/%u",
                         (unsigned)d->retries, (unsigned)ESPNOW_OTA_MAX_RETRY);
                d->updated_ms = now;
                ESP_LOGW(TAG, "no ack from %s, resend (%u/%u)", d->mac,
                         (unsigned)d->retries, (unsigned)ESPNOW_OTA_MAX_RETRY);
            }
        } else {
            strlcpy(d->state, "failed", sizeof(d->state));
            strlcpy(d->message, "no_response", sizeof(d->message));
            d->updated_ms = now;
            ESP_LOGW(TAG, "%s no response after %u retries", d->mac,
                     (unsigned)ESPNOW_OTA_MAX_RETRY);
        }
    }
    dev_unlock();
}

/* ---------------- ESP-NOW receive observer ---------------- */

static void espnow_ota_observer(const uint8_t *mac, const uint8_t *data, int len)
{
    if (!mac || !data || len < 3 || len > ESPNOW_OTA_MAX_PAYLOAD) {
        return;
    }
    if (memcmp(data, "ota", 3) != 0) {
        return;
    }
    if (len > 3 && data[3] != ' ') {
        return;   /* not our protocol, e.g. "otacal" */
    }

    char macstr[ESPNOW_OTA_MAC_LEN];
    format_mac(mac, macstr, sizeof(macstr));

    char text[ESPNOW_OTA_CMD_MAX];
    int copy = len < (int)sizeof(text) - 1 ? len : (int)sizeof(text) - 1;
    memcpy(text, data, (size_t)copy);
    text[copy] = '\0';

    const char *body = (len > 3) ? text + 4 : text + 3;   /* past "ota " or "ota" */

    if (strcmp(body, "ack") == 0) {
        mark_acked(macstr, "pending", "ack");
    } else if (strncmp(body, "progress ", 9) == 0) {
        int pct = atoi(body + 9);
        set_state(macstr, "downloading", pct, "downloading");
    } else if (strcmp(body, "done") == 0) {
        set_state(macstr, "done", 100, "done");
    } else if (strcmp(body, "fail busy") == 0) {
        /* 设备已在升级中，命令收到了，别再重发 */
        mark_acked(macstr, "pending", "busy");
    } else if (strncmp(body, "fail ", 5) == 0) {
        set_state(macstr, "failed", -1, body + 5);
    } else {
        set_state(macstr, "unknown", -1, body);
    }
}

/* ---------------- HTTP helpers ---------------- */

static esp_err_t espnow_ota_send_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(root, "ok", false);
    http_server_json_add_string(root, "message", message);
    httpd_resp_set_status(req, status);
    return http_server_send_json_response(req, root);
}

/* ---------------- POST /api/espnow/ota ---------------- */

static esp_err_t espnow_ota_dispatch_handler(httpd_req_t *req)
{
    cJSON *root = NULL;
    esp_err_t perr = http_server_parse_json_body(req, &root);
    if (perr != ESP_OK || !root) {
        return espnow_ota_send_error(req, "400 Bad Request", "invalid JSON body");
    }

    /* Read everything before deleting the JSON object. */
    char url[1200] = {0};
    char tag[128] = {0};
    http_server_json_read_string(root, "url", url, sizeof(url));
    http_server_json_read_string(root, "tag", tag, sizeof(tag));

    bool latest = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "latest"));
    if (tag[0] && strcmp(tag, "latest") == 0) {
        latest = true;
        tag[0] = '\0';
    }
    bool all = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "all"));
    cJSON *macs = cJSON_GetObjectItemCaseSensitive(root, "macs");

    char cmd[ESPNOW_OTA_CMD_MAX];
    int cmd_len = 0;
    if (url[0]) {
        cmd_len = snprintf(cmd, sizeof(cmd), "ota url=%s", url);
    } else if (tag[0]) {
        cmd_len = snprintf(cmd, sizeof(cmd), "ota tag=%s", tag);
    } else if (latest) {
        cmd_len = snprintf(cmd, sizeof(cmd), "ota latest");
    }

    if (cmd_len <= 0) {
        cJSON_Delete(root);
        return espnow_ota_send_error(req, "400 Bad Request",
                                     "missing one of: url, tag, latest");
    }
    if (cmd_len > ESPNOW_OTA_MAX_PAYLOAD) {
        cJSON_Delete(root);
        return espnow_ota_send_error(req, "413 Payload Too Large", "command too long");
    }

    char targets[ESPNOW_OTA_MAX_DEVICES][ESPNOW_OTA_MAC_LEN];
    int n = 0;
    memset(targets, 0, sizeof(targets));

    if (all) {
        bool restart = true;
        while (n < ESPNOW_OTA_MAX_DEVICES) {
            uint8_t mac[6];
            if (espnow_fetch_peer(restart, mac) != ESP_OK) {
                break;
            }
            restart = false;
            if (is_broadcast(mac)) {
                continue;
            }
            format_mac(mac, targets[n], sizeof(targets[n]));
            n++;
        }
    } else if (macs && cJSON_IsArray(macs)) {
        cJSON *item;
        cJSON_ArrayForEach(item, macs) {
            if (n >= ESPNOW_OTA_MAX_DEVICES) {
                break;
            }
            if (!cJSON_IsString(item) || !item->valuestring) {
                continue;
            }
            strlcpy(targets[n], item->valuestring, ESPNOW_OTA_MAC_LEN);
            n++;
        }
    }
    cJSON_Delete(root);

    if (n == 0) {
        const char *msg = all
            ? "no ESP-NOW peers learned yet (wait for devices to announce)"
            : "provide \"macs\":[...] or \"all\":true";
        return espnow_ota_send_error(req, "400 Bad Request", msg);
    }

    int sent_ok = 0;
    int sent_fail = 0;
    bool espnow_not_ready = false;

    cJSON *resp = cJSON_CreateObject();
    cJSON *resp_targets = resp ? cJSON_CreateArray() : NULL;
    if (!resp || !resp_targets) {
        cJSON_Delete(resp_targets);
        cJSON_Delete(resp);
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < n; i++) {
        set_dispatched(targets[i], cmd);
        esp_err_t err = espnow_send_raw(targets[i], cmd, (size_t)cmd_len);
        cJSON *t = cJSON_CreateObject();
        if (t) {
            http_server_json_add_string(t, "mac", targets[i]);
            if (err == ESP_OK) {
                cJSON_AddBoolToObject(t, "sent", true);
            } else {
                cJSON_AddBoolToObject(t, "sent", false);
                http_server_json_add_string(t, "error", esp_err_to_name(err));
            }
            cJSON_AddItemToArray(resp_targets, t);
        }
        if (err == ESP_OK) {
            sent_ok++;
        } else {
            sent_fail++;
            if (err == ESP_ERR_INVALID_STATE) {
                espnow_not_ready = true;
            }
            set_state(targets[i], "failed", -1, esp_err_to_name(err));
        }
    }

    cJSON_AddBoolToObject(resp, "ok", !espnow_not_ready);
    http_server_json_add_string(resp, "command", cmd);
    cJSON_AddNumberToObject(resp, "sent", sent_ok);
    cJSON_AddNumberToObject(resp, "failed", sent_fail);
    cJSON_AddItemToObject(resp, "targets", resp_targets);
    if (espnow_not_ready) {
        http_server_json_add_string(resp, "message", "ESP-NOW not initialized yet");
    }

    ESP_LOGI(TAG, "dispatch cmd='%s' targets=%d sent=%d failed=%d", cmd, n, sent_ok, sent_fail);
    return http_server_send_json_response(req, resp);
}

/* ---------------- GET /api/espnow/ota/status ---------------- */

static esp_err_t espnow_ota_status_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_CreateArray();

    if (dev_lock()) {
        for (int i = 0; i < ESPNOW_OTA_MAX_DEVICES; i++) {
            if (!s_devices[i].used) {
                continue;
            }
            cJSON *d = cJSON_CreateObject();
            http_server_json_add_string(d, "mac", s_devices[i].mac);
            http_server_json_add_string(d, "state", s_devices[i].state);
            cJSON_AddNumberToObject(d, "progress", s_devices[i].progress);
            http_server_json_add_string(d, "message", s_devices[i].message);
            cJSON_AddNumberToObject(d, "updated_ms", s_devices[i].updated_ms);
            cJSON_AddItemToArray(arr, d);
        }
        dev_unlock();
    }
    cJSON_AddItemToObject(root, "devices", arr);
    return http_server_send_json_response(req, root);
}

/* ---------------- registration ---------------- */

esp_err_t http_server_register_espnow_ota_routes(httpd_handle_t server)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (!s_retry_timer) {
        const esp_timer_create_args_t timer_args = {
            .callback = retry_timer_cb,
            .name = "ota_retry",
        };
        if (esp_timer_create(&timer_args, &s_retry_timer) == ESP_OK) {
            esp_timer_start_periodic(s_retry_timer, ESPNOW_OTA_RETRY_PERIOD_US);
        } else {
            ESP_LOGE(TAG, "retry timer create failed");
        }
    }
    espnow_set_recv_observer(espnow_ota_observer);

    const httpd_uri_t handlers[] = {
        { .uri = "/api/espnow/ota", .method = HTTP_POST, .handler = espnow_ota_dispatch_handler },
        { .uri = "/api/espnow/ota/status", .method = HTTP_GET, .handler = espnow_ota_status_handler },
    };
    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &handlers[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", handlers[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}
