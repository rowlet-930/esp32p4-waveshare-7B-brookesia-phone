#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CAMERA_RECORD_IDLE, CAMERA_RECORD_STARTING, CAMERA_RECORD_ACTIVE,
    CAMERA_RECORD_STOPPING, CAMERA_RECORD_SAVED, CAMERA_RECORD_ERROR,
} camera_record_state_t;

typedef enum {
    CAMERA_PHOTO_IDLE, CAMERA_PHOTO_PENDING, CAMERA_PHOTO_SAVING,
    CAMERA_PHOTO_SAVED, CAMERA_PHOTO_ERROR,
} camera_photo_state_t;

typedef struct {
    camera_record_state_t recording;
    camera_photo_state_t photo;
    unsigned seconds;
    uint32_t frames;
    uint32_t dropped;
    uint64_t bytes;
    float fps;
    bool sd_mounted;
    char video_file[160];
    char photo_file[160];
    char video_message[96];
    char photo_message[96];
} camera_media_status_t;

esp_err_t camera_media_record_start(void);
esp_err_t camera_media_record_stop(void);
esp_err_t camera_media_take_photo(void);
void camera_media_get_status(camera_media_status_t *status);
bool camera_media_is_busy(void);
bool camera_media_uses_path(const char *path);

// Called only by the capture task; writing to the card happens on another task.
bool camera_media_video_requested(void);
bool camera_media_photo_requested(void);
void camera_media_submit_video(const uint8_t *jpeg, size_t length, int64_t timestamp_us);
void camera_media_submit_photo(const uint8_t *jpeg, size_t length, int64_t timestamp_us);
void camera_media_encoding_failed(bool photo);
void camera_media_capture_failed(void);

#ifdef __cplusplus
}
#endif
