#include "phone_ota.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "camera_http.h"
#include "camera_media.h"
#include "file_manager_http.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "internal_storage.h"
#include "op_guard.h"
#include "sd_storage.h"

static const char *TAG = "phone_ota";
static const int64_t UPLOAD_TIMEOUT_US = 3 * 60 * 1000000LL;
enum { UPLOAD_BUFFER_SIZE = 4096 };

extern const char ota_page_start[] asm("_binary_ota_page_html_start");
extern const char web_ui_start[] asm("_binary_web_ui_css_start");

static httpd_handle_t server;
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static bool ready;
static bool uploading;

bool phone_ota_is_uploading(void)
{
    portENTER_CRITICAL(&state_lock);
    const bool active = uploading;
    portEXIT_CRITICAL(&state_lock);
    return active;
}

#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
static const int64_t CODE_LIFETIME_US = 5 * 60 * 1000000LL;
static int64_t code_expires_at;
static char active_code[PHONE_OTA_CODE_LENGTH + 1];

esp_err_t phone_ota_arm(char code[PHONE_OTA_CODE_LENGTH + 1])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t random[PHONE_OTA_CODE_LENGTH / 2];
    esp_fill_random(random, sizeof(random));
    for (size_t i = 0; i < sizeof(random); ++i) {
        code[2 * i] = hex[random[i] >> 4];
        code[2 * i + 1] = hex[random[i] & 0xf];
    }
    code[PHONE_OTA_CODE_LENGTH] = '\0';

    const int64_t expires_at = esp_timer_get_time() + CODE_LIFETIME_US;
    portENTER_CRITICAL(&state_lock);
    const bool can_arm = ready && !uploading;
    if (can_arm) {
        memcpy(active_code, code, sizeof(active_code));
        code_expires_at = expires_at;
    }
    portEXIT_CRITICAL(&state_lock);
    return can_arm ? ESP_OK : ESP_ERR_INVALID_STATE;
}
#endif

static esp_err_t show_styles(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/css; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_sendstr(req, web_ui_start);
}

