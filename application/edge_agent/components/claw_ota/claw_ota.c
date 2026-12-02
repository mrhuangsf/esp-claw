/*
 * SPDX-FileCopyrightText: 2026 mrhuangsf
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "claw_ota.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "claw_ota";

#ifndef CLAW_OTA_OWNER
#define CLAW_OTA_OWNER "mrhuangsf"
#endif
#ifndef CLAW_OTA_REPO
#define CLAW_OTA_REPO "esp-claw"
#endif
#define CLAW_OTA_ASSET_NAME "espclaw-ota.bin"
#define CLAW_OTA_API_URL "https://api.github.com/repos/" CLAW_OTA_OWNER "/" CLAW_OTA_REPO "/releases/latest"

#define CLAW_OTA_STATUS_SIZE 384
#define CLAW_OTA_TASK_STACK  (8 * 1024)
#define CLAW_OTA_TASK_PRIO   5

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static char s_status[CLAW_OTA_STATUS_SIZE];

/* Accumulated HTTP body for the release metadata request (single task at a time). */
static char *s_body;
static size_t s_body_len;
static size_t s_body_cap;

static void ota_set_status(const char *state, const char *current, const char *latest, const char *message)
{
    char tmp[CLAW_OTA_STATUS_SIZE];
    if (message) {
        snprintf(tmp, sizeof(tmp), "{\"state\":\"%s\",\"message\":\"%s\"}", state, message);
    } else if (current && latest) {
        snprintf(tmp, sizeof(tmp), "{\"state\":\"%s\",\"current\":\"%s\",\"latest\":\"%s\"}", state, current, latest);
    } else {
        snprintf(tmp, sizeof(tmp), "{\"state\":\"%s\"}", state);
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    strlcpy(s_status, tmp, sizeof(s_status));
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

esp_err_t claw_ota_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
        strlcpy(s_status, "{\"state\":\"idle\"}", sizeof(s_status));
    }
    return ESP_OK;
}

bool claw_ota_is_checking(void)
{
    bool running = false;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        running = (s_task != NULL);
        xSemaphoreGive(s_lock);
    }
    return running;
}

esp_err_t claw_ota_get_status_json(char *buf, size_t buf_size)
{
    if (!buf || buf_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    const char *src = (s_status[0]) ? s_status : "{\"state\":\"idle\"}";
    strlcpy(buf, src, buf_size);
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return ESP_OK;
}

/* Compare two dotted numeric versions ("v1.2.3" vs "1.2.4"). Returns >0 if a>b. */
static int ota_version_compare(const char *va, const char *vb)
{
    while (*va == 'v' || *va == 'V') {
        va++;
    }
    while (*vb == 'v' || *vb == 'V') {
        vb++;
    }
    while (*va != '\0' || *vb != '\0') {
        long na = 0;
        long nb = 0;
        char *end_a = NULL;
        char *end_b = NULL;
        if (*va != '\0') {
            na = strtol(va, &end_a, 10);
            if (end_a == va) {
                end_a = NULL;
            }
        }
        if (*vb != '\0') {
            nb = strtol(vb, &end_b, 10);
            if (end_b == vb) {
                end_b = NULL;
            }
        }
        if (na != nb) {
            return (na > nb) ? 1 : -1;
        }
        va = end_a ? end_a : (va + (*va != '\0'));
        vb = end_b ? end_b : (vb + (*vb != '\0'));
        while (*va == '.' || *va == '-' || *va == '_') {
            va++;
        }
        while (*vb == '.' || *vb == '-' || *vb == '_') {
            vb++;
        }
    }
    return 0;
}

static esp_err_t ota_http_event(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data != NULL && evt->data_len > 0) {
        size_t need = s_body_len + (size_t)evt->data_len + 1;
        if (need > s_body_cap) {
            size_t newcap = s_body_cap ? (s_body_cap * 2) : 1024;
            while (newcap < need) {
                newcap *= 2;
            }
            char *nb = realloc(s_body, newcap);
            if (!nb) {
                return ESP_ERR_NO_MEM;
            }
            s_body = nb;
            s_body_cap = newcap;
        }
        memcpy(s_body + s_body_len, evt->data, evt->data_len);
        s_body_len += (size_t)evt->data_len;
        s_body[s_body_len] = '\0';
    }
    return ESP_OK;
}

static void ota_body_reset(void)
{
    free(s_body);
    s_body = NULL;
    s_body_len = 0;
    s_body_cap = 0;
}

/* Fetch the latest release JSON from GitHub. On success *out holds a malloc'd body. */
static esp_err_t ota_fetch_release_json(char **out)
{
    ota_body_reset();

    esp_http_client_config_t cfg = {0};
    cfg.url = CLAW_OTA_API_URL;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.user_agent = "esp-claw-ota";
    cfg.timeout_ms = 20000;
    cfg.keep_alive_enable = false;
    cfg.event_handler = ota_http_event;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "esp_http_client_init failed");
        return ESP_FAIL;
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = 0;
    if (err == ESP_OK) {
        status = esp_http_client_get_status_code(client);
    }
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "fetch failed: %s", esp_err_to_name(err));
        ota_body_reset();
        return err;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "GitHub API status %d", status);
        ota_body_reset();
        return ESP_FAIL;
    }
    if (!s_body || s_body_len == 0) {
        ESP_LOGE(TAG, "empty response");
        return ESP_FAIL;
    }
    *out = s_body;
    s_body = NULL;
    return ESP_OK;
}

