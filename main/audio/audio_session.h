#pragma once

#include <stdbool.h>
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

void audio_session_init(void);
bool audio_session_available(void);
bool audio_session_take(TickType_t timeout);
void audio_session_release(void);

#ifdef __cplusplus
}
#endif
