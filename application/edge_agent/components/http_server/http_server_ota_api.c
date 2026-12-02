/*
 * SPDX-FileCopyrightText: 2026 mrhuangsf
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "http_server_priv.h"

#include <stdlib.h>
#include <string.h>

#include "claw_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "http_server_ota";

#define OTA_UPLOAD_BOUNDARY_MAX       72
#define OTA_UPLOAD_MARKER_MAX         (OTA_UPLOAD_BOUNDARY_MAX + 8)
#define OTA_UPLOAD_PART_HEADER_MAX    1024
#define OTA_UPLOAD_RESTART_DELAY_MS   1500

static const char OTA_UPLOAD_PAGE[] =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>固件上传升级</title><style>"
    "body{font-family:system-ui,sans-serif;max-width:560px;margin:32px auto;padding:0 16px;color:#222}"
    "h2{font-size:20px}.card{border:1px solid #ddd;border-radius:12px;padding:20px}"
    "input[type=file]{display:block;margin:16px 0;width:100%}"
    "button{background:#c0392b;color:#fff;border:0;border-radius:8px;padding:12px 20px;font-size:16px}"
    "button:disabled{background:#999}.tip{color:#777;font-size:13px;line-height:1.6}"
    "</style></head><body><h2>固件上传升级</h2><div class=\"card\">"
    "<form id=\"f\" method=\"post\" action=\"/api/ota/upload\" enctype=\"multipart/form-data\">"
    "<input type=\"file\" name=\"firmware\" accept=\".bin\" required>"
    "<button type=\"submit\" id=\"b\">上传并升级</button></form>"
    "<p class=\"tip\">只能上传 OTA 应用镜像（espclaw-ota.bin，约 3MB），不是 16MB 整片合并包。"
    "上传完成后设备会自动重启。<br>升级进度可通过 "
    "<a href=\"/api/ota/status\">/api/ota/status</a> 查看。</p>"
    "</div><script>document.getElementById('f').addEventListener('submit',function(){"
    "var b=document.getElementById('b');b.disabled=true;b.textContent='上传中…';});</script>"
    "</body></html>";

static esp_err_t ota_check_handler(httpd_req_t *req)
{
    esp_err_t err;
    char url[1536];
    char insecure_buf[8] = {0};
    bool insecure = false;

    // ?insecure=1 skips TLS certificate verification (escape hatch for flaky
    // GitHub/Azure certificate chains).
    if (http_server_query_get(req, "insecure", insecure_buf, sizeof(insecure_buf)) == ESP_OK &&
        insecure_buf[0]) {
        char c = insecure_buf[0];
        if (c == '1' || c == 't' || c == 'T') {
            insecure = true;
        }
    }

    // ?url=... applies that image directly (e.g. a phone-hosted file); otherwise
    // look up the latest GitHub release.
    if (http_server_query_get(req, "url", url, sizeof(url)) == ESP_OK && url[0]) {
        err = claw_ota_trigger_apply_url(url, insecure);
    } else {
        err = claw_ota_trigger_check(insecure);
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    if (err == ESP_OK) {
        cJSON_AddBoolToObject(root, "ok", true);
        http_server_json_add_string(root, "message", "OTA check started");
        ESP_LOGI(TAG, "OTA check triggered via HTTP");
    } else if (err == ESP_ERR_INVALID_STATE) {
        cJSON_AddBoolToObject(root, "ok", false);
        http_server_json_add_string(root, "message", "OTA check already in progress");
    } else {
        cJSON_AddBoolToObject(root, "ok", false);
        http_server_json_add_string(root, "message", "failed to start OTA check");
    }
    return http_server_send_json_response(req, root);
}

static esp_err_t ota_status_handler(httpd_req_t *req)
{
    char buf[1024];
    claw_ota_get_status_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

/* ---------------- Streamed upload (phone browser pushes the .bin) ---------------- */

