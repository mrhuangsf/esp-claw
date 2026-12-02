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
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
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

#define CLAW_OTA_STATUS_SIZE   1024
#define CLAW_OTA_TASK_STACK    (8 * 1024)
#define CLAW_OTA_TASK_PRIO     5
#define CLAW_OTA_MAX_ATTEMPTS  3
#define CLAW_OTA_RETRY_DELAY_MS 2000
#define CLAW_OTA_DOWNLOAD_BUDGET_MS (5 * 60 * 1000)
#define CLAW_OTA_READ_BUF      4096
#define OTA_MAX_REDIRECTS      5

/* Full OTA status, mirrored into s_status as JSON for /api/ota/status.
 * Only the OTA task writes s_st; the HTTP handler only reads the committed
 * JSON snapshot in s_status, so s_st needs no locking of its own. */
typedef struct {
    char state[24];
    char stage[32];
    char message[128];
    char current[32];
    char latest[32];
    char error[128];
    int  http_status;
    int  bytes_downloaded;
    int  bytes_total;
    int  attempt;
    int  max_attempts;
    bool insecure;
} claw_ota_status_t;

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static char s_status[CLAW_OTA_STATUS_SIZE];
static claw_ota_status_t s_st;

/* Accumulated HTTP body for the release metadata request (single task at a time). */
static char *s_body;
static size_t s_body_len;
static size_t s_body_cap;

static void ota_status_commit(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "state", s_st.state[0] ? s_st.state : "idle");
    if (s_st.stage[0]) {
        cJSON_AddStringToObject(root, "stage", s_st.stage);
    }
    if (s_st.current[0]) {
        cJSON_AddStringToObject(root, "current", s_st.current);
    }
    if (s_st.latest[0]) {
        cJSON_AddStringToObject(root, "latest", s_st.latest);
    }
    if (s_st.message[0]) {
        cJSON_AddStringToObject(root, "message", s_st.message);
    }
    if (s_st.error[0]) {
        cJSON_AddStringToObject(root, "error", s_st.error);
    }
    if (s_st.http_status != 0) {
        cJSON_AddNumberToObject(root, "http_status", s_st.http_status);
    }
    if (s_st.bytes_downloaded != 0 || s_st.bytes_total != 0) {
        cJSON_AddNumberToObject(root, "bytes_downloaded", s_st.bytes_downloaded);
        cJSON_AddNumberToObject(root, "bytes_total", s_st.bytes_total);
    }
    if (s_st.max_attempts != 0) {
        cJSON_AddNumberToObject(root, "attempt", s_st.attempt);
        cJSON_AddNumberToObject(root, "max_attempts", s_st.max_attempts);
    }
    cJSON_AddBoolToObject(root, "insecure", s_st.insecure);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        return;
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    strlcpy(s_status, out, sizeof(s_status));
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    free(out);
}

static void ota_reset_progress(void)
{
    s_st.http_status = 0;
    s_st.bytes_downloaded = 0;
    s_st.bytes_total = 0;
    s_st.error[0] = '\0';
    s_st.stage[0] = '\0';
}

esp_err_t claw_ota_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
        memset(&s_st, 0, sizeof(s_st));
        strlcpy(s_st.state, "idle", sizeof(s_st.state));
        strlcpy(s_status, "{\"state\":\"idle\"}", sizeof(s_status));
        ota_status_commit();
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

/* Fetch the latest release JSON from GitHub. On success *out holds a malloc'd body.
 * Records http_status / error into s_st so /api/ota/status can explain failures. */
