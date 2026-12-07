#include "camera_service.hpp"
#include "camera_media.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bsp/esp-bsp.h"
#include "driver/jpeg_encode.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "phone_ota.h"

namespace {
constexpr char TAG[] = "camera_service";
constexpr unsigned PREVIEW_WIDTH = CAMERA_FRAME_WIDTH;
constexpr unsigned PREVIEW_HEIGHT = CAMERA_FRAME_HEIGHT;
constexpr unsigned BUFFER_COUNT = 2;
constexpr uint32_t VIDEO_FLAGS = ESP_VIDEO_INIT_FLAGS_MIPI_CSI | ESP_VIDEO_INIT_FLAGS_ISP;

class CameraStream {
public:
    CameraStream() = default;
    CameraStream(const CameraStream &) = delete;
    CameraStream &operator=(const CameraStream &) = delete;
    ~CameraStream();

    bool start();
    bool dequeue(v4l2_buffer &frame) const;
    bool requeue(v4l2_buffer &frame) const;
    bool copy_frame(const v4l2_buffer &frame, uint16_t *output) const;
    const uint8_t *frame_pixels(const v4l2_buffer &frame) const;
    unsigned width() const { return _source_width; }
    unsigned height() const { return _source_height; }
    unsigned stride() const { return _source_stride; }
    bool apply_controls(const CameraSettings &settings, const CameraControl *controls) const;
    void query_controls(CameraControl *controls) const;

private:
    bool command(unsigned long request, void *argument, const char *operation) const;

    struct Buffer {
        void *data = nullptr;
        size_t length = 0;
    };

    std::array<Buffer, BUFFER_COUNT> _buffers{};
    std::array<unsigned, PREVIEW_WIDTH> _source_column{};
    unsigned _source_height = 0;
    unsigned _source_width = 0;
    unsigned _source_stride = 0;
    unsigned _width = 0;
    unsigned _height = 0;
    int _fd = -1;
    int _isp_fd = -1;
    bool _initialized = false;
    bool _streaming = false;
};

CameraStream::~CameraStream()
{
    if (_streaming) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        command(VIDIOC_STREAMOFF, &type, "stop stream");
    }
    for (const auto &buffer : _buffers) {
        if (buffer.data && buffer.data != MAP_FAILED) {
            munmap(buffer.data, buffer.length);
        }
    }
    if (_isp_fd >= 0) ::close(_isp_fd);
    if (_fd >= 0) {
        ::close(_fd);
    }
    if (_initialized) {
        const esp_err_t result = esp_video_deinit_with_flags(VIDEO_FLAGS);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "Video deinit: %s", esp_err_to_name(result));
        }
    }
}

bool CameraStream::command(unsigned long request, void *argument, const char *operation) const
{
    if (ioctl(_fd, static_cast<int>(request), argument) == 0) {
        return true;
    }
    ESP_LOGW(TAG, "%s failed (errno %d)", operation, errno);
    return false;
}

