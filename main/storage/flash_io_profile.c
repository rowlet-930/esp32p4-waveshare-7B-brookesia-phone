#include "flash_io_profile.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "wear_levelling.h"

static atomic_bool active;
static portMUX_TYPE stats_lock = portMUX_INITIALIZER_UNLOCKED;
static flash_io_profile_t stats;

void flash_io_profile_begin(void)
{
    portENTER_CRITICAL(&stats_lock);
    stats = (flash_io_profile_t){0};
    atomic_store(&active, true);
    portEXIT_CRITICAL(&stats_lock);
}

flash_io_profile_t flash_io_profile_end(void)
{
    portENTER_CRITICAL(&stats_lock);
    atomic_store(&active, false);
    flash_io_profile_t result = stats;
    portEXIT_CRITICAL(&stats_lock);
    return result;
}

esp_err_t __real_wl_erase_range(wl_handle_t handle, size_t start, size_t size);
esp_err_t __real_wl_write(wl_handle_t handle, size_t start, const void *src, size_t size);
esp_err_t __real_esp_partition_erase_range(const esp_partition_t *partition, size_t start, size_t size);

esp_err_t __wrap_esp_partition_erase_range(const esp_partition_t *partition, size_t start, size_t size)
{
    const bool capture = atomic_load(&active) && partition && strcmp(partition->label, "files") == 0;
    const esp_err_t result = __real_esp_partition_erase_range(partition, start, size);
    if (capture) {
        const size_t address = partition->address + start;
        const size_t to_alignment = (65536 - address % 65536) % 65536;
        const size_t prefix = to_alignment < size ? to_alignment : size;
        const uint32_t blocks = (size - prefix) / 65536;
        portENTER_CRITICAL(&stats_lock);
        ++stats.physical_erase_calls;
        if (size > stats.physical_erase_max_bytes) stats.physical_erase_max_bytes = size;
        stats.block64k_eligible += blocks;
        stats.sector4k_eligible += (size - blocks * 65536) / 4096;
        portEXIT_CRITICAL(&stats_lock);
    }
    return result;
}

esp_err_t __wrap_wl_erase_range(wl_handle_t handle, size_t start, size_t size)
{
    if (!atomic_load(&active)) return __real_wl_erase_range(handle, start, size);
    const int64_t begin = esp_timer_get_time();
    const esp_err_t result = __real_wl_erase_range(handle, start, size);
    const int64_t elapsed = esp_timer_get_time() - begin;
    portENTER_CRITICAL(&stats_lock);
    stats.erase_us += elapsed;
    ++stats.erase_calls;
    stats.erase_bytes += size;
    portEXIT_CRITICAL(&stats_lock);
    return result;
}

esp_err_t __wrap_wl_write(wl_handle_t handle, size_t start, const void *src, size_t size)
{
    if (!atomic_load(&active)) return __real_wl_write(handle, start, src, size);
    const int64_t begin = esp_timer_get_time();
    const esp_err_t result = __real_wl_write(handle, start, src, size);
    const int64_t elapsed = esp_timer_get_time() - begin;
    portENTER_CRITICAL(&stats_lock);
    stats.write_us += elapsed;
    ++stats.write_calls;
    stats.write_bytes += size;
    portEXIT_CRITICAL(&stats_lock);
    return result;
}
