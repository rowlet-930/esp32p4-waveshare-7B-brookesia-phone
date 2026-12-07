#include "camera_http.h"
#include "camera_service.hpp"
#include "camera_media.h"

#include <atomic>
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <new>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "phone_ota.h"

namespace {
constexpr char TAG[] = "camera_http";
constexpr char BOUNDARY[] = "esp32p4_camera_frame";
httpd_handle_t server = nullptr;
std::atomic<unsigned> clients{0};
std::atomic<unsigned> streams{0};

struct Request {
    httpd_req_t *request = nullptr;
    bool stream = false;
};

StaticQueue_t queue_storage;
uint8_t queue_items[3 * sizeof(Request *)];
QueueHandle_t requests = nullptr;
unsigned worker_count = 0;
extern const char camera_page_start[] asm("_binary_camera_page_html_start");

struct SettingField {
    const char *key;
    int CameraSettings::*member;
};
constexpr SettingField SETTING_FIELDS[] = {
    {"width", &CameraSettings::width}, {"height", &CameraSettings::height},
    {"quality", &CameraSettings::quality}, {"fps", &CameraSettings::fps},
    {"brightness", &CameraSettings::brightness}, {"contrast", &CameraSettings::contrast},
    {"saturation", &CameraSettings::saturation}, {"hue", &CameraSettings::hue},
    {"exposure_target", &CameraSettings::exposure_target},
};

cJSON *settings_json(const CameraSettings &settings)
{
    cJSON *object = cJSON_CreateObject();
    for (const auto &field : SETTING_FIELDS) cJSON_AddNumberToObject(object, field.key, settings.*field.member);
    return object;
}

esp_err_t send_json(httpd_req_t *request, cJSON *object)
{
    char *body = cJSON_PrintUnformatted(object);
    cJSON_Delete(object);
    if (!body) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory.");
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(request, body);
    cJSON_free(body);
    return err;
}

esp_err_t json_error(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    cJSON *object = cJSON_CreateObject();
    cJSON_AddStringToObject(object, "error", message);
    return send_json(request, object);
}

esp_err_t show_status(httpd_req_t *request)
{
    CameraStatus status{};
    camera_service_get_status(status);
    cJSON *object = cJSON_CreateObject();
    cJSON_AddBoolToObject(object, "ready", status.ready);
    cJSON_AddStringToObject(object, "error", esp_err_to_name(status.last_error));
    cJSON_AddNumberToObject(object, "revision", status.revision);
    cJSON_AddNumberToObject(object, "applied_revision", status.applied_revision);
    cJSON_AddItemToObject(object, "settings", settings_json(status.active));
    cJSON_AddItemToObject(object, "requested", settings_json(status.requested));
    cJSON_AddItemToObject(object, "defaults", settings_json(CameraSettings{}));
    cJSON *sensor = cJSON_AddObjectToObject(object, "sensor");
    cJSON_AddStringToObject(sensor, "name", "OV5647");
    cJSON_AddNumberToObject(sensor, "width", status.sensor_width);
    cJSON_AddNumberToObject(sensor, "height", status.sensor_height);
    cJSON_AddNumberToObject(sensor, "mode_fps", 30);
    cJSON_AddNumberToObject(sensor, "driver_max_width", 1920);
    cJSON_AddNumberToObject(sensor, "driver_max_height", 1080);
    cJSON *stream = cJSON_AddObjectToObject(object, "stream");
    cJSON_AddNumberToObject(stream, "fps", status.measured_fps);
    cJSON_AddNumberToObject(stream, "jpeg_bytes", status.jpeg_bytes);
    camera_media_status_t media{};
    camera_media_get_status(&media);
    cJSON *storage = cJSON_AddObjectToObject(object, "media");
    constexpr const char *record_states[] = {"idle", "starting", "recording", "stopping", "saved", "error"};
    constexpr const char *photo_states[] = {"idle", "pending", "saving", "saved", "error"};
    cJSON_AddBoolToObject(storage, "sd_mounted", media.sd_mounted);
    cJSON_AddStringToObject(storage, "recording", record_states[media.recording]);
    cJSON_AddStringToObject(storage, "photo", photo_states[media.photo]);
    cJSON_AddNumberToObject(storage, "seconds", media.seconds);
    cJSON_AddNumberToObject(storage, "frames", media.frames);
    cJSON_AddNumberToObject(storage, "dropped", media.dropped);
    cJSON_AddNumberToObject(storage, "bytes", media.bytes);
    cJSON_AddNumberToObject(storage, "fps", media.fps);
    cJSON_AddNumberToObject(storage, "video_width", 640);
    cJSON_AddNumberToObject(storage, "video_height", 480);
    cJSON_AddNumberToObject(storage, "video_target_fps", 10);
    cJSON_AddBoolToObject(storage, "audio", false);
    cJSON_AddNumberToObject(storage, "photo_width", 1920);
    cJSON_AddNumberToObject(storage, "photo_height", 1080);
    cJSON_AddStringToObject(storage, "video_file", media.video_file);
    cJSON_AddStringToObject(storage, "photo_file", media.photo_file);
    cJSON_AddStringToObject(storage, "video_message", media.video_message);
    cJSON_AddStringToObject(storage, "photo_message", media.photo_message);
    cJSON *resolutions = cJSON_AddArrayToObject(object, "resolutions");
    constexpr int sizes[][2] = {{320, 240}, {640, 360}, {640, 480}, {960, 540}, {1280, 720}, {1920, 1080}};
    for (const auto &size : sizes) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "width", size[0]);
        cJSON_AddNumberToObject(item, "height", size[1]);
        cJSON_AddItemToArray(resolutions, item);
    }
    cJSON *controls = cJSON_AddArrayToObject(object, "controls");
    for (const auto &control : status.controls) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "key", control.key);
        cJSON_AddBoolToObject(item, "supported", control.supported);
        cJSON_AddNumberToObject(item, "min", control.minimum);
        cJSON_AddNumberToObject(item, "max", control.maximum);
        cJSON_AddNumberToObject(item, "step", control.step);
        cJSON_AddNumberToObject(item, "default", control.default_value);
        cJSON_AddItemToArray(controls, item);
    }
    return send_json(request, object);
}