static esp_err_t ota_fetch_release_json(bool insecure, char **out)
{
    ota_body_reset();

    esp_http_client_config_t cfg = {0};
    cfg.url = CLAW_OTA_API_URL;
    cfg.user_agent = "esp-claw-ota";
    cfg.timeout_ms = 20000;
    cfg.keep_alive_enable = false;
    cfg.event_handler = ota_http_event;
    cfg.skip_cert_common_name_check = insecure;
    if (!insecure) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "esp_http_client_init failed");
        snprintf(s_st.error, sizeof(s_st.error), "http init failed");
        return ESP_FAIL;
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = 0;
    if (err == ESP_OK) {
        status = esp_http_client_get_status_code(client);
    }
    s_st.http_status = status;
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "fetch failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "fetch: %s", esp_err_to_name(err));
        ota_body_reset();
        return err;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "GitHub API status %d", status);
        snprintf(s_st.error, sizeof(s_st.error), "GitHub API HTTP %d", status);
        ota_body_reset();
        return ESP_FAIL;
    }
    if (!s_body || s_body_len == 0) {
        ESP_LOGE(TAG, "empty response");
        snprintf(s_st.error, sizeof(s_st.error), "empty release response");
        return ESP_FAIL;
    }
    s_st.error[0] = '\0';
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

/* Download an OTA image with esp_http_client + esp_ota_* so we can observe the
 * HTTP status, downloaded byte count, and the exact stage where a failure
 * occurs. Follows GitHub's 302 redirect to the Azure CDN automatically. */
