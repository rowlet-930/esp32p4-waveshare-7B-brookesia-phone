#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Serialize mount, unmount, and format with all users of the card.
const char *sd_storage_root(void);
bool sd_storage_is_mounted(void);
esp_err_t sd_storage_mount(void);
esp_err_t sd_storage_unmount(void);
esp_err_t sd_storage_format(void);

#ifdef __cplusplus
}
#endif
