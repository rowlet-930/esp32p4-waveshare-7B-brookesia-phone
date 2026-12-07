#include "camera_media.h"
#include "camera_service.hpp"
#include "avi_mjpeg.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <strings.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "internal_storage.h"
#include "phone_ota.h"
#include "sd_storage.h"

namespace {
constexpr char TAG[] = "camera_media";
constexpr unsigned VIDEO_FPS = 10;
constexpr unsigned QUEUE_LENGTH = 3;
StaticSemaphore_t state_storage, queue_lock_storage, start_storage;
const SemaphoreHandle_t state_lock = xSemaphoreCreateMutexStatic(&state_storage);
const SemaphoreHandle_t queue_lock = xSemaphoreCreateMutexStatic(&queue_lock_storage);
const SemaphoreHandle_t start_lock = xSemaphoreCreateMutexStatic(&start_storage);
StaticQueue_t free_storage, ready_storage;
uint8_t free_items[QUEUE_LENGTH * sizeof(unsigned)], ready_items[QUEUE_LENGTH * sizeof(unsigned)];
const QueueHandle_t free_frames = xQueueCreateStatic(QUEUE_LENGTH, sizeof(unsigned), free_items, &free_storage);
const QueueHandle_t ready_frames = xQueueCreateStatic(QUEUE_LENGTH, sizeof(unsigned), ready_items, &ready_storage);
TaskHandle_t worker_task = nullptr;
camera_media_status_t current{};
std::atomic<bool> record_wanted{false}, photo_wanted{false}, stop_requested{false};
std::atomic<bool> photo_cancelled{false}, record_fault{false};
int64_t started_us = 0;
int64_t stopped_us = 0;
std::string active_video, active_photo;

struct Frame {
    uint8_t *data = nullptr;
    size_t capacity = 0;
    size_t length = 0;
    int64_t timestamp = 0;
};
std::array<Frame, QUEUE_LENGTH> frames;
Frame pending_photo;
bool photo_ready = false;

bool recording_busy(camera_record_state_t state)
{
    return state == CAMERA_RECORD_STARTING || state == CAMERA_RECORD_ACTIVE || state == CAMERA_RECORD_STOPPING;
}

bool photo_busy(camera_photo_state_t state)
{
    return state == CAMERA_PHOTO_PENDING || state == CAMERA_PHOTO_SAVING;
}

void text(char *destination, size_t size, const char *message)
{
    std::snprintf(destination, size, "%s", message ? message : "");
}

const char *relative_path(const std::string &path)
{
    const size_t length = std::strlen(sd_storage_root());
    return path.c_str() + (path.size() > length ? length + 1 : 0);
}

bool ancestor(const char *path, const std::string &target)
{
    const size_t length = std::strlen(path);
    return target.size() >= length && strncasecmp(path, target.c_str(), length) == 0 &&
           (target.size() == length || target[length] == '/');
}

bool ensure_directory(const std::string &path)
{
    struct stat details;
    if (stat(path.c_str(), &details) == 0) return S_ISDIR(details.st_mode);
    return errno == ENOENT && mkdir(path.c_str(), 0777) == 0;
}

esp_err_t prepare_card(bool video)
{
    const esp_err_t result = sd_storage_mount();
    if (result != ESP_OK) return result;
    const std::string root = std::string(sd_storage_root()) + "/Camera";
    return ensure_directory(root) && ensure_directory(root + (video ? "/Videos" : "/Photos")) ? ESP_OK : ESP_FAIL;
}

int create_file(bool video, std::string &final_path)
{
    const std::string directory = std::string(sd_storage_root()) + (video ? "/Camera/Videos/" : "/Camera/Photos/");
    char stamp[40];
    time_t now = std::time(nullptr);
    std::tm local{};
    if (localtime_r(&now, &local) && local.tm_year >= 124) {
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
    } else {
        std::snprintf(stamp, sizeof(stamp), "UP-%010lu", static_cast<unsigned long>(esp_timer_get_time() / 1000000));
    }
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        char suffix[12] = "";
        if (attempt) std::snprintf(suffix, sizeof(suffix), "-%03u", attempt);
        final_path = directory + (video ? "VID-" : "IMG-") + stamp + suffix + (video ? ".avi" : ".jpg");
        struct stat details;
        if (stat(final_path.c_str(), &details) == 0 ||
                (video && stat((final_path + ".idx.part").c_str(), &details) == 0)) continue;
        const int file = open((final_path + ".part").c_str(), O_RDWR | O_CREAT | O_EXCL, 0666);
        if (file >= 0 || errno != EEXIST) return file;
    }
    return -1;
}