typedef struct {
    bool multipart;
    bool in_data;       /* multipart part headers already skipped */
    bool done;          /* closing boundary consumed */
    size_t marker_len;  /* strlen("\r\n--" + boundary) */
    char marker[OTA_UPLOAD_MARKER_MAX];
    char boundary[OTA_UPLOAD_BOUNDARY_MAX];
    char content_type[160];
    char message[96];
    char *buf;          /* staging area: one scratch chunk + a marker tail */
    size_t buf_cap;
    size_t buf_len;
} ota_upload_state_t;

static const char *ota_find_bytes(const char *hay, size_t hay_len, const char *needle, size_t needle_len)
{
    if (needle_len == 0 || hay_len < needle_len) {
        return NULL;
    }
    for (size_t i = 0; i + needle_len <= hay_len; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

static bool ota_extract_boundary(const char *content_type, char *out, size_t out_size)
{
    const char *p = strstr(content_type, "boundary=");
    if (!p) {
        return false;
    }
    p += strlen("boundary=");
    const char *end;
    if (*p == '"') {
        p++;
        end = strchr(p, '"');
        if (!end) {
            return false;
        }
    } else {
        end = p + strcspn(p, ";, \r\n");
    }
    size_t len = (size_t)(end - p);
    if (len == 0 || len >= out_size) {
        return false;
    }
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

/* Feed the staging buffer to the OTA writer. Withholds the last marker_len-1
 * bytes so a boundary split across two recv chunks is still detected. */
static esp_err_t ota_upload_process(ota_upload_state_t *st)
{
    if (st->done) {
        st->buf_len = 0;
        return ESP_OK;
    }

    if (!st->in_data) {
        if (!st->multipart) {
            st->in_data = true;
        } else {
            const char *sep = ota_find_bytes(st->buf, st->buf_len, "\r\n\r\n", 4);
            if (!sep) {
                if (st->buf_len > OTA_UPLOAD_PART_HEADER_MAX) {
                    ESP_LOGE(TAG, "multipart part headers too large");
                    return ESP_ERR_INVALID_RESPONSE;
                }
                return ESP_OK; /* need more data */
            }
            size_t skip = (size_t)(sep - st->buf) + 4;
            memmove(st->buf, sep + 4, st->buf_len - skip);
            st->buf_len -= skip;
            st->in_data = true;
            if (st->buf_len == 0) {
                return ESP_OK;
            }
        }
    }

    if (!st->multipart) {
        esp_err_t err = claw_ota_upload_write(st->buf, st->buf_len);
        st->buf_len = 0;
        return err;
    }

    const char *marker = ota_find_bytes(st->buf, st->buf_len, st->marker, st->marker_len);
    if (marker) {
        size_t data_len = (size_t)(marker - st->buf);
        if (data_len > 0) {
            esp_err_t err = claw_ota_upload_write(st->buf, data_len);
            if (err != ESP_OK) {
                return err;
            }
        }
        st->done = true;
        st->buf_len = 0;
        return ESP_OK;
    }

    if (st->buf_len > st->marker_len) {
        size_t keep = st->marker_len - 1;
        size_t write_len = st->buf_len - keep;
        esp_err_t err = claw_ota_upload_write(st->buf, write_len);
        if (err != ESP_OK) {
            return err;
        }
        memmove(st->buf, st->buf + write_len, keep);
        st->buf_len = keep;
    }
    return ESP_OK;
}

static esp_err_t ota_upload_fail(httpd_req_t *req, const char *status, const char *message)
{
    claw_ota_upload_abort();

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON_AddBoolToObject(root, "ok", false);
    http_server_json_add_string(root, "message", message);
    httpd_resp_set_status(req, status);
    return http_server_send_json_response(req, root);
}

static esp_err_t ota_upload_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, OTA_UPLOAD_PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t ota_upload_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        return ota_upload_fail(req, "411 Length Required", "Content-Length required");
    }
    if (req->content_len > HTTP_SERVER_UPLOAD_MAX_SIZE) {
        return ota_upload_fail(req, "413 Payload Too Large", "image too large");
    }

    ota_upload_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }
    st->buf_cap = HTTP_SERVER_SCRATCH_SIZE + OTA_UPLOAD_MARKER_MAX + 16;
    st->buf = malloc(st->buf_cap);
    if (!st->buf) {
        free(st);
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    if (httpd_req_get_hdr_value_str(req, "Content-Type", st->content_type, sizeof(st->content_type)) == ESP_OK &&
        strstr(st->content_type, "multipart/form-data") != NULL) {
        if (!ota_extract_boundary(st->content_type, st->boundary, sizeof(st->boundary))) {
            free(st->buf);
            free(st);
            return ota_upload_fail(req, "400 Bad Request", "invalid multipart boundary");
        }
        snprintf(st->marker, sizeof(st->marker), "\r\n--%s", st->boundary);
        st->marker_len = strlen(st->marker);
        st->multipart = true;
    }
    if (claw_ota_upload_begin((size_t)req->content_len) != ESP_OK) {
        free(st->buf);
        free(st);
        return ota_upload_fail(req, "409 Conflict", "another OTA is already running");
    }

    ESP_LOGI(TAG, "OTA upload started: %d bytes multipart=%d", (int)req->content_len, st->multipart);

    esp_err_t err = ESP_OK;
    size_t remaining = (size_t)req->content_len;
    while (remaining > 0) {
        size_t want = remaining > HTTP_SERVER_SCRATCH_SIZE ? HTTP_SERVER_SCRATCH_SIZE : remaining;
        if (st->buf_len + want > st->buf_cap) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        int received = httpd_req_recv(req, st->buf + st->buf_len, want);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            err = ESP_FAIL;
            break;
        }
        st->buf_len += (size_t)received;
        remaining -= (size_t)received;
        err = ota_upload_process(st);
        if (err != ESP_OK) {
            break;
        }
    }

    if (err == ESP_OK && st->multipart && !st->done) {
        err = ESP_ERR_INVALID_STATE; /* closing boundary never arrived */
    }
    if (err == ESP_OK) {
        err = claw_ota_upload_end();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA upload failed: %s", esp_err_to_name(err));
        snprintf(st->message, sizeof(st->message), "upload failed: %s", esp_err_to_name(err));
        free(st->buf);
        esp_err_t fail_err = ota_upload_fail(req, "500 Internal Server Error", st->message);
        free(st);
        return fail_err;
    }

    ESP_LOGI(TAG, "OTA upload applied (%d bytes), restarting", (int)req->content_len);
    free(st->buf);
    free(st);

    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddBoolToObject(root, "ok", true);
        http_server_json_add_string(root, "message", "firmware applied, restarting");
        http_server_send_json_response(req, root);
    } else {
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "OK, restarting");
    }

    vTaskDelay(pdMS_TO_TICKS(OTA_UPLOAD_RESTART_DELAY_MS));
    esp_restart();
    return ESP_OK;
}

esp_err_t http_server_register_ota_routes(httpd_handle_t server)
{
    claw_ota_init();

    const httpd_uri_t handlers[] = {
        { .uri = "/api/ota/check", .method = HTTP_POST, .handler = ota_check_handler },
        // GET alias so the update can be triggered from a phone browser address
        // bar (address-bar navigation can only issue GET).
        { .uri = "/api/ota/check", .method = HTTP_GET, .handler = ota_check_handler },
        { .uri = "/api/ota/status", .method = HTTP_GET, .handler = ota_status_handler },
        // Browser file-upload OTA: GET serves the picker page, POST receives the
        // raw/multipart image and streams it straight into the OTA partition.
        { .uri = "/api/ota/upload", .method = HTTP_GET, .handler = ota_upload_page_handler },
        { .uri = "/api/ota/upload", .method = HTTP_POST, .handler = ota_upload_post_handler },
    };

    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &handlers[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
