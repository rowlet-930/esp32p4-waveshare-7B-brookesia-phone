// SPDX-License-Identifier: Apache-2.0
// The original fallback follows ESP-IDF WL_Flash::updateWL().
// Keep the on-flash configuration unchanged; only this relocation buffer grows.
struct SectorCopyBuffer {
    uint8_t *data;
    ~SectorCopyBuffer() { free(data); }
} copy_storage{nor_erase_batch_enabled()
    ? static_cast<uint8_t *>(heap_caps_malloc(this->cfg.wl_page_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))
    : nullptr};
uint8_t *copy_buffer = copy_storage.data;
if (copy_buffer) {
    result = this->partition->read(data_addr, copy_buffer, this->cfg.wl_page_size);
    if (result == ESP_OK) {
        result = this->partition->write(this->dummy_addr, copy_buffer, this->cfg.wl_page_size);
    }
    if (result != ESP_OK) {
        this->state.wl_sec_erase_cycle_count = this->state.wl_max_sec_erase_cycle_count - 1;
        return result;
    }
} else {
    const size_t copy_count = this->cfg.wl_page_size / this->cfg.wl_temp_buff_size;
    for (size_t i = 0; i < copy_count; ++i) {
        result = this->partition->read(data_addr + i * this->cfg.wl_temp_buff_size,
                                      this->temp_buff, this->cfg.wl_temp_buff_size);
        if (result == ESP_OK) {
            result = this->partition->write(this->dummy_addr + i * this->cfg.wl_temp_buff_size,
                                           this->temp_buff, this->cfg.wl_temp_buff_size);
        }
        if (result != ESP_OK) {
            this->state.wl_sec_erase_cycle_count = this->state.wl_max_sec_erase_cycle_count - 1;
            return result;
        }
    }
}
