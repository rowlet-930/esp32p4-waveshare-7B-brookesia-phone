#pragma once

#include <cstddef>
#include <cstdint>
#include "esp_err.h"

inline constexpr unsigned CAMERA_FRAME_WIDTH = 640;
inline constexpr unsigned CAMERA_FRAME_HEIGHT = 480;
inline constexpr size_t CAMERA_FRAME_BYTES = CAMERA_FRAME_WIDTH * CAMERA_FRAME_HEIGHT * sizeof(uint16_t);
inline constexpr size_t CAMERA_JPEG_CAPACITY = 2 * 1024 * 1024;

struct CameraSettings {
    int width = 1280;
    int height = 720;
    int quality = 80;
    int fps = 10;
    int brightness = 0;
    int contrast = 128;
    int saturation = 128;
    int hue = 0;
    int exposure_target = 80;
};

struct CameraControl {
    const char *key;
    int minimum;
    int maximum;
    int step;
    int default_value;
    bool supported;
};

struct CameraStatus {
    CameraSettings requested;
    CameraSettings active;
    CameraControl controls[5];
    uint32_t revision;
    uint32_t applied_revision;
    bool ready;
    unsigned sensor_width;
    unsigned sensor_height;
    float measured_fps;
    size_t jpeg_bytes;
    esp_err_t last_error;
};

bool camera_service_valid_resolution(int width, int height);
void camera_service_get_status(CameraStatus &status);
esp_err_t camera_service_set_settings(const CameraSettings &settings, unsigned timeout_ms = 3000);

// Capture starts on first use and remains available to local and remote consumers.
esp_err_t camera_service_start(bool jpeg = false);
bool camera_service_copy_preview(uint16_t *pixels, uint32_t &sequence);
// sequence is both an input cursor and the returned frame number. Slow clients skip frames.
esp_err_t camera_service_copy_jpeg(uint8_t *buffer, size_t capacity, size_t &length,
                                   uint32_t &sequence, int64_t &timestamp_us, unsigned timeout_ms);