bool CameraStream::start()
{
    const auto bus = bsp_i2c_get_handle();
    if (!bus) {
        ESP_LOGE(TAG, "Camera control bus unavailable");
        return false;
    }
    const esp_video_init_csi_config_t csi = {
        .sccb_config = {.init_sccb = false, .i2c_handle = bus, .freq = 100000},
        .reset_pin = GPIO_NUM_NC,
        .pwdn_pin = GPIO_NUM_NC,
        // The display BSP already powers the shared MIPI PHY supply.
        .dont_init_ldo = true,
    };
    const esp_video_init_config_t config = {.csi = &csi};
    const esp_err_t result = esp_video_init_with_flags(&config, VIDEO_FLAGS);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Video init: %s", esp_err_to_name(result));
        return false;
    }
    _initialized = true;

    _fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDWR);
    if (_fd < 0) {
        ESP_LOGE(TAG, "Open CSI device failed (errno %d)", errno);
        return false;
    }
    v4l2_format format = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    if (!command(VIDIOC_G_FMT, &format, "get capture format")) {
        return false;
    }
    const auto &pixels = format.fmt.pix;
    if (pixels.pixelformat != V4L2_PIX_FMT_RGB565 || !pixels.width || !pixels.height) {
        ESP_LOGE(TAG, "Unsupported capture format: %.4s, %lux%lu",
                 reinterpret_cast<const char *>(&pixels.pixelformat),
                 static_cast<unsigned long>(pixels.width), static_cast<unsigned long>(pixels.height));
        return false;
    }
    _source_width = pixels.width;
    _source_height = pixels.height;
    _source_stride = std::max<size_t>(pixels.bytesperline, pixels.width * sizeof(uint16_t));
    _width = std::max(1U, std::min<unsigned>(PREVIEW_WIDTH, PREVIEW_HEIGHT * pixels.width / pixels.height));
    _height = std::max(1U, std::min<unsigned>(PREVIEW_HEIGHT, PREVIEW_WIDTH * pixels.height / pixels.width));
    for (unsigned x = 0; x < _width; ++x) {
        _source_column[x] = x * pixels.width / _width;
    }

    v4l2_requestbuffers request = {.count = BUFFER_COUNT, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                   .memory = V4L2_MEMORY_MMAP};
    if (!command(VIDIOC_REQBUFS, &request, "request frame buffers") ||
            request.count < 2 || request.count > _buffers.size()) {
        return false;
    }
    for (unsigned i = 0; i < request.count; ++i) {
        v4l2_buffer frame = {.index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        if (!command(VIDIOC_QUERYBUF, &frame, "query frame buffer")) {
            return false;
        }
        auto &buffer = _buffers[i];
        buffer.length = frame.length;
        buffer.data = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, _fd, frame.m.offset);
        if (!buffer.data || buffer.data == MAP_FAILED) {
            ESP_LOGE(TAG, "Map frame buffer failed (errno %d)", errno);
            return false;
        }
        if (!requeue(frame)) {
            return false;
        }
    }

    timeval timeout = {.tv_sec = 0, .tv_usec = 500000};
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    _streaming = command(VIDIOC_S_DQBUF_TIMEOUT, &timeout, "set frame timeout") &&
                 command(VIDIOC_STREAMON, &type, "start stream");
    if (_streaming) {
        _isp_fd = open(ESP_VIDEO_ISP1_DEVICE_NAME, O_RDWR);
        ESP_LOGI(TAG, "CSI streaming %lux%lu RGB565", static_cast<unsigned long>(pixels.width),
                 static_cast<unsigned long>(pixels.height));
    }
    return _streaming;
}

bool CameraStream::dequeue(v4l2_buffer &frame) const
{
    frame = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    return command(VIDIOC_DQBUF, &frame, "dequeue frame");
}

bool CameraStream::requeue(v4l2_buffer &frame) const
{
    return command(VIDIOC_QBUF, &frame, "queue frame");
}

const uint8_t *CameraStream::frame_pixels(const v4l2_buffer &frame) const
{
    const size_t required = static_cast<size_t>(_source_stride) * _source_height;
    if (!(frame.flags & V4L2_BUF_FLAG_DONE) || (frame.flags & V4L2_BUF_FLAG_ERROR) ||
            frame.index >= _buffers.size() || frame.bytesused < required) {
        return nullptr;
    }
    const auto &buffer = _buffers[frame.index];
    if (!buffer.data || buffer.length < required) {
        return nullptr;
    }
    return static_cast<const uint8_t *>(buffer.data);
}

bool CameraStream::copy_frame(const v4l2_buffer &frame, uint16_t *output) const
{
    const auto *source = frame_pixels(frame);
    if (!source) return false;
    output += ((PREVIEW_HEIGHT - _height) / 2) * PREVIEW_WIDTH + (PREVIEW_WIDTH - _width) / 2;
    for (unsigned y = 0; y < _height; ++y) {
        const auto *row = reinterpret_cast<const uint16_t *>(source + (y * _source_height / _height) * _source_stride);
        for (unsigned x = 0; x < _width; ++x) {
            output[x] = row[_source_column[x]];
        }
        output += PREVIEW_WIDTH;
    }
    return true;
}

