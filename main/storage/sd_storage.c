#include "sd_storage.h"

#include <stdlib.h>
#include "bsp/esp-bsp.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sd_storage";
static sdmmc_card_t *card;
static sd_pwr_ctrl_handle_t power;
static void *dma_buffer;
enum { CARD_DMA_BUFFER_SIZE = 512, CARD_DMA_ALIGNMENT = 128 };
static const gpio_num_t CARD_POWER_ENABLE = GPIO_NUM_45; // Active-low switch on the 7B board.

// The TF socket uses the fixed pins of slot 0. Hosted Wi-Fi uses slot 1.
static const sdmmc_slot_config_t card_slot = {
    .cd = SDMMC_SLOT_NO_CD,
    .wp = SDMMC_SLOT_NO_WP,
    .width = 1,
};

// Route multi-sector I/O through the driver's reusable single-sector DMA buffer.
static bool card_buffer_aligned(int slot, const void *buffer, size_t size)
{
    return size <= CARD_DMA_BUFFER_SIZE && sdmmc_host_check_buffer_alignment(slot, buffer, size);
}

static esp_err_t card_host(sdmmc_host_t *host)
{
    gpio_set_level(CARD_POWER_ENABLE, 1);
    esp_err_t err = gpio_set_direction(CARD_POWER_ENABLE, GPIO_MODE_OUTPUT);
    if (err != ESP_OK) {
        return err;
    }
    // Reset the card's bus mode across software reboots and remounts.
    vTaskDelay(pdMS_TO_TICKS(40));
    dma_buffer = heap_caps_aligned_alloc(CARD_DMA_ALIGNMENT, CARD_DMA_BUFFER_SIZE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    if (!card_buffer_aligned(SDMMC_HOST_SLOT_0, dma_buffer, CARD_DMA_BUFFER_SIZE)) {
        free(dma_buffer);
        dma_buffer = heap_caps_aligned_alloc(CARD_DMA_ALIGNMENT, CARD_DMA_BUFFER_SIZE,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    if (!dma_buffer) {
        return ESP_ERR_NO_MEM;
    }
    const sd_pwr_ctrl_ldo_config_t ldo = {.ldo_chan_id = 4};
    err = sd_pwr_ctrl_new_on_chip_ldo(&ldo, &power);
    if (err != ESP_OK) {
        free(dma_buffer);
        dma_buffer = NULL;
        return err;
    }
    err = sd_pwr_ctrl_set_io_voltage(power, 3300);
    if (err != ESP_OK) {
        sd_pwr_ctrl_del_on_chip_ldo(power);
        power = NULL;
        free(dma_buffer);
        dma_buffer = NULL;
        return err;
    }

    gpio_set_level(CARD_POWER_ENABLE, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    *host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
    host->slot = SDMMC_HOST_SLOT_0;
    host->max_freq_khz = 10000;
    host->pwr_ctrl_handle = power;
    host->dma_aligned_buffer = dma_buffer;
    host->unaligned_multi_block_rw_max_chunk_size = 1;
    host->check_buffer_alignment = card_buffer_aligned;
    return ESP_OK;
}

static void release_card_host(void)
{
    gpio_set_level(CARD_POWER_ENABLE, 1);
    sd_pwr_ctrl_del_on_chip_ldo(power);
    power = NULL;
    free(dma_buffer);
    dma_buffer = NULL;
}

const char *sd_storage_root(void)
{
    return BSP_SD_MOUNT_POINT;
}

bool sd_storage_is_mounted(void)
{
    return card != NULL;
}

esp_err_t sd_storage_mount(void)
{
    if (card) {
        return ESP_OK;
    }
    const esp_vfs_fat_mount_config_t config = {
        .max_files = 6,
        .disk_status_check_enable = true,
    };
    esp_err_t err;
    for (int attempt = 0; attempt < 2; ++attempt) {
        sdmmc_host_t host;
        err = card_host(&host);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Prepare TF host failed: %s", esp_err_to_name(err));
            return err;
        }
        sdmmc_card_t *mounted;
        err = esp_vfs_fat_sdmmc_mount(BSP_SD_MOUNT_POINT, &host, &card_slot, &config, &mounted);
        if (err == ESP_OK) {
            card = mounted;
            ESP_LOGI(TAG, "TF mounted at %s", BSP_SD_MOUNT_POINT);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Mount TF failed: %s, PSRAM free %u, internal free %u",
                 esp_err_to_name(err), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        release_card_host();
        if (err != ESP_ERR_TIMEOUT) {
            break;
        }
    }
    return err;
}

esp_err_t sd_storage_unmount(void)
{
    if (!card) {
        return ESP_OK;
    }
    esp_err_t err = esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, card);
    card = NULL;
    release_card_host();
    return err;
}

static esp_err_t format_drive(sdmmc_card_t *raw_card, void *buffer, size_t size)
{
    BYTE drive;
    esp_err_t err = ff_diskio_get_drive(&drive);
    if (err != ESP_OK) {
        return err;
    }
    ff_diskio_register_sdmmc(drive, raw_card);
    LBA_t partitions[] = {100, 0, 0, 0};
    FRESULT result = f_fdisk(drive, partitions, buffer);
    if (result == FR_OK) {
        const char path[] = {'0' + drive, ':', '\0'};
        const MKFS_PARM options = {.fmt = FM_FAT | FM_FAT32, .n_fat = 2};
        result = f_mkfs(path, &options, buffer, size);
    }
    ff_diskio_unregister(drive);
    if (result != FR_OK) {
        ESP_LOGE(TAG, "Format failed: FatFs result %d", result);
    }
    return result == FR_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t sd_storage_format(void)
{
    // Open the raw card so a blank or unsupported filesystem can be formatted as well.
    const size_t work_size = 4096;
    void *work = heap_caps_malloc(work_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!work) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = sd_storage_unmount();
    sdmmc_host_t host;
    if (err == ESP_OK) {
        err = card_host(&host);
    }
    if (err == ESP_OK) {
        err = sdmmc_host_init();
        if (err == ESP_OK) {
            err = sdmmc_host_init_slot(host.slot, &card_slot);
            if (err == ESP_OK) {
                sdmmc_card_t raw_card;
                err = sdmmc_card_init(&host, &raw_card);
                if (err == ESP_OK) {
                    err = format_drive(&raw_card, work, work_size);
                }
                sdmmc_host_deinit_slot(host.slot);
            }
        }
        release_card_host();
    }
    free(work);
    return err == ESP_OK ? sd_storage_mount() : err;
}
