#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

#define INTERNAL_STORAGE_ROOT "/files"

// Serialize internal volume operations with the file manager and the upload handler.
void internal_storage_init(void);
bool internal_storage_lock(TickType_t timeout);
void internal_storage_unlock(void);
bool internal_storage_available(void);
bool internal_storage_is_mounted(void);
esp_err_t internal_storage_mount(void);
esp_err_t internal_storage_unmount(void);
esp_err_t internal_storage_format(void);
esp_err_t internal_storage_receive_file(httpd_req_t *request);

#ifdef __cplusplus
}
#endif