constexpr uint32_t CONTROL_IDS[] = {
    V4L2_CID_BRIGHTNESS, V4L2_CID_CONTRAST, V4L2_CID_SATURATION, V4L2_CID_HUE, V4L2_CID_EXPOSURE,
};

void CameraStream::query_controls(CameraControl *controls) const
{
    for (unsigned i = 0; i < 5; ++i) {
        const int fd = i < 4 ? _isp_fd : _fd;
        v4l2_query_ext_ctrl query = {.id = CONTROL_IDS[i]};
        controls[i].supported = fd >= 0 && ioctl(fd, VIDIOC_QUERY_EXT_CTRL, &query) == 0 &&
                                !(query.flags & (V4L2_CTRL_FLAG_DISABLED | V4L2_CTRL_FLAG_READ_ONLY));
        if (controls[i].supported) {
            controls[i].minimum = query.minimum;
            controls[i].maximum = query.maximum;
            controls[i].step = query.step ? query.step : 1;
            controls[i].default_value = query.default_value;
        }
    }
}

bool CameraStream::apply_controls(const CameraSettings &settings, const CameraControl *controls) const
{
    const int values[] = {settings.brightness, settings.contrast, settings.saturation,
                          settings.hue, settings.exposure_target};
    for (unsigned i = 0; i < 5; ++i) {
        if (!controls[i].supported) {
            if (values[i] != controls[i].default_value) return false;
            continue;
        }
        v4l2_ext_control control = {.id = CONTROL_IDS[i], .value = values[i]};
        v4l2_ext_controls request = {.ctrl_class = V4L2_CTRL_CLASS_USER, .count = 1, .controls = &control};
        if (ioctl(i < 4 ? _isp_fd : _fd, VIDIOC_S_EXT_CTRLS, &request) != 0) {
            ESP_LOGW(TAG, "Set control %lu failed (errno %d)", static_cast<unsigned long>(CONTROL_IDS[i]), errno);
            return false;
        }
    }
    return true;
}

StaticSemaphore_t start_lock_storage;
StaticSemaphore_t raw_lock_storage;
StaticSemaphore_t jpeg_lock_storage;
StaticSemaphore_t settings_lock_storage;
const SemaphoreHandle_t start_lock = xSemaphoreCreateMutexStatic(&start_lock_storage);
const SemaphoreHandle_t raw_lock = xSemaphoreCreateMutexStatic(&raw_lock_storage);
const SemaphoreHandle_t jpeg_lock = xSemaphoreCreateMutexStatic(&jpeg_lock_storage);
const SemaphoreHandle_t settings_lock = xSemaphoreCreateMutexStatic(&settings_lock_storage);
TaskHandle_t capture_worker = nullptr;
uint16_t *latest_raw = nullptr;
uint8_t *latest_jpeg = nullptr;
uint32_t raw_sequence = 0;
uint32_t jpeg_sequence = 0;
int64_t raw_timestamp = 0;
int64_t jpeg_timestamp = 0;
size_t jpeg_length = 0;
float measured_fps = 0;
std::atomic<bool> jpeg_requested{false};
std::atomic<TickType_t> last_jpeg_request{0};
CameraSettings requested_settings;
CameraSettings active_settings;
CameraControl control_info[] = {
    {"brightness", -128, 127, 1, 0, false},
    {"contrast", 0, 255, 1, 128, false},
    {"saturation", 0, 255, 1, 128, false},
    {"hue", 0, 360, 1, 0, false},
    {"exposure_target", 2, 235, 1, 80, false},
};
uint32_t settings_revision = 1;
uint32_t applied_revision = 0;
uint32_t finished_revision = 0;
esp_err_t settings_error = ESP_OK;
bool capture_ready = false;
unsigned sensor_width = 0;
unsigned sensor_height = 0;