static esp_err_t ota_download_image(const char *url, bool insecure)
{
    s_st.insecure = insecure;
    s_st.stage[0] = '\0';
    s_st.http_status = 0;
    s_st.bytes_downloaded = 0;
    s_st.bytes_total = 0;
    s_st.error[0] = '\0';

    esp_http_client_config_t cfg = {0};
    cfg.url = url;
    cfg.user_agent = "esp-claw-ota";
    cfg.timeout_ms = 120000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    cfg.keep_alive_enable = false;
    cfg.disable_auto_redirect = false;
    cfg.skip_cert_common_name_check = insecure;
    if (!insecure) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "esp_http_client_init failed");
        snprintf(s_st.error, sizeof(s_st.error), "http init failed");
        s_st.stage[0] = '\0';
        strlcpy(s_st.stage, "http_init", sizeof(s_st.stage));
        ota_status_commit();
        return ESP_FAIL;
    }

    /* open + fetch_headers with manual 30x redirect following.
     * esp_http_client's built-in auto-redirect (esp_http_check_response)
     * only fires inside esp_http_client_perform(); it is never called when we
     * use the open() + fetch_headers() stepwise path, so GitHub's 302 to S3
     * was passed through verbatim. */
    int64_t content_len = 0;
    int redirect_count = 0;
    esp_err_t err = ESP_OK;

    while (1) {
        strlcpy(s_st.stage, "http_open", sizeof(s_st.stage));
        ota_status_commit();
        err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "http open failed: %s", esp_err_to_name(err));
            snprintf(s_st.error, sizeof(s_st.error), "open: %s", esp_err_to_name(err));
            ota_status_commit();
            esp_http_client_cleanup(client);
            return err;
        }

        strlcpy(s_st.stage, "fetch_headers", sizeof(s_st.stage));
        content_len = esp_http_client_fetch_headers(client);
        s_st.http_status = esp_http_client_get_status_code(client);
        ota_status_commit();

        /* Success — break out and proceed to OTA write loop. */
        if (s_st.http_status >= 200 && s_st.http_status < 300) {
            break;
        }

        /* 3xx redirect — follow it manually. */
        if (s_st.http_status >= 300 && s_st.http_status < 400) {
            if (redirect_count >= OTA_MAX_REDIRECTS) {
                ESP_LOGE(TAG, "too many redirects (%d)", redirect_count);
                snprintf(s_st.error, sizeof(s_st.error), "too many redirects (%d)", redirect_count);
                ota_status_commit();
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return ESP_ERR_HTTP_MAX_REDIRECT;
            }
            /* esp_http_client_get_header() only reads *request* headers, so it
             * can never see the response's Location. The parser stores the
             * response Location internally; esp_http_client_set_redirection()
             * is the public API that consumes it and swaps the URL in place.
             * It must be called before open() (which clears the field). */
            err = esp_http_client_set_redirection(client);
            esp_http_client_close(client);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "HTTP %d but no usable Location header", s_st.http_status);
                snprintf(s_st.error, sizeof(s_st.error), "HTTP %d no Location", s_st.http_status);
                ota_status_commit();
                esp_http_client_cleanup(client);
                return ESP_FAIL;
            }
            ESP_LOGI(TAG, "redirect #%d (%d) followed", redirect_count + 1, s_st.http_status);
            redirect_count++;
            continue;
        }

        /* Non-success non-redirect — surface directly. */
        ESP_LOGE(TAG, "download HTTP status %d", s_st.http_status);
        snprintf(s_st.error, sizeof(s_st.error), "HTTP %d", s_st.http_status);
        ota_status_commit();
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    if (content_len > 0) {
        s_st.bytes_total = content_len;
    }

    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        ESP_LOGE(TAG, "no OTA update partition");
        snprintf(s_st.error, sizeof(s_st.error), "no OTA partition");
        strlcpy(s_st.stage, "no_partition", sizeof(s_st.stage));
        ota_status_commit();
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    strlcpy(s_st.stage, "ota_begin", sizeof(s_st.stage));
    ota_status_commit();
    esp_ota_handle_t ota = 0;
    err = esp_ota_begin(part, OTA_SIZE_UNKNOWN, &ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "begin: %s", esp_err_to_name(err));
        ota_status_commit();
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return err;
    }

    strlcpy(s_st.stage, "download", sizeof(s_st.stage));
    ota_status_commit();

    char *buf = malloc(CLAW_OTA_READ_BUF);
    if (!buf) {
        esp_ota_abort(ota);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }

    int total_read = 0;
    bool ok = true;
    uint32_t t0 = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t last_commit = t0;
    while (1) {
        int r = esp_http_client_read(client, buf, CLAW_OTA_READ_BUF);
        if (r < 0) {
            ESP_LOGE(TAG, "http read error");
            snprintf(s_st.error, sizeof(s_st.error), "read error");
            ok = false;
            break;
        }
        if (r > 0) {
            err = esp_ota_write(ota, buf, r);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "ota write failed: %s", esp_err_to_name(err));
                snprintf(s_st.error, sizeof(s_st.error), "write: %s", esp_err_to_name(err));
                ok = false;
                break;
            }
            total_read += r;
            s_st.bytes_downloaded = total_read;
            uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
            if (now - last_commit > 1000) {
                last_commit = now;
                ota_status_commit();
            }
        }
        if (esp_http_client_is_complete_data_received(client)) {
            break;
        }
        uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if (now - t0 > CLAW_OTA_DOWNLOAD_BUDGET_MS) {
            snprintf(s_st.error, sizeof(s_st.error), "download budget exceeded (%d/%d)",
                     total_read, s_st.bytes_total);
            ok = false;
            break;
        }
    }
    free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!ok) {
        strlcpy(s_st.stage, "download", sizeof(s_st.stage));
        ota_status_commit();
        esp_ota_abort(ota);
        return ESP_FAIL;
    }

    if (s_st.bytes_total > 0 && total_read != s_st.bytes_total) {
        ESP_LOGE(TAG, "incomplete download %d/%d", total_read, s_st.bytes_total);
        snprintf(s_st.error, sizeof(s_st.error), "incomplete %d/%d", total_read, s_st.bytes_total);
        strlcpy(s_st.stage, "incomplete", sizeof(s_st.stage));
        ota_status_commit();
        esp_ota_abort(ota);
        return ESP_FAIL;
    }

    strlcpy(s_st.stage, "verify", sizeof(s_st.stage));
    ota_status_commit();
    err = esp_ota_end(ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "verify: %s", esp_err_to_name(err));
        ota_status_commit();
        return err;
    }

    err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set boot partition failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "set_boot: %s", esp_err_to_name(err));
        ota_status_commit();
        return err;
    }

    strlcpy(s_st.stage, "applied", sizeof(s_st.stage));
    s_st.bytes_downloaded = total_read;
    ota_status_commit();
    return ESP_OK;
}

typedef struct {
    char *url;       /* NULL for the GitHub-lookup path */
    bool  insecure;
} ota_task_arg_t;

/* Streamed upload state (browser pushes the image to us). Only the HTTP
 * handler thread touches these; s_lock guards cross-task busy checks. */