esp_err_t change_settings(httpd_req_t *request)
{
    if (phone_ota_is_uploading()) return json_error(request, "503 Service Unavailable", "Firmware update in progress.");
    if (!request->content_len || request->content_len > 512) {
        return json_error(request, "400 Bad Request", "Send a flat JSON object, at most 512 bytes.");
    }
    char body[513];
    size_t received = 0;
    while (received < request->content_len) {
        const int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count <= 0) return json_error(request, "408 Request Timeout", "Incomplete settings request.");
        received += count;
    }
    body[received] = '\0';
    const char *first = body;
    while (*first == ' ' || *first == '\r' || *first == '\n' || *first == '\t') ++first;
    // This endpoint accepts only a flat object of integer fields.
    if (*first != '{' || std::strchr(first + 1, '{') || std::strchr(first, '[')) {
        return json_error(request, "400 Bad Request", "Expected a flat settings object.");
    }
    const char *end = nullptr;
    cJSON *object = cJSON_ParseWithLengthOpts(body, received + 1, &end, true);
    if (!cJSON_IsObject(object) || end != body + received || !object->child) {
        cJSON_Delete(object);
        return json_error(request, "400 Bad Request", "Invalid settings JSON.");
    }
    CameraStatus status{};
    camera_service_get_status(status);
    CameraSettings settings = status.active;
    bool valid = true;
    for (const cJSON *item = object->child; item && valid; item = item->next) {
        const SettingField *found = nullptr;
        for (const auto &field : SETTING_FIELDS) {
            if (item->string && std::strcmp(item->string, field.key) == 0) found = &field;
        }
        if (!found || !cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) ||
                item->valuedouble != std::floor(item->valuedouble) ||
                item->valuedouble < -100000 || item->valuedouble > 100000) {
            valid = false;
            break;
        }
        for (const cJSON *previous = object->child; previous != item; previous = previous->next) {
            if (std::strcmp(previous->string, item->string) == 0) valid = false;
        }
        settings.*found->member = static_cast<int>(item->valuedouble);
    }
    cJSON_Delete(object);
    if (!valid) return json_error(request, "400 Bad Request", "Unknown, duplicate, or non-integer setting.");
    const esp_err_t err = camera_service_set_settings(settings);
    if (err == ESP_ERR_TIMEOUT) {
        httpd_resp_set_status(request, "202 Accepted");
    } else if (err != ESP_OK) {
        return json_error(request, err == ESP_ERR_INVALID_ARG || err == ESP_ERR_NOT_SUPPORTED ?
                          "400 Bad Request" : "503 Service Unavailable", esp_err_to_name(err));
    }
    return show_status(request);
}

esp_err_t show_page(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, camera_page_start);
}

esp_err_t media_action(httpd_req_t *request, esp_err_t (*action)(void))
{
    if (phone_ota_is_uploading()) return json_error(request, "503 Service Unavailable", "Firmware update in progress.");
    const esp_err_t result = action();
    if (result != ESP_OK) {
        return json_error(request, result == ESP_ERR_INVALID_STATE ? "409 Conflict" : "503 Service Unavailable",
                          esp_err_to_name(result));
    }
    httpd_resp_set_status(request, "202 Accepted");
    return show_status(request);
}