enum class EncodeTarget { Network, Video, Photo };

class JpegEncoder {
public:
    ~JpegEncoder()
    {
        if (_encoder) jpeg_del_encoder_engine(_encoder);
        for (auto &input : _inputs) heap_caps_free(input.data);
        heap_caps_free(_output);
        heap_caps_free(_columns);
    }

    bool encode(const CameraStream &stream, const v4l2_buffer &frame, const CameraSettings &settings,
                int64_t timestamp, EncodeTarget target = EncodeTarget::Network)
    {
        const uint8_t *source = stream.frame_pixels(frame);
        if (!source) return false;
        if (!_output) {
            const jpeg_encode_memory_alloc_cfg_t config = {.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER};
            _output = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(CAMERA_JPEG_CAPACITY, &config, &_output_capacity));
        }
        if (!_encoder) {
            const jpeg_encode_engine_cfg_t config = {.timeout_ms = 500};
            if (jpeg_new_encoder_engine(&config, &_encoder) != ESP_OK) return false;
        }
        if (!_output) return false;
        const bool native = settings.width == static_cast<int>(stream.width()) &&
                            settings.height == static_cast<int>(stream.height()) &&
                            stream.stride() == stream.width() * sizeof(uint16_t);
        auto &input = _inputs[target == EncodeTarget::Video ? 1 : 0];
        if (target == EncodeTarget::Network && native && input.data) {
            heap_caps_free(input.data);
            input = {};
        }
        const size_t input_bytes = static_cast<size_t>(settings.width) * settings.height * sizeof(uint16_t);
        if (!native) {
            if (input.width != settings.width || input.height != settings.height) {
                heap_caps_free(input.data);
                input = {.width = settings.width, .height = settings.height};
            }
            if (!input.data) {
                const jpeg_encode_memory_alloc_cfg_t config = {.buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER};
                size_t capacity = 0;
                input.data = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(input_bytes, &config, &capacity));
            }
            if (!_columns) _columns = static_cast<uint16_t *>(heap_caps_malloc(1920 * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
            if (!input.data || !_columns) return false;
            const unsigned width = std::min<unsigned>(settings.width, settings.height * stream.width() / stream.height());
            const unsigned height = std::min<unsigned>(settings.height, settings.width * stream.height() / stream.width());
            for (unsigned x = 0; x < width; ++x) _columns[x] = x * stream.width() / width;
            auto *output = reinterpret_cast<uint16_t *>(input.data) +
                           ((settings.height - height) / 2) * settings.width + (settings.width - width) / 2;
            for (unsigned y = 0; y < height; ++y) {
                const auto *row = reinterpret_cast<const uint16_t *>(source + (y * stream.height() / height) * stream.stride());
                for (unsigned x = 0; x < width; ++x) output[x] = row[_columns[x]];
                output += settings.width;
            }
            source = input.data;
        }
        const jpeg_encode_cfg_t config = {
            .height = static_cast<uint32_t>(settings.height),
            .width = static_cast<uint32_t>(settings.width),
            .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
            .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
            .image_quality = static_cast<uint32_t>(settings.quality),
        };
        uint32_t length = 0;
        const esp_err_t err = jpeg_encoder_process(_encoder, &config, source, input_bytes,
                                                   _output, _output_capacity, &length);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "JPEG encode failed: %s", esp_err_to_name(err));
            return false;
        }
        if (!length || length > CAMERA_JPEG_CAPACITY) return false;
        if (target == EncodeTarget::Video) {
            camera_media_submit_video(_output, length, timestamp);
            return true;
        }
        if (target == EncodeTarget::Photo) {
            camera_media_submit_photo(_output, length, timestamp);
            return true;
        }
        if (length && length <= CAMERA_JPEG_CAPACITY && xSemaphoreTake(jpeg_lock, pdMS_TO_TICKS(10)) == pdTRUE) {
            std::memcpy(latest_jpeg, _output, length);
            if (jpeg_timestamp && timestamp > jpeg_timestamp) {
                const float fps = 1000000.0f / (timestamp - jpeg_timestamp);
                measured_fps = measured_fps ? measured_fps * 0.75f + fps * 0.25f : fps;
            }
            jpeg_length = length;
            jpeg_timestamp = timestamp;
            if (++jpeg_sequence == 0) ++jpeg_sequence;
            xSemaphoreGive(jpeg_lock);
        }
        return true;
    }