static esp_ota_handle_t s_upload_ota;
static const esp_partition_t *s_upload_part;
static bool s_uploading;
static size_t s_upload_received;
static uint32_t s_upload_last_commit;

esp_err_t claw_ota_upload_begin(size_t total_len)
{
    if (!s_lock) {
        esp_err_t err = claw_ota_init();
        if (err != ESP_OK) {
            return err;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = (s_task != NULL) || s_uploading;
    if (!busy) {
        s_uploading = true; /* reserve before releasing the lock */
    }
    xSemaphoreGive(s_lock);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }

    s_upload_part = esp_ota_get_next_update_partition(NULL);
    if (!s_upload_part) {
        ESP_LOGE(TAG, "upload: no OTA update partition");
        ota_reset_progress();
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        strlcpy(s_st.stage, "no_partition", sizeof(s_st.stage));
        strlcpy(s_st.error, "no OTA partition", sizeof(s_st.error));
        ota_status_commit();
        s_uploading = false;
        return ESP_ERR_NOT_FOUND;
    }

    ota_reset_progress();
    strlcpy(s_st.state, "uploading", sizeof(s_st.state));
    strlcpy(s_st.stage, "upload_begin", sizeof(s_st.stage));
    strlcpy(s_st.current, esp_app_get_description()->version, sizeof(s_st.current));
    s_st.bytes_total = (int)total_len;
    s_st.attempt = 0;
    s_st.max_attempts = 0;
    s_st.insecure = false;
    s_st.message[0] = '\0';
    ota_status_commit();

    esp_err_t err = esp_ota_begin(s_upload_part, OTA_SIZE_UNKNOWN, &s_upload_ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "upload: esp_ota_begin failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "begin: %s", esp_err_to_name(err));
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        ota_status_commit();
        s_uploading = false;
        return err;
    }

    s_upload_received = 0;
    s_upload_last_commit = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    const esp_partition_t *running = esp_ota_get_running_partition();
    ESP_LOGI(TAG, "upload target=%s@0x%lx running=%s",
             s_upload_part->label, (unsigned long)s_upload_part->address,
             running ? running->label : "?");
    return ESP_OK;
}

esp_err_t claw_ota_upload_write(const void *data, size_t len)
{
    if (!data || len == 0) {
        return ESP_OK;
    }
    if (!s_uploading) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Sanity-check the image header on the first chunk: a wrong-chip app image
     * (e.g. an ESP32-C3 build) still passes esp_ota_end's checksum check but
     * can never boot here, so reject it before it becomes the boot slot. */
    if (s_upload_received == 0 && len >= 14) {
        const uint8_t *hdr = (const uint8_t *)data;
        uint16_t chip_id = (uint16_t)hdr[12] | ((uint16_t)hdr[13] << 8);
        if (hdr[0] != ESP_IMAGE_HEADER_MAGIC || chip_id != ESP_CHIP_ID_ESP32S3) {
            ESP_LOGE(TAG, "upload: not an ESP32-S3 app image (magic=0x%02X chip=0x%04X)",
                     hdr[0], chip_id);
            snprintf(s_st.error, sizeof(s_st.error),
                     "not an ESP32-S3 image (magic=0x%02X chip=0x%04X)", hdr[0], chip_id);
            ota_status_commit();
            return ESP_ERR_INVALID_ARG;
        }
        ESP_LOGI(TAG, "upload image: magic=0x%02X chip=0x%04X", hdr[0], chip_id);
    }

    esp_err_t err = esp_ota_write(s_upload_ota, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "upload: esp_ota_write failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "write: %s", esp_err_to_name(err));
        strlcpy(s_st.stage, "upload_write", sizeof(s_st.stage));
        ota_status_commit();
        return err;
    }

    s_upload_received += len;
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (now - s_upload_last_commit > 500) {
        s_upload_last_commit = now;
        strlcpy(s_st.stage, "upload_write", sizeof(s_st.stage));
        s_st.bytes_downloaded = (int)s_upload_received;
        ota_status_commit();
    }
    return ESP_OK;
}

esp_err_t claw_ota_upload_end(void)
{
    if (!s_uploading) {
        return ESP_ERR_INVALID_STATE;
    }

    strlcpy(s_st.stage, "verify", sizeof(s_st.stage));
    s_st.bytes_downloaded = (int)s_upload_received;
    ota_status_commit();

    esp_err_t err = esp_ota_end(s_upload_ota);
    s_uploading = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "upload: esp_ota_end failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "verify: %s", esp_err_to_name(err));
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        ota_status_commit();
        return err;
    }

    err = esp_ota_set_boot_partition(s_upload_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "upload: set boot partition failed: %s", esp_err_to_name(err));
        snprintf(s_st.error, sizeof(s_st.error), "set_boot: %s", esp_err_to_name(err));
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        ota_status_commit();
        return err;
    }

    strlcpy(s_st.state, "updated", sizeof(s_st.state));
    strlcpy(s_st.stage, "applied", sizeof(s_st.stage));
    snprintf(s_st.message, sizeof(s_st.message), "restarting");
    ESP_LOGI(TAG, "upload done: %u bytes written to %s",
             (unsigned)s_upload_received, s_upload_part->label);
    ota_status_commit();
    return ESP_OK;
}