esp_err_t unavailable(httpd_req_t *request, const char *message)
{
    httpd_resp_set_status(request, "503 Service Unavailable");
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(request, "Retry-After", "2");
    httpd_resp_set_hdr(request, "Connection", "close");
    return httpd_resp_sendstr(request, message);
}

esp_err_t send_jpeg(httpd_req_t *request, const uint8_t *buffer, size_t length)
{
    // ESP-Hosted's SDIO buffers require internal DMA memory. Bound each burst
    // and yield so parallel clients do not exhaust that pool with whole frames.
    while (length) {
        const TickType_t started = xTaskGetTickCount();
        while (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) < 8 * 1024 ||
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) < 2048) {
            if (phone_ota_is_uploading() || xTaskGetTickCount() - started > pdMS_TO_TICKS(2000)) {
                return ESP_ERR_NO_MEM;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        const size_t chunk = length > 4096 ? 4096 : length;
        const esp_err_t err = httpd_resp_send_chunk(request, reinterpret_cast<const char *>(buffer), chunk);
        if (err != ESP_OK) return err;
        buffer += chunk;
        length -= chunk;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return ESP_OK;
}

esp_err_t receive_jpeg(uint8_t *&buffer, size_t &capacity, size_t &length,
                       uint32_t &sequence, int64_t &timestamp, unsigned timeout_ms)
{
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        const esp_err_t err = camera_service_copy_jpeg(buffer, capacity, length, sequence, timestamp, timeout_ms);
        if (err != ESP_ERR_INVALID_SIZE) return err;
        const size_t wanted = std::min(CAMERA_JPEG_CAPACITY, (length + length / 4 + 4095) & ~size_t(4095));
        if (wanted <= capacity) return ESP_ERR_INVALID_SIZE;
        auto *resized = static_cast<uint8_t *>(heap_caps_realloc(buffer, wanted, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!resized) return ESP_ERR_NO_MEM;
        buffer = resized;
        capacity = wanted;
    }
    return ESP_ERR_INVALID_SIZE;
}

void serve(void *context)
{
    auto *work = static_cast<Request *>(context);
    httpd_req_t *request = work->request;
    ESP_LOGI(TAG, "Client started: stream=%d, free internal=%u, largest DMA=%u",
             work->stream, static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)));
    size_t capacity = 64 * 1024;
    auto *buffer = static_cast<uint8_t *>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    uint32_t sequence = 0;
    int64_t timestamp = 0;
    size_t length = 0;
    esp_err_t err = buffer ? receive_jpeg(buffer, capacity, length, sequence, timestamp, 7000) : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        unavailable(request, "Camera is starting or unavailable. Retry shortly.");
        ESP_LOGW(TAG, "Camera request unavailable: %s", esp_err_to_name(err));
    } else {
        httpd_resp_set_hdr(request, "Cache-Control", "no-store, no-cache, must-revalidate");
        httpd_resp_set_hdr(request, "Connection", "close");
        httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", "*");
        if (!work->stream) {
            char frame_number[16];
            char frame_time[24];
            snprintf(frame_number, sizeof(frame_number), "%" PRIu32, sequence);
            snprintf(frame_time, sizeof(frame_time), "%" PRId64, timestamp);
            httpd_resp_set_type(request, "image/jpeg");
            httpd_resp_set_hdr(request, "X-Frame-Sequence", frame_number);
            httpd_resp_set_hdr(request, "X-Timestamp-Us", frame_time);
            err = send_jpeg(request, buffer, length);
            if (err == ESP_OK) err = httpd_resp_send_chunk(request, nullptr, 0);
        } else {
            httpd_resp_set_type(request, "multipart/x-mixed-replace; boundary=esp32p4_camera_frame");
            do {
                char header[192];
                const int size = snprintf(header, sizeof(header),
                    "--%s\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n"
                    "X-Frame-Sequence: %" PRIu32 "\r\nX-Timestamp-Us: %" PRId64 "\r\n\r\n",
                    BOUNDARY, static_cast<unsigned>(length), sequence, timestamp);
                if (size <= 0 || static_cast<size_t>(size) >= sizeof(header)) {
                    err = ESP_FAIL;
                    break;
                }
                err = httpd_resp_send_chunk(request, header, size);
                if (err == ESP_OK) err = send_jpeg(request, buffer, length);
                if (err == ESP_OK) err = httpd_resp_send_chunk(request, "\r\n", 2);
                if (err != ESP_OK || phone_ota_is_uploading()) break;
                err = receive_jpeg(buffer, capacity, length, sequence, timestamp, 5000);
            } while (err == ESP_OK);
        }
    }
    heap_caps_free(buffer);
    // Wake the server to reclaim the connection even when the peer disappeared mid-frame.
    shutdown(httpd_req_to_sockfd(request), SHUT_RDWR);
    httpd_req_async_handler_complete(request);
    if (work->stream) --streams;
    --clients;
    delete work;
}

