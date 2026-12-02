/*
 * SPDX-FileCopyrightText: 2026 mrhuangsf
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file claw_ota.h
 * @brief Over-the-air firmware update for ESP-Claw (phone-triggered via HTTP).
 *
 * The board polls its own GitHub fork's latest release, compares the tag
 * against the running firmware version, and applies the `espclaw-ota.bin`
 * asset when a newer version is available. The image is downloaded with
 * esp_http_client + esp_ota_* so HTTP status, byte progress, and the failing
 * stage are visible through /api/ota/status.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the OTA module (mutex + status buffer).
 *        Idempotent; safe to call once at boot.
 * @return ESP_OK on success.
 */
esp_err_t claw_ota_init(void);

/**
 * @brief Trigger a background OTA check (and update if newer).
 *        Non-blocking — the HTTP request + flash write run in a task.
 * @param insecure When true, TLS certificate verification is skipped for both
 *        the GitHub API lookup and the image download (escape hatch for flaky
 *        certificate chains). Default false.
 * @return ESP_OK if a check was started, ESP_ERR_INVALID_STATE if a check is
 *         already running, ESP_FAIL if the task could not be created.
 */
esp_err_t claw_ota_trigger_check(bool insecure);

/**
 * @brief Apply an OTA image from an explicit URL (http or https), bypassing
 *        the GitHub release lookup. Runs in the background and reboots on
 *        success. Useful when the device cannot reach GitHub's download CDN.
 * @param url Absolute http/https URL of the OTA partition image.
 * @param insecure When true, TLS certificate verification is skipped.
 * @return ESP_OK if started, ESP_ERR_INVALID_STATE if busy, ESP_ERR_INVALID_ARG,
 *         or ESP_FAIL/ESP_ERR_NO_MEM.
 */
esp_err_t claw_ota_trigger_apply_url(const char *url, bool insecure);

/**
 * @brief Whether an OTA check is currently running.
 */
bool claw_ota_is_checking(void);

/**
 * @brief Start a streamed OTA upload into the next update partition.
 *        Use this when the image is pushed to us (e.g. a phone browser file
 *        upload) instead of downloaded from a URL. Writes are streamed, so the
 *        image never has to fit in RAM. Call write/end (or abort) afterwards.
 * @param total_len Declared image size in bytes, or 0 if unknown (progress only).
 * @return ESP_OK when the OTA partition is ready for writes,
 *         ESP_ERR_INVALID_STATE if another OTA is already running,
 *         ESP_ERR_NOT_FOUND if there is no update partition.
 */
esp_err_t claw_ota_upload_begin(size_t total_len);

/**
 * @brief Append a chunk to the in-progress upload. Blocks until written.
 */
esp_err_t claw_ota_upload_write(const void *data, size_t len);

/**
 * @brief Finalize the upload (verify image + select the new boot partition).
 *        Does not reboot; the caller decides when to restart.
 */
esp_err_t claw_ota_upload_end(void);

/**
 * @brief Abort an in-progress upload and discard the written data.
 */
void claw_ota_upload_abort(void);

/**
 * @brief Write the last OTA status as a JSON object into @p buf.
 * @return ESP_OK.
 */
esp_err_t claw_ota_get_status_json(char *buf, size_t buf_size);

#ifdef __cplusplus
}
#endif