void claw_ota_upload_abort(void)
{
    if (!s_uploading) {
        return;
    }
    esp_ota_abort(s_upload_ota);
    s_uploading = false;
    strlcpy(s_st.state, "error", sizeof(s_st.state));
    if (!s_st.error[0]) {
        snprintf(s_st.error, sizeof(s_st.error), "upload aborted");
    }
    ota_status_commit();
}

static void ota_task_finish(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_task = NULL;
        xSemaphoreGive(s_lock);
    }
    vTaskDelete(NULL);
}

/* Run ota_download_image with retry; returns ESP_OK only on a successful apply. */
static esp_err_t ota_download_with_retry(const char *url, bool insecure)
{
    s_st.max_attempts = CLAW_OTA_MAX_ATTEMPTS;
    for (s_st.attempt = 1; s_st.attempt <= CLAW_OTA_MAX_ATTEMPTS; s_st.attempt++) {
        strlcpy(s_st.state, "downloading", sizeof(s_st.state));
        ota_reset_progress();
        ota_status_commit();

        ESP_LOGI(TAG, "OTA download attempt %d/%d: %s", s_st.attempt, CLAW_OTA_MAX_ATTEMPTS, url);
        esp_err_t err = ota_download_image(url, insecure);
        if (err == ESP_OK) {
            return ESP_OK;
        }
        if (s_st.attempt < CLAW_OTA_MAX_ATTEMPTS) {
            ESP_LOGW(TAG, "attempt %d failed (%s), retrying in %d ms",
                     s_st.attempt, s_st.error[0] ? s_st.error : esp_err_to_name(err),
                     CLAW_OTA_RETRY_DELAY_MS);
            snprintf(s_st.message, sizeof(s_st.message),
                     "attempt %d failed, retrying", s_st.attempt);
            ota_status_commit();
            vTaskDelay(pdMS_TO_TICKS(CLAW_OTA_RETRY_DELAY_MS));
        }
    }
    return ESP_FAIL;
}