static esp_err_t show_page(httpd_req_t *req)
{
    static const char marker[] = "{{require-code}}";
#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
    static const char code_mode[] = "yes";
#else
    static const char code_mode[] = "no";
#endif
    const char *mode = strstr(ota_page_start, marker);
    if (!mode) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA page is unavailable.");
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    static const char hex[] = "0123456789abcdef";
    const esp_app_desc_t *app = esp_app_get_description();
    char build_hash[2 * sizeof(app->app_elf_sha256) + 1];
    for (size_t i = 0; i < sizeof(app->app_elf_sha256); ++i) {
        build_hash[2 * i] = hex[app->app_elf_sha256[i] >> 4];
        build_hash[2 * i + 1] = hex[app->app_elf_sha256[i] & 0xf];
    }
    build_hash[sizeof(build_hash) - 1] = '\0';
    httpd_resp_set_hdr(req, "X-Firmware-SHA256", build_hash);
    if (httpd_resp_send_chunk(req, ota_page_start, mode - ota_page_start) != ESP_OK ||
            httpd_resp_sendstr_chunk(req, code_mode) != ESP_OK ||
            httpd_resp_sendstr_chunk(req, mode + sizeof(marker) - 1) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t reject_upload(httpd_req_t *req, httpd_err_code_t status, const char *message)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send_err(req, status, message);
    // Closing the session skips draining a rejected or incomplete upload.
    return ESP_FAIL;
}

static esp_err_t receive_firmware(httpd_req_t *req, const esp_partition_t *target)
{
    char *buffer = heap_caps_malloc(UPLOAD_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) {
        return ESP_ERR_NO_MEM;
    }

    esp_ota_handle_t handle;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err == ESP_OK) {
        size_t remaining = req->content_len;
        const int64_t deadline = esp_timer_get_time() + UPLOAD_TIMEOUT_US;
        while (remaining > 0 && err == ESP_OK) {
            const size_t chunk = remaining < UPLOAD_BUFFER_SIZE ? remaining : UPLOAD_BUFFER_SIZE;
            const int received = httpd_req_recv(req, buffer, chunk);
            if (received == HTTPD_SOCK_ERR_TIMEOUT || esp_timer_get_time() >= deadline) {
                err = ESP_ERR_TIMEOUT;
            } else if (received <= 0) {
                err = ESP_FAIL;
            } else {
                err = esp_ota_write(handle, buffer, received);
                remaining -= received;
            }
        }
        if (err == ESP_OK) {
            err = esp_ota_end(handle);
        } else {
            esp_ota_abort(handle);
        }
    }
    free(buffer);
    if (err != ESP_OK) {
        return err;
    }

    esp_app_desc_t uploaded;
    err = esp_ota_get_partition_description(target, &uploaded);
    if (err != ESP_OK) {
        return err;
    }
    if (strncmp(uploaded.project_name, esp_app_get_description()->project_name,
                sizeof(uploaded.project_name)) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ota_set_boot_partition(target);
}

static esp_err_t reject_busy_op(httpd_req_t *req, op_guard_t blocker)
{
    char message[96];
    snprintf(message, sizeof(message), "Wait for %s to finish before updating.", op_guard_name_en(blocker));
    return reject_upload(req, HTTPD_400_BAD_REQUEST, message);
}

static esp_err_t upload_firmware(httpd_req_t *req)
{
    if (camera_media_is_busy()) {
        return reject_upload(req, HTTPD_400_BAD_REQUEST, "Stop camera recording and wait for photo saving before updating.");
    }
    char content_type[sizeof("application/octet-stream")];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
            strcmp(content_type, "application/octet-stream") != 0) {
        return reject_upload(req, HTTPD_400_BAD_REQUEST, "Send the app binary as application/octet-stream.");
    }

#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
    char code[PHONE_OTA_CODE_LENGTH + 1];
    if (httpd_req_get_hdr_value_str(req, "X-OTA-Code", code, sizeof(code)) != ESP_OK ||
            strlen(code) != PHONE_OTA_CODE_LENGTH) {
        return reject_upload(req, HTTPD_403_FORBIDDEN, "Enter the code from the device screen.");
    }
#endif

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target || target == esp_ota_get_running_partition()) {
        return reject_upload(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No inactive OTA partition.");
    }
    if (req->content_len == 0 || req->content_len > target->size) {
        return reject_upload(req, HTTPD_413_CONTENT_TOO_LARGE, "Select an app binary that fits the OTA slot.");
    }

    op_guard_t blocker = OP_GUARD_COUNT;
    if (!op_guard_try_acquire(OP_GUARD_OTA, &blocker)) {
        return reject_busy_op(req, blocker);
    }

#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    const bool authorized = ready && !uploading && now < code_expires_at &&
                            memcmp(code, active_code, PHONE_OTA_CODE_LENGTH) == 0;
    if (authorized) {
        code_expires_at = 0;
        uploading = true;
    }
    portEXIT_CRITICAL(&state_lock);
    if (!authorized) {
        op_guard_release(OP_GUARD_OTA);
        return reject_upload(req, HTTPD_403_FORBIDDEN, "Generate a new update code on the device.");
    }
#else
    portENTER_CRITICAL(&state_lock);
    const bool can_update = ready && !uploading;
    if (can_update) {
        uploading = true;
    }
    portEXIT_CRITICAL(&state_lock);
    if (!can_update) {
        op_guard_release(OP_GUARD_OTA);
        return reject_upload(req, HTTPD_500_INTERNAL_SERVER_ERROR, "The OTA service is starting. Retry shortly.");
    }
#endif

    if (camera_media_is_busy()) {
        portENTER_CRITICAL(&state_lock);
        uploading = false;
        portEXIT_CRITICAL(&state_lock);
        op_guard_release(OP_GUARD_OTA);
        return reject_upload(req, HTTPD_400_BAD_REQUEST, "Wait for camera saving to finish.");
    }
    ESP_LOGI(TAG, "Receiving %u bytes into %s", (unsigned)req->content_len, target->label);
    esp_err_t err = receive_firmware(req, target);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&state_lock);
        uploading = false;
        portEXIT_CRITICAL(&state_lock);
        op_guard_release(OP_GUARD_OTA);
        ESP_LOGW(TAG, "Update failed: %s", esp_err_to_name(err));
        if (err == ESP_ERR_TIMEOUT) {
            return reject_upload(req, HTTPD_408_REQ_TIMEOUT, "Upload timed out. Please retry.");
        }
        if (err == ESP_ERR_OTA_VALIDATE_FAILED || err == ESP_ERR_INVALID_ARG) {
            return reject_upload(req, HTTPD_400_BAD_REQUEST,
                                 "Invalid firmware. Select this project's app binary.");
        }
        return reject_upload(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Update failed. Please retry.");
    }

    ESP_LOGI(TAG, "Firmware verified. Rebooting into %s", target->label);
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "Firmware verified. Device is restarting.");
    vTaskDelay(pdMS_TO_TICKS(750));
    if (internal_storage_lock(pdMS_TO_TICKS(1500))) {
        if (sd_storage_is_mounted()) {
            const esp_err_t sd_err = sd_storage_unmount();
            if (sd_err != ESP_OK) {
                ESP_LOGW(TAG, "Unmount TF before restart failed: %s", esp_err_to_name(sd_err));
            }
        }
        if (internal_storage_is_mounted()) {
            const esp_err_t fs_err = internal_storage_unmount();
            if (fs_err != ESP_OK) {
                ESP_LOGW(TAG, "Unmount internal FAT before restart failed: %s", esp_err_to_name(fs_err));
            }
        }
        // Keep the storage lock held across esp_restart() so no other task remounts.
    } else {
        ESP_LOGW(TAG, "Storage busy before restart; proceeding with reboot");
    }
    esp_restart();
    return ESP_OK;
}

