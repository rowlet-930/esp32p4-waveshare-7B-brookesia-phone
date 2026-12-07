#include "audio_session.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/semphr.h"

static StaticSemaphore_t buffer;
static SemaphoreHandle_t session;

void audio_session_init(void)
{
    // Reserve the I2S DMA rings before the display and Wi-Fi allocate their buffers.
    esp_err_t err = bsp_i2c_init();
    if (err == ESP_OK) {
        err = bsp_audio_init(NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGE("audio_session", "Audio initialization failed: %s", esp_err_to_name(err));
        return;
    }
    session = xSemaphoreCreateMutexStatic(&buffer);
}

bool audio_session_available(void)
{
    return session != NULL;
}

bool audio_session_take(TickType_t timeout)
{
    return session && xSemaphoreTake(session, timeout) == pdTRUE;
}

void audio_session_release(void)
{
    if (session) {
        xSemaphoreGive(session);
    }
}
