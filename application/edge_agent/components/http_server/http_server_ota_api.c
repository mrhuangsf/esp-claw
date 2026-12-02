/*
 * SPDX-FileCopyrightText: 2026 mrhuangsf
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "http_server_priv.h"

#include "claw_ota.h"
#include "esp_log.h"

static const char *TAG = "http_server_ota";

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

esp_err_t http_server_register_ota_routes(httpd_handle_t server)
{
    claw_ota_init();

    const httpd_uri_t handlers[] = {
        { .uri = "/api/ota/check", .method = HTTP_POST, .handler = ota_check_handler },
        // GET alias so the update can be triggered from a phone browser address
        // bar (address-bar navigation can only issue GET).
        { .uri = "/api/ota/check", .method = HTTP_GET, .handler = ota_check_handler },
        { .uri = "/api/ota/status", .method = HTTP_GET, .handler = ota_status_handler },
    };

    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &handlers[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