/* Parse tag_name + the espclaw-ota.bin browser_download_url out of the release JSON. */
static bool ota_parse_release(const char *json, char *tag, size_t tag_sz, char *url, size_t url_sz)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        ESP_LOGE(TAG, "cJSON_Parse failed");
        return false;
    }
    bool found = false;
    cJSON *tag_name = cJSON_GetObjectItem(root, "tag_name");
    if (cJSON_IsString(tag_name) && tag_name->valuestring) {
        strlcpy(tag, tag_name->valuestring, tag_sz);
        cJSON *assets = cJSON_GetObjectItem(root, "assets");
        cJSON *asset = NULL;
        cJSON_ArrayForEach(asset, assets) {
            cJSON *name = cJSON_GetObjectItem(asset, "name");
            if (cJSON_IsString(name) && name->valuestring &&
                strcmp(name->valuestring, CLAW_OTA_ASSET_NAME) == 0) {
                cJSON *dl = cJSON_GetObjectItem(asset, "browser_download_url");
                if (cJSON_IsString(dl) && dl->valuestring) {
                    strlcpy(url, dl->valuestring, url_sz);
                    found = true;
                }
                break;
            }
        }
    }
    cJSON_Delete(root);
    return found;
}

static esp_err_t ota_perform(const char *url)
{
    esp_http_client_config_t http_cfg = {0};
    http_cfg.url = url;
    http_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    http_cfg.user_agent = "esp-claw-ota";
    http_cfg.timeout_ms = 120000;
    http_cfg.buffer_size = 4096;
    http_cfg.buffer_size_tx = 2048;
    http_cfg.keep_alive_enable = false;
    http_cfg.disable_auto_redirect = false;

    esp_https_ota_config_t ota_cfg = {0};
    ota_cfg.http_config = &http_cfg;

    ESP_LOGI(TAG, "starting OTA download: %s", url);
    esp_err_t ret = esp_https_ota(&ota_cfg);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "OTA applied successfully");
    } else {
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static void ota_check_task(void *arg)
{
    (void)arg;

    ota_set_status("checking", NULL, NULL, NULL);

    char *json = NULL;
    esp_err_t err = ota_fetch_release_json(&json);
    if (err != ESP_OK) {
        ota_set_status("error", NULL, NULL, "failed to fetch latest release");
        goto out;
    }

    char tag[32] = {0};
    char url[256] = {0};
    if (!ota_parse_release(json, tag, sizeof(tag), url, sizeof(url))) {
        ota_set_status("error", NULL, NULL, "release has no espclaw-ota.bin asset");
        goto out;
    }

    const char *current = esp_app_get_description()->version;
    if (ota_version_compare(tag, current) <= 0) {
        ESP_LOGI(TAG, "already up to date (current=%s latest=%s)", current, tag);
        ota_set_status("up_to_date", current, tag, NULL);
        goto out;
    }

    ESP_LOGI(TAG, "new version available: %s -> %s", current, tag);
    ota_set_status("downloading", current, tag, NULL);

    err = ota_perform(url);
    if (err != ESP_OK) {
        char emsg[96];
        snprintf(emsg, sizeof(emsg), "download failed: %s", esp_err_to_name(err));
        ota_set_status("error", NULL, NULL, emsg);
        goto out;
    }

    ota_set_status("updated", current, tag, "restarting");
    vTaskDelay(pdMS_TO_TICKS(2500));
    esp_restart();

out:
    free(json);
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_task = NULL;
        xSemaphoreGive(s_lock);
    }
    vTaskDelete(NULL);
}

esp_err_t claw_ota_trigger_check(void)
{
    if (!s_lock) {
        esp_err_t err = claw_ota_init();
        if (err != ESP_OK) {
            return err;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_task != NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    BaseType_t ok = xTaskCreate(ota_check_task, "claw_ota", CLAW_OTA_TASK_STACK, NULL,
                                CLAW_OTA_TASK_PRIO, &s_task);
    xSemaphoreGive(s_lock);
    if (ok != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "xTaskCreate failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Apply an OTA image from an explicit URL (e.g. a phone-hosted file), bypassing
 * the GitHub lookup. Used when the device cannot reach GitHub's download CDN. */
static void ota_apply_url_task(void *arg)
{
    char *url = (char *)arg;

    ESP_LOGI(TAG, "manual OTA from %s", url);
    ota_set_status("downloading", NULL, NULL, NULL);

    esp_err_t err = ota_perform(url);
    if (err != ESP_OK) {
        char emsg[96];
        snprintf(emsg, sizeof(emsg), "download failed: %s", esp_err_to_name(err));
        ota_set_status("error", NULL, NULL, emsg);
    } else {
        ota_set_status("updated", NULL, NULL, "restarting");
        vTaskDelay(pdMS_TO_TICKS(2500));
        esp_restart();
    }

    free(url);
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_task = NULL;
        xSemaphoreGive(s_lock);
    }
    vTaskDelete(NULL);
}

esp_err_t claw_ota_trigger_apply_url(const char *url)
{
    if (!url || url[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        esp_err_t err = claw_ota_init();
        if (err != ESP_OK) {
            return err;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_task != NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    char *copy = strdup(url);
    if (!copy) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    BaseType_t ok = xTaskCreate(ota_apply_url_task, "claw_ota_url", CLAW_OTA_TASK_STACK, copy,
                                CLAW_OTA_TASK_PRIO, &s_task);
    xSemaphoreGive(s_lock);
    if (ok != pdPASS) {
        free(copy);
        s_task = NULL;
        ESP_LOGE(TAG, "xTaskCreate failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}