static void ota_check_task(void *arg)
{
    ota_task_arg_t *targ = (ota_task_arg_t *)arg;
    bool insecure = targ ? targ->insecure : false;
    free(targ);

    strlcpy(s_st.state, "checking", sizeof(s_st.state));
    ota_reset_progress();
    s_st.message[0] = '\0';
    strlcpy(s_st.stage, "fetch_release", sizeof(s_st.stage));
    ota_status_commit();

    char *json = NULL;
    esp_err_t err = ota_fetch_release_json(insecure, &json);
    if (err != ESP_OK) {
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        if (!s_st.message[0]) {
            snprintf(s_st.message, sizeof(s_st.message), "failed to fetch latest release");
        }
        ota_status_commit();
        goto out;
    }

    char tag[32] = {0};
    char url[512] = {0};
    if (!ota_parse_release(json, tag, sizeof(tag), url, sizeof(url))) {
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        strlcpy(s_st.stage, "parse", sizeof(s_st.stage));
        snprintf(s_st.message, sizeof(s_st.message), "release has no %s asset", CLAW_OTA_ASSET_NAME);
        ota_status_commit();
        goto out;
    }
    strlcpy(s_st.latest, tag, sizeof(s_st.latest));

    const char *current = esp_app_get_description()->version;
    strlcpy(s_st.current, current, sizeof(s_st.current));
    if (ota_version_compare(tag, current) <= 0) {
        ESP_LOGI(TAG, "already up to date (current=%s latest=%s)", current, tag);
        strlcpy(s_st.state, "up_to_date", sizeof(s_st.state));
        s_st.stage[0] = '\0';
        s_st.message[0] = '\0';
        ota_status_commit();
        goto out;
    }

    ESP_LOGI(TAG, "new version available: %s -> %s", current, tag);
    err = ota_download_with_retry(url, insecure);
    if (err != ESP_OK) {
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        snprintf(s_st.message, sizeof(s_st.message), "download failed after %d attempts",
                 CLAW_OTA_MAX_ATTEMPTS);
        ota_status_commit();
        goto out;
    }

    strlcpy(s_st.state, "updated", sizeof(s_st.state));
    snprintf(s_st.message, sizeof(s_st.message), "restarting");
    ota_status_commit();
    vTaskDelay(pdMS_TO_TICKS(2500));
    esp_restart();

out:
    free(json);
    ota_task_finish();
}

esp_err_t claw_ota_trigger_check(bool insecure)
{
    if (!s_lock) {
        esp_err_t err = claw_ota_init();
        if (err != ESP_OK) {
            return err;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_task != NULL || s_uploading) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    ota_task_arg_t *arg = calloc(1, sizeof(ota_task_arg_t));
    if (!arg) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    arg->url = NULL;
    arg->insecure = insecure;
    BaseType_t ok = xTaskCreate(ota_check_task, "claw_ota", CLAW_OTA_TASK_STACK, arg,
                                CLAW_OTA_TASK_PRIO, &s_task);
    xSemaphoreGive(s_lock);
    if (ok != pdPASS) {
        free(arg);
        s_task = NULL;
        ESP_LOGE(TAG, "xTaskCreate failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void ota_apply_url_task(void *arg)
{
    ota_task_arg_t *targ = (ota_task_arg_t *)arg;
    char *url = targ ? targ->url : NULL;
    bool insecure = targ ? targ->insecure : false;
    free(targ);

    if (!url) {
        ota_task_finish();
        return;
    }
    ESP_LOGI(TAG, "manual OTA from %s (insecure=%d)", url, insecure);

    strlcpy(s_st.state, "downloading", sizeof(s_st.state));
    ota_reset_progress();
    s_st.message[0] = '\0';
    ota_status_commit();

    esp_err_t err = ota_download_with_retry(url, insecure);
    if (err != ESP_OK) {
        strlcpy(s_st.state, "error", sizeof(s_st.state));
        snprintf(s_st.message, sizeof(s_st.message), "download failed after %d attempts",
                 CLAW_OTA_MAX_ATTEMPTS);
        ota_status_commit();
    } else {
        strlcpy(s_st.state, "updated", sizeof(s_st.state));
        snprintf(s_st.message, sizeof(s_st.message), "restarting");
        ota_status_commit();
        vTaskDelay(pdMS_TO_TICKS(2500));
        esp_restart();
    }

    free(url);
    ota_task_finish();
}

esp_err_t claw_ota_trigger_apply_url(const char *url, bool insecure)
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
    if (s_task != NULL || s_uploading) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    ota_task_arg_t *arg = calloc(1, sizeof(ota_task_arg_t));
    if (!arg) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    arg->url = strdup(url);
    arg->insecure = insecure;
    if (!arg->url) {
        free(arg);
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    BaseType_t ok = xTaskCreate(ota_apply_url_task, "claw_ota_url", CLAW_OTA_TASK_STACK, arg,
                                CLAW_OTA_TASK_PRIO, &s_task);
    xSemaphoreGive(s_lock);
    if (ok != pdPASS) {
        free(arg->url);
        free(arg);
        s_task = NULL;
        ESP_LOGE(TAG, "xTaskCreate failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}