void worker(void *)
{
    for (;;) {
        Request *request = nullptr;
        if (xQueueReceive(requests, &request, portMAX_DELAY) == pdTRUE) serve(request);
    }
}

esp_err_t queue_request(httpd_req_t *request, bool stream)
{
    if (!requests) return unavailable(request, "Camera server is not ready.");
    if (phone_ota_is_uploading()) return unavailable(request, "Firmware update in progress.");
    if (stream && streams.fetch_add(1) >= 2) {
        --streams;
        return unavailable(request, "Two video viewers are already connected.");
    }
    if (clients.fetch_add(1) >= 3) {
        --clients;
        if (stream) --streams;
        return unavailable(request, "Camera server busy. Retry shortly.");
    }
    auto *work = new (std::nothrow) Request;
    if (work) {
        work->stream = stream;
        if (httpd_req_async_handler_begin(request, &work->request) == ESP_OK) {
            if (xQueueSend(requests, &work, 0) == pdTRUE) return ESP_OK;
            httpd_req_async_handler_complete(work->request);
        }
        delete work;
    }
    --clients;
    if (stream) --streams;
    return unavailable(request, "Not enough memory for a camera client.");
}
} // namespace

esp_err_t camera_http_start(void)
{
    if (server) return ESP_OK;
    if (!requests) {
        requests = xQueueCreateStatic(3, sizeof(Request *), queue_items, &queue_storage);
        if (!requests) return ESP_ERR_NO_MEM;
    }
    // These workers never call flash APIs. Keep their stacks in PSRAM, leaving
    // scarce internal RAM available for the ESP-Hosted SDIO transport.
    while (worker_count < 3) {
        if (xTaskCreateWithCaps(worker, "camera_client", 6144, nullptr, 3, nullptr,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) return ESP_ERR_NO_MEM;
        ++worker_count;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 81;
    config.ctrl_port += 1;
    config.max_open_sockets = 5;
    config.max_uri_handlers = 8;
    config.stack_size = 8192;
    config.send_wait_timeout = 2;
    config.recv_wait_timeout = 2;
    config.lru_purge_enable = true;
    const httpd_uri_t stream = {
        .uri = "/stream", .method = HTTP_GET,
        .handler = [](httpd_req_t *request) { return queue_request(request, true); },
    };
    const httpd_uri_t snapshot = {
        .uri = "/snapshot.jpg", .method = HTTP_GET,
        .handler = [](httpd_req_t *request) { return queue_request(request, false); },
    };
    const httpd_uri_t page = {.uri = "/", .method = HTTP_GET, .handler = show_page};
    const httpd_uri_t status = {.uri = "/api/status", .method = HTTP_GET, .handler = show_status};
    const httpd_uri_t settings = {.uri = "/api/settings", .method = HTTP_POST, .handler = change_settings};
    const httpd_uri_t photo = {.uri = "/api/photo", .method = HTTP_POST,
        .handler = [](httpd_req_t *request) { return media_action(request, camera_media_take_photo); }};
    const httpd_uri_t record_start = {.uri = "/api/record/start", .method = HTTP_POST,
        .handler = [](httpd_req_t *request) { return media_action(request, camera_media_record_start); }};
    const httpd_uri_t record_stop = {.uri = "/api/record/stop", .method = HTTP_POST,
        .handler = [](httpd_req_t *request) { return media_action(request, camera_media_record_stop); }};
    httpd_handle_t started = nullptr;
    esp_err_t err = httpd_start(&started, &config);
    if (err != ESP_OK) return err;
    err = httpd_register_uri_handler(started, &stream);
    if (err == ESP_OK) err = httpd_register_uri_handler(started, &snapshot);
    if (err == ESP_OK) err = httpd_register_uri_handler(started, &page);
    if (err == ESP_OK) err = httpd_register_uri_handler(started, &status);
    if (err == ESP_OK) err = httpd_register_uri_handler(started, &settings);
    if (err == ESP_OK) err = httpd_register_uri_handler(started, &photo);
    if (err == ESP_OK) err = httpd_register_uri_handler(started, &record_start);
    if (err == ESP_OK) err = httpd_register_uri_handler(started, &record_stop);
    if (err != ESP_OK) {
        httpd_stop(started);
        return err;
    }
    server = started;
    ESP_LOGI(TAG, "Camera HTTP ready: port 81 control panel, /stream and /snapshot.jpg");
    return ESP_OK;
}