void phone_ota_on_connected(void)
{
    const esp_err_t camera_err = camera_http_start();
    if (camera_err != ESP_OK) {
        ESP_LOGW(TAG, "Start camera HTTP server failed: %s", esp_err_to_name(camera_err));
    }
    if (!server) {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.recv_wait_timeout = 5;
        config.lru_purge_enable = true;
        config.stack_size = 6144;
        config.max_uri_handlers = 10;
        config.max_uri_len = 2048;
        config.max_req_hdr_len = 2048;
        const httpd_uri_t page = {.uri = "/", .method = HTTP_GET, .handler = show_page};
        const httpd_uri_t styles = {.uri = "/ui.css", .method = HTTP_GET, .handler = show_styles};
        const httpd_uri_t upload = {.uri = "/update", .method = HTTP_POST, .handler = upload_firmware};
        httpd_handle_t started;
        esp_err_t err = httpd_start(&started, &config);
        if (err == ESP_OK) {
            err = httpd_register_uri_handler(started, &page);
            if (err == ESP_OK) {
                err = httpd_register_uri_handler(started, &styles);
            }
            if (err == ESP_OK) {
                err = httpd_register_uri_handler(started, &upload);
            }
#ifndef CONFIG_PHONE_OTA_REQUIRE_CODE
            if (err == ESP_OK) {
                err = file_manager_http_register(started);
            }
#endif
            if (err != ESP_OK) {
                httpd_stop(started);
            }
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Start OTA HTTP server failed: %s", esp_err_to_name(err));
            return;
        }
        server = started;
    }

    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Confirm OTA image failed: %s", esp_err_to_name(err));
            return;
        }
        ESP_LOGI(TAG, "OTA image confirmed after UI startup and Wi-Fi connection");
    }

    portENTER_CRITICAL(&state_lock);
    ready = true;
    portEXIT_CRITICAL(&state_lock);
}
