#include "internal_storage.h"

#include <stdint.h>
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_vfs_fat.h"
#include "freertos/semphr.h"

static const char *PARTITION_LABEL = "files";
static wl_handle_t mounted = WL_INVALID_HANDLE;
static StaticSemaphore_t mutex_storage;
static SemaphoreHandle_t mutex;

void internal_storage_init(void)
{
    mutex = xSemaphoreCreateMutexStatic(&mutex_storage);
}

bool internal_storage_lock(TickType_t timeout)
{
    return mutex && xSemaphoreTake(mutex, timeout) == pdTRUE;
}

void internal_storage_unlock(void)
{
    if (mutex) {
        xSemaphoreGive(mutex);
    }
}

static const esp_partition_t *storage_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, PARTITION_LABEL);
}

bool internal_storage_available(void)
{
    return storage_partition() != NULL;
}

bool internal_storage_is_mounted(void)
{
    return mounted != WL_INVALID_HANDLE;
}

static esp_err_t mount_fat(bool format_if_missing)
{
    const esp_vfs_fat_mount_config_t config = {
        .format_if_mount_failed = format_if_missing,
        .max_files = 6,
        .allocation_unit_size = 4096,
    };
    wl_handle_t handle;
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(INTERNAL_STORAGE_ROOT, PARTITION_LABEL, &config, &handle);
    if (err == ESP_OK) {
        mounted = handle;
    }
    return err;
}

static esp_err_t is_erased(const esp_partition_t *part, bool *erased)
{
    enum { WORDS_PER_READ = 1024 };
    uint32_t *buffer = heap_caps_malloc(WORDS_PER_READ * sizeof(*buffer), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) {
        return ESP_ERR_NO_MEM;
    }
    *erased = true;
    esp_err_t err = ESP_OK;
    for (size_t offset = 0; offset < part->size && *erased; offset += WORDS_PER_READ * sizeof(*buffer)) {
        err = esp_partition_read(part, offset, buffer, WORDS_PER_READ * sizeof(*buffer));
        if (err != ESP_OK) {
            break;
        }
        for (size_t i = 0; i < WORDS_PER_READ; ++i) {
            if (buffer[i] != UINT32_MAX) {
                *erased = false;
                break;
            }
        }
    }
    free(buffer);
    return err;
}

esp_err_t internal_storage_mount(void)
{
    if (internal_storage_is_mounted()) {
        return ESP_OK;
    }
    const esp_partition_t *part = storage_partition();
    if (!part) {
        return ESP_ERR_NOT_FOUND;
    }
    bool erased;
    const esp_err_t err = is_erased(part, &erased);
    return err == ESP_OK ? mount_fat(erased) : err;
}

esp_err_t internal_storage_unmount(void)
{
    if (!internal_storage_is_mounted()) {
        return ESP_OK;
    }
    const esp_err_t err = esp_vfs_fat_spiflash_unmount_rw_wl(INTERNAL_STORAGE_ROOT, mounted);
    if (err == ESP_OK) {
        mounted = WL_INVALID_HANDLE;
    }
    return err;
}

esp_err_t internal_storage_format(void)
{
    const esp_partition_t *part = storage_partition();
    if (!part) {
        return ESP_ERR_NOT_FOUND;
    }
    if (internal_storage_is_mounted()) {
        const esp_err_t err = esp_vfs_fat_spiflash_unmount_rw_wl(INTERNAL_STORAGE_ROOT, mounted);
        if (err != ESP_OK) {
            return err;
        }
        mounted = WL_INVALID_HANDLE;
    }
    const esp_err_t err = esp_partition_erase_range(part, 0, part->size);
    if (err != ESP_OK) {
        return err;
    }
    return mount_fat(true);
}