private:
    jpeg_encoder_handle_t _encoder = nullptr;
    struct Input {
        uint8_t *data = nullptr;
        int width = 0;
        int height = 0;
    };
    std::array<Input, 2> _inputs{};
    uint8_t *_output = nullptr;
    uint16_t *_columns = nullptr;
    size_t _output_capacity = 0;
};

void capture_task(void *)
{
    JpegEncoder encoder;
    auto *preview = static_cast<uint16_t *>(heap_caps_aligned_calloc(
        64, 1, CAMERA_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    while (!preview) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        preview = static_cast<uint16_t *>(heap_caps_aligned_calloc(
            64, 1, CAMERA_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    for (;;) {
        {
            CameraStream stream;
            if (stream.start()) {
                CameraControl controls[5];
                std::memcpy(controls, control_info, sizeof(controls));
                stream.query_controls(controls);
                xSemaphoreTake(settings_lock, portMAX_DELAY);
                std::memcpy(control_info, controls, sizeof(controls));
                sensor_width = stream.width();
                sensor_height = stream.height();
                xSemaphoreGive(settings_lock);
                uint32_t processed_revision = 0;
                CameraSettings settings;
                int64_t last_frame = esp_timer_get_time();
                int64_t last_preview = 0;
                int64_t last_encoded = 0;
                int64_t last_recorded = 0;
                bool healthy = true;
                while (healthy) {
                    xSemaphoreTake(settings_lock, portMAX_DELAY);
                    const CameraSettings desired = requested_settings;
                    const uint32_t revision = settings_revision;
                    xSemaphoreGive(settings_lock);
                    if (revision != processed_revision) {
                        const bool ok = desired.width <= static_cast<int>(stream.width()) &&
                                        desired.height <= static_cast<int>(stream.height()) &&
                                        stream.apply_controls(desired, controls);
                        if (ok) {
                            settings = desired;
                            xSemaphoreTake(jpeg_lock, portMAX_DELAY);
                            jpeg_length = 0;
                            jpeg_timestamp = 0;
                            measured_fps = 0;
                            xSemaphoreGive(jpeg_lock);
                            last_encoded = 0;
                        } else {
                            stream.apply_controls(settings, controls);
                        }
                        xSemaphoreTake(settings_lock, portMAX_DELAY);
                        if (ok) {
                            active_settings = settings;
                            applied_revision = revision;
                        } else if (settings_revision == revision) {
                            requested_settings = active_settings;
                        }
                        capture_ready = ok || capture_ready;
                        settings_error = ok ? ESP_OK : ESP_FAIL;
                        finished_revision = revision;
                        xSemaphoreGive(settings_lock);
                        processed_revision = revision;
                    }
                    v4l2_buffer frame{};
                    if (stream.dequeue(frame)) {
                        const int64_t now = esp_timer_get_time();
                        if (stream.frame_pixels(frame)) {
                            last_frame = now;
                            if (!phone_ota_is_uploading()) {
                                if (now - last_preview >= 66667 && stream.copy_frame(frame, preview)) {
                                    if (xSemaphoreTake(raw_lock, 0) == pdTRUE) {
                                        std::memcpy(latest_raw, preview, CAMERA_FRAME_BYTES);
                                        raw_timestamp = now;
                                        if (++raw_sequence == 0) ++raw_sequence;
                                        xSemaphoreGive(raw_lock);
                                    }
                                    last_preview = now;
                                }
                                if (camera_media_photo_requested()) {
                                    CameraSettings photo = settings;
                                    photo.width = 1920;
                                    photo.height = 1080;
                                    photo.quality = 90;
                                    if (!encoder.encode(stream, frame, photo, now, EncodeTarget::Photo)) {
                                        camera_media_encoding_failed(true);
                                    }
                                }
                                if (camera_media_video_requested() && now - last_recorded >= 100000) {
                                    CameraSettings video = settings;
                                    video.width = 640;
                                    video.height = 480;
                                    video.quality = 75;
                                    if (!encoder.encode(stream, frame, video, now, EncodeTarget::Video)) {
                                        camera_media_encoding_failed(false);
                                    }
                                    last_recorded = now;
                                }
                                if (jpeg_requested && now - last_encoded >= 1000000 / settings.fps &&
                                        xTaskGetTickCount() - last_jpeg_request.load() <= pdMS_TO_TICKS(3000)) {
                                    // The CSI buffer stays owned until hardware JPEG finishes.
                                    // Network clients only access a separate compressed copy.
                                    encoder.encode(stream, frame, settings, now);
                                    last_encoded = now;
                                }
                            }
                        }
                        healthy = stream.requeue(frame);
                    }
                    if (!phone_ota_is_uploading() && esp_timer_get_time() - last_frame > 3000000) {
                        ESP_LOGE(TAG, "Capture timed out; restarting camera");
                        healthy = false;
                    }
                }
            }
        }
        camera_media_capture_failed();
        xSemaphoreTake(settings_lock, portMAX_DELAY);
        capture_ready = false;
        settings_error = ESP_FAIL;
        xSemaphoreGive(settings_lock);
        xSemaphoreTake(raw_lock, portMAX_DELAY);
        raw_timestamp = 0;
        xSemaphoreGive(raw_lock);
        xSemaphoreTake(jpeg_lock, portMAX_DELAY);
        jpeg_length = 0;
        xSemaphoreGive(jpeg_lock);
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

} // namespace

bool camera_service_valid_resolution(int width, int height)
{
    return (width == 320 && height == 240) || (width == 640 && height == 480) ||
           (width == 640 && height == 360) || (width == 960 && height == 540) ||
           (width == 1280 && height == 720) || (width == 1920 && height == 1080);
}

esp_err_t camera_service_start(bool jpeg)
{
    xSemaphoreTake(start_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (!latest_raw) {
        latest_raw = static_cast<uint16_t *>(heap_caps_malloc(CAMERA_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (jpeg && !latest_jpeg) {
        latest_jpeg = static_cast<uint8_t *>(heap_caps_malloc(CAMERA_JPEG_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (!latest_raw || (jpeg && !latest_jpeg)) {
        err = ESP_ERR_NO_MEM;
    } else {
        if (jpeg) {
            last_jpeg_request = xTaskGetTickCount();
            jpeg_requested = true;
        }
        if (!capture_worker && xTaskCreateWithCaps(capture_task, "camera_capture", 8192, nullptr, 4, &capture_worker,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) err = ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(start_lock);
    return err;
}

bool camera_service_copy_preview(uint16_t *pixels, uint32_t &sequence)
{
    if (xSemaphoreTake(raw_lock, 0) != pdTRUE) return false;
    const bool available = latest_raw && raw_sequence && raw_timestamp && raw_sequence != sequence &&
                           esp_timer_get_time() - raw_timestamp < 2000000;
    if (available) {
        std::memcpy(pixels, latest_raw, CAMERA_FRAME_BYTES);
        sequence = raw_sequence;
    }
    xSemaphoreGive(raw_lock);
    return available;
}

esp_err_t camera_service_copy_jpeg(uint8_t *buffer, size_t capacity, size_t &length,
                                   uint32_t &sequence, int64_t &timestamp_us, unsigned timeout_ms)
{
    const esp_err_t err = camera_service_start(true);
    if (err != ESP_OK) return err;
    const TickType_t started = xTaskGetTickCount();
    do {
        if (phone_ota_is_uploading()) return ESP_ERR_INVALID_STATE;
        last_jpeg_request = xTaskGetTickCount();
        if (xSemaphoreTake(jpeg_lock, pdMS_TO_TICKS(10)) == pdTRUE) {
            const bool available = jpeg_length && jpeg_sequence != sequence &&
                                   esp_timer_get_time() - jpeg_timestamp < 2000000;
            if (available) {
                length = jpeg_length;
                if (jpeg_length <= capacity) {
                    std::memcpy(buffer, latest_jpeg, jpeg_length);
                    sequence = jpeg_sequence;
                    timestamp_us = jpeg_timestamp;
                }
            }
            const bool too_small = available && jpeg_length > capacity;
            xSemaphoreGive(jpeg_lock);
            if (too_small) return ESP_ERR_INVALID_SIZE;
            if (available) return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    } while (xTaskGetTickCount() - started < pdMS_TO_TICKS(timeout_ms));
    return ESP_ERR_TIMEOUT;
}

void camera_service_get_status(CameraStatus &status)
{
    const esp_err_t started = camera_service_start();
    xSemaphoreTake(settings_lock, portMAX_DELAY);
    status.requested = requested_settings;
    status.active = active_settings;
    std::memcpy(status.controls, control_info, sizeof(control_info));
    status.revision = settings_revision;
    status.applied_revision = applied_revision;
    status.ready = capture_ready;
    status.sensor_width = sensor_width;
    status.sensor_height = sensor_height;
    status.last_error = started == ESP_OK ? settings_error : started;
    xSemaphoreGive(settings_lock);
    xSemaphoreTake(jpeg_lock, portMAX_DELAY);
    status.jpeg_bytes = jpeg_length;
    status.measured_fps = esp_timer_get_time() - jpeg_timestamp < 2000000 ? measured_fps : 0;
    xSemaphoreGive(jpeg_lock);
}

esp_err_t camera_service_set_settings(const CameraSettings &settings, unsigned timeout_ms)
{
    if (!camera_service_valid_resolution(settings.width, settings.height) || settings.quality < 20 || settings.quality > 90 ||
            settings.fps < 1 || settings.fps > 15) return ESP_ERR_INVALID_ARG;
    const esp_err_t err = camera_service_start();
    if (err != ESP_OK) return err;
    xSemaphoreTake(settings_lock, portMAX_DELAY);
    const int values[] = {settings.brightness, settings.contrast, settings.saturation, settings.hue, settings.exposure_target};
    for (unsigned i = 0; i < 5; ++i) {
        const auto &control = control_info[i];
        if (values[i] < control.minimum || values[i] > control.maximum ||
                (values[i] - control.minimum) % control.step) {
            xSemaphoreGive(settings_lock);
            return ESP_ERR_INVALID_ARG;
        }
        if (capture_ready && !control.supported && values[i] != control.default_value) {
            xSemaphoreGive(settings_lock);
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    requested_settings = settings;
    if (++settings_revision == 0) ++settings_revision;
    const uint32_t revision = settings_revision;
    xSemaphoreGive(settings_lock);
    const TickType_t started = xTaskGetTickCount();
    do {
        xSemaphoreTake(settings_lock, portMAX_DELAY);
        const bool finished = finished_revision == revision;
        const esp_err_t result = settings_error;
        xSemaphoreGive(settings_lock);
        if (finished) return result;
        vTaskDelay(pdMS_TO_TICKS(10));
    } while (xTaskGetTickCount() - started < pdMS_TO_TICKS(timeout_ms));
    return ESP_ERR_TIMEOUT;
}