bool write_photo(int file, const Frame &frame)
{
    size_t written = 0;
    while (written < frame.length) {
        const ssize_t count = write(file, frame.data + written, std::min<size_t>(4096, frame.length - written));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        written += count;
    }
    return fsync(file) == 0;
}

void failure_message(char *destination, size_t size, const char *operation, esp_err_t result)
{
    std::snprintf(destination, size, "%s：%s", operation, esp_err_to_name(result));
}

void worker(void *)
{
    AviMjpeg avi;
    int video_file = -1, index_file = -1, photo_file = -1;
    std::string video_path, photo_path;
    int64_t first_frame_us = 0, last_sync_us = 0, photo_started_us = 0;
    const char *stop_reason = nullptr;
    bool record_write_failed = false;
    for (;;) {
        xSemaphoreTake(state_lock, portMAX_DELAY);
        const auto record_state = current.recording;
        const auto photo_state = current.photo;
        xSemaphoreGive(state_lock);

        if (record_state == CAMERA_RECORD_STARTING && video_file < 0 && !stop_requested) {
            esp_err_t result = ESP_ERR_TIMEOUT;
            if (internal_storage_lock(pdMS_TO_TICKS(1000))) {
                result = prepare_card(true);
                if (result == ESP_OK) {
                    video_file = create_file(true, video_path);
                    if (video_file >= 0) {
                        index_file = open((video_path + ".idx.part").c_str(), O_RDWR | O_CREAT | O_EXCL, 0666);
                    }
                    if (video_file < 0 || index_file < 0 || !avi.begin(video_file, index_file, 640, 480, VIDEO_FPS)) {
                        result = errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
                        if (video_file >= 0) { close(video_file); unlink((video_path + ".part").c_str()); }
                        if (index_file >= 0) { close(index_file); unlink((video_path + ".idx.part").c_str()); }
                        video_file = index_file = -1;
                    }
                }
                internal_storage_unlock();
            }
            xSemaphoreTake(state_lock, portMAX_DELAY);
            if (result != ESP_OK) {
                current.recording = CAMERA_RECORD_ERROR;
                failure_message(current.video_message, sizeof(current.video_message), "TF 录像启动失败", result);
                active_video.clear();
            } else {
                started_us = esp_timer_get_time();
                first_frame_us = 0;
                last_sync_us = started_us;
                stop_reason = nullptr;
                record_write_failed = false;
                active_video = video_path;
                text(current.video_file, sizeof(current.video_file), relative_path(video_path));
                current.recording = stop_requested ? CAMERA_RECORD_STOPPING : CAMERA_RECORD_ACTIVE;
                text(current.video_message, sizeof(current.video_message), "正在录像");
                ESP_LOGI(TAG, "Recording %s at 640x480, target %u FPS", video_path.c_str(), VIDEO_FPS);
            }
            xSemaphoreGive(state_lock);
            xSemaphoreTake(queue_lock, portMAX_DELAY);
            record_wanted = result == ESP_OK && !stop_requested;
            xSemaphoreGive(queue_lock);
        }

        if (photo_state == CAMERA_PHOTO_PENDING && photo_file < 0 && !photo_wanted) {
            esp_err_t result = ESP_ERR_TIMEOUT;
            if (internal_storage_lock(pdMS_TO_TICKS(1000))) {
                result = prepare_card(false);
                if (result == ESP_OK) {
                    photo_file = create_file(false, photo_path);
                    if (photo_file < 0) result = errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
                }
                internal_storage_unlock();
            }
            xSemaphoreTake(state_lock, portMAX_DELAY);
            if (result == ESP_OK) {
                active_photo = photo_path;
                text(current.photo_file, sizeof(current.photo_file), relative_path(photo_path));
                photo_started_us = esp_timer_get_time();
                text(current.photo_message, sizeof(current.photo_message), "正在拍摄 1080p 照片");
            } else {
                current.photo = CAMERA_PHOTO_ERROR;
                failure_message(current.photo_message, sizeof(current.photo_message), "TF 拍照启动失败", result);
                active_photo.clear();
            }
            xSemaphoreGive(state_lock);
            photo_wanted = result == ESP_OK;
        }

        Frame photo;
        xSemaphoreTake(queue_lock, portMAX_DELAY);
        if (photo_ready) {
            photo = pending_photo;
            pending_photo = {};
            photo_ready = false;
        }
        xSemaphoreGive(queue_lock);
        if (photo.data) {
            bool saved = false;
            // Active paths prevent eject/format; FatFs serializes individual I/O.
            // Do not hold the browser's storage lock across file transfer time.
            saved = photo_file >= 0 && write_photo(photo_file, photo);
            if (photo_file >= 0 && close(photo_file) != 0) saved = false;
            photo_file = -1;
            if (saved) saved = rename((photo_path + ".part").c_str(), photo_path.c_str()) == 0;
            ESP_LOGI(TAG, "Photo %s: %s (%u bytes)", photo_path.c_str(), saved ? "saved" : "failed", static_cast<unsigned>(photo.length));
            heap_caps_free(photo.data);
            xSemaphoreTake(state_lock, portMAX_DELAY);
            current.photo = saved ? CAMERA_PHOTO_SAVED : CAMERA_PHOTO_ERROR;
            text(current.photo_message, sizeof(current.photo_message), saved ? "1080p 照片已保存到 TF 卡" : "照片写入失败，未完成文件保留为 .part");
            active_photo.clear();
            xSemaphoreGive(state_lock);
        }

        if (photo_file >= 0 && (photo_cancelled || esp_timer_get_time() - photo_started_us > 7000000 || phone_ota_is_uploading())) {
            xSemaphoreTake(queue_lock, portMAX_DELAY);
            photo_wanted = false;
            xSemaphoreGive(queue_lock);
            close(photo_file);
            unlink((photo_path + ".part").c_str());
            photo_file = -1;
            xSemaphoreTake(state_lock, portMAX_DELAY);
            current.photo = CAMERA_PHOTO_ERROR;
            text(current.photo_message, sizeof(current.photo_message), photo_cancelled ? "照片编码失败，请重试" : "拍照超时，请重试");
            active_photo.clear();
            xSemaphoreGive(state_lock);
        }

        if (stop_requested || phone_ota_is_uploading()) {
            xSemaphoreTake(queue_lock, portMAX_DELAY);
            record_wanted = false;
            xSemaphoreGive(queue_lock);
        }
        unsigned slot;
        if (xQueueReceive(ready_frames, &slot, 0) == pdTRUE) {
            Frame &frame = frames[slot];
            bool saved = false;
            if (video_file >= 0 && !record_write_failed) {
                saved = avi.append(frame.data, frame.length);
                if (saved && esp_timer_get_time() - last_sync_us > 2000000) {
                    saved = fsync(video_file) == 0;
                    last_sync_us = esp_timer_get_time();
                }
                if (!saved) {
                    stop_reason = avi.error() == EFBIG ? "达到单文件上限，录像已停止" :
                                  avi.error() == ENOSPC ? "TF 卡空间不足，录像已停止" : "TF 写入中断，录像已停止";
                    stop_requested = true;
                    record_write_failed = true;
                }
            }
            if (saved) {
                if (!first_frame_us) first_frame_us = frame.timestamp;
                xSemaphoreTake(state_lock, portMAX_DELAY);
                current.frames = avi.frames();
                current.bytes = avi.bytes();
                xSemaphoreGive(state_lock);
            }
            xQueueSend(free_frames, &slot, portMAX_DELAY);
        }

        if (video_file >= 0 && !first_frame_us && esp_timer_get_time() - started_us > 7000000) {
            stop_reason = "未获取录像帧";
            stop_requested = true;
        }
        if (stop_requested && video_file >= 0) {
            if (record_fault && !stop_reason) stop_reason = "取帧或编码中断，已有录像已保存";
            xSemaphoreTake(queue_lock, portMAX_DELAY);
            record_wanted = false;
            const bool empty = uxQueueMessagesWaiting(ready_frames) == 0;
            xSemaphoreGive(queue_lock);
            if (empty) {
                xSemaphoreTake(state_lock, portMAX_DELAY);
                current.recording = CAMERA_RECORD_STOPPING;
                if (!stopped_us) stopped_us = esp_timer_get_time();
                const uint64_t duration = first_frame_us ? std::max<int64_t>(100000, stopped_us - first_frame_us + 100000) : 0;
                text(current.video_message, sizeof(current.video_message), "正在保存录像");
                xSemaphoreGive(state_lock);
                bool indexed = false, saved = false;
                if (avi.frames()) saved = avi.finish(duration, indexed);
                close(index_file);
                index_file = -1;
                if (close(video_file) != 0) saved = false;
                video_file = -1;
                if (saved || !avi.frames()) unlink((video_path + ".idx.part").c_str());
                if (saved) saved = rename((video_path + ".part").c_str(), video_path.c_str()) == 0;
                if (!avi.frames()) unlink((video_path + ".part").c_str());
                ESP_LOGI(TAG, "Video %s: %s, %lu frames, %llu us, indexed=%d",
                         video_path.c_str(), saved ? "saved" : "failed", static_cast<unsigned long>(avi.frames()),
                         static_cast<unsigned long long>(duration), indexed);
                xSemaphoreTake(state_lock, portMAX_DELAY);
                current.seconds = duration / 1000000;
                current.fps = duration ? static_cast<float>(avi.frames()) * 1000000 / duration : 0;
                current.recording = saved ? CAMERA_RECORD_SAVED : !avi.frames() && !stop_reason ? CAMERA_RECORD_IDLE : CAMERA_RECORD_ERROR;
                text(current.video_message, sizeof(current.video_message),
                     saved ? stop_reason ? stop_reason : indexed ? "录像已保存到 TF 卡" : "录像已保存（无索引）" :
                     !avi.frames() && !stop_reason ? "录像已取消" : "录像保存失败，未完成文件保留为 .part");
                active_video.clear();
                xSemaphoreGive(state_lock);
            }
        } else if (stop_requested && video_file < 0 && record_state == CAMERA_RECORD_STOPPING) {
            xSemaphoreTake(state_lock, portMAX_DELAY);
            current.recording = CAMERA_RECORD_IDLE;
            text(current.video_message, sizeof(current.video_message), "录像已取消");
            active_video.clear();
            xSemaphoreGive(state_lock);
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
    }
}

esp_err_t ensure_worker()
{
    xSemaphoreTake(start_lock, portMAX_DELAY);
    if (!worker_task) {
        for (unsigned slot = 0; slot < QUEUE_LENGTH; ++slot) xQueueSend(free_frames, &slot, 0);
        if (xTaskCreateWithCaps(worker, "camera_media", 8192, nullptr, 3, &worker_task,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            xQueueReset(free_frames);
            xSemaphoreGive(start_lock);
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreGive(start_lock);
    return ESP_OK;
}
} // namespace

esp_err_t camera_media_record_start(void)
{
    if (phone_ota_is_uploading()) return ESP_ERR_INVALID_STATE;
    esp_err_t result = camera_service_start();
    if (result == ESP_OK) result = ensure_worker();
    if (result != ESP_OK) return result;
    xSemaphoreTake(state_lock, portMAX_DELAY);
    if (recording_busy(current.recording) || phone_ota_is_uploading()) {
        xSemaphoreGive(state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    current.recording = CAMERA_RECORD_STARTING;
    current.frames = current.dropped = current.seconds = 0;
    current.bytes = 0;
    current.fps = 0;
    current.video_file[0] = 0;
    text(current.video_message, sizeof(current.video_message), "正在准备 TF 录像");
    started_us = stopped_us = 0;
    stop_requested = false;
    record_fault = false;
    xSemaphoreGive(state_lock);
    xTaskNotifyGive(worker_task);
    return ESP_OK;
}

esp_err_t camera_media_record_stop(void)
{
    xSemaphoreTake(state_lock, portMAX_DELAY);
    if (recording_busy(current.recording)) {
        current.recording = CAMERA_RECORD_STOPPING;
        stopped_us = esp_timer_get_time();
        stop_requested = true;
        text(current.video_message, sizeof(current.video_message), "正在停止并保存录像");
    }
    xSemaphoreGive(state_lock);
    if (worker_task) xTaskNotifyGive(worker_task);
    return ESP_OK;
}

esp_err_t camera_media_take_photo(void)
{
    if (phone_ota_is_uploading()) return ESP_ERR_INVALID_STATE;
    esp_err_t result = camera_service_start();
    if (result == ESP_OK) result = ensure_worker();
    if (result != ESP_OK) return result;
    xSemaphoreTake(state_lock, portMAX_DELAY);
    if (photo_busy(current.photo) || phone_ota_is_uploading()) {
        xSemaphoreGive(state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    current.photo = CAMERA_PHOTO_PENDING;
    photo_cancelled = false;
    current.photo_file[0] = 0;
    text(current.photo_message, sizeof(current.photo_message), "正在准备 TF 拍照");
    xSemaphoreGive(state_lock);
    xTaskNotifyGive(worker_task);
    return ESP_OK;
}

void camera_media_get_status(camera_media_status_t *status)
{
    xSemaphoreTake(state_lock, portMAX_DELAY);
    *status = current;
    if (current.recording == CAMERA_RECORD_ACTIVE && started_us) {
        status->seconds = (esp_timer_get_time() - started_us) / 1000000;
        const int64_t duration = esp_timer_get_time() - started_us;
        status->fps = duration > 0 ? static_cast<float>(current.frames) * 1000000 / duration : 0;
    }
    status->sd_mounted = sd_storage_is_mounted();
    xSemaphoreGive(state_lock);
}

bool camera_media_is_busy(void)
{
    xSemaphoreTake(state_lock, portMAX_DELAY);
    const bool busy = recording_busy(current.recording) || photo_busy(current.photo);
    xSemaphoreGive(state_lock);
    return busy;
}

bool camera_media_uses_path(const char *path)
{
    xSemaphoreTake(state_lock, portMAX_DELAY);
    const std::string root = std::string(sd_storage_root()) + "/Camera";
    bool used = false;
    if (recording_busy(current.recording)) {
        used = active_video.empty() ? ancestor(path, root + "/Videos") :
               ancestor(path, active_video) || ancestor(path, active_video + ".part") || ancestor(path, active_video + ".idx.part");
    }
    if (!used && photo_busy(current.photo)) {
        used = active_photo.empty() ? ancestor(path, root + "/Photos") :
               ancestor(path, active_photo) || ancestor(path, active_photo + ".part");
    }
    xSemaphoreGive(state_lock);
    return used;
}

bool camera_media_video_requested(void) { return record_wanted && !stop_requested; }
bool camera_media_photo_requested(void) { return photo_wanted.load(); }

void camera_media_submit_video(const uint8_t *jpeg, size_t length, int64_t timestamp_us)
{
    if (!record_wanted || stop_requested) return;
    bool accepted = false;
    if (xSemaphoreTake(queue_lock, 0) == pdTRUE) {
        unsigned slot;
        if (record_wanted && !stop_requested && xQueueReceive(free_frames, &slot, 0) == pdTRUE) {
            Frame &frame = frames[slot];
            if (length > frame.capacity) {
                const size_t capacity = std::min(CAMERA_FRAME_BYTES, (length + length / 4 + 4095) & ~size_t(4095));
                auto *data = length <= CAMERA_FRAME_BYTES ? static_cast<uint8_t *>(
                    heap_caps_realloc(frame.data, capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
                if (data) { frame.data = data; frame.capacity = capacity; }
            }
            if (length <= frame.capacity) {
                std::memcpy(frame.data, jpeg, length);
                frame.length = length;
                frame.timestamp = timestamp_us;
                accepted = xQueueSend(ready_frames, &slot, 0) == pdTRUE;
            }
            if (!accepted) xQueueSend(free_frames, &slot, 0);
        }
        xSemaphoreGive(queue_lock);
    }
    if (!accepted && record_wanted && !stop_requested) {
        xSemaphoreTake(state_lock, portMAX_DELAY);
        ++current.dropped;
        xSemaphoreGive(state_lock);
    }
    if (worker_task) xTaskNotifyGive(worker_task);
}

void camera_media_submit_photo(const uint8_t *jpeg, size_t length, int64_t timestamp_us)
{
    if (!photo_wanted) return;
    xSemaphoreTake(queue_lock, portMAX_DELAY);
    if (photo_wanted && !photo_ready) {
        auto *data = static_cast<uint8_t *>(heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (data) {
            std::memcpy(data, jpeg, length);
            pending_photo = {data, length, length, timestamp_us};
            photo_ready = true;
            photo_wanted = false;
            xSemaphoreTake(state_lock, portMAX_DELAY);
            current.photo = CAMERA_PHOTO_SAVING;
            text(current.photo_message, sizeof(current.photo_message), "正在保存 1080p 照片");
            xSemaphoreGive(state_lock);
        } else {
            photo_wanted = false;
            photo_cancelled = true;
        }
    }
    xSemaphoreGive(queue_lock);
    if (worker_task) xTaskNotifyGive(worker_task);
}

void camera_media_encoding_failed(bool photo)
{
    xSemaphoreTake(state_lock, portMAX_DELAY);
    if (photo && photo_busy(current.photo)) {
        photo_wanted = false;
        photo_cancelled = true;
        text(current.photo_message, sizeof(current.photo_message), "照片编码失败");
    } else if (!photo && recording_busy(current.recording)) {
        stop_requested = true;
        record_fault = true;
        current.recording = CAMERA_RECORD_STOPPING;
        text(current.video_message, sizeof(current.video_message), "录像编码失败，正在保存");
    }
    xSemaphoreGive(state_lock);
    if (worker_task) xTaskNotifyGive(worker_task);
}

void camera_media_capture_failed(void)
{
    if (photo_wanted) camera_media_encoding_failed(true);
    if (record_wanted) camera_media_encoding_failed(false);
}
