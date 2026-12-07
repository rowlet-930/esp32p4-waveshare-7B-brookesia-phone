#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

void phone_ota_on_connected(void);
bool phone_ota_is_uploading(void);

#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
enum { PHONE_OTA_CODE_LENGTH = 12 };
esp_err_t phone_ota_arm(char code[PHONE_OTA_CODE_LENGTH + 1]);
#endif

#ifdef __cplusplus
}
#endif
