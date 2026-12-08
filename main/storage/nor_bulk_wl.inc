/* Included inside WL_Flash::erase_range(), after its initialization check.
 * updateWL() preserves all logical data while relocating the dummy sector.
 * Complete the same number of updates before computing the final physical
 * runs, so a single erase never uses a stale mapping or includes the dummy.
 */
if (nor_erase_batch_enabled() && this->cfg.flash_sector_size == 4096 &&
        this->cfg.wl_page_size == 4096 && size >= 64 * 1024 && size <= 512 * 1024 &&
        start_address % 4096 == 0 && size % 4096 == 0 &&
        start_address < this->flash_size && size <= this->flash_size - start_address) {
    for (size_t step = 0; step < erase_count; ++step) {
        result = this->updateWL();
        WL_RESULT_CHECK(result);
    }
    for (size_t index = 0; index < erase_count;) {
        const size_t physical = this->calcAddr(start_address + index * 4096);
        size_t run = 1;
        while (index + run < erase_count &&
                this->calcAddr(start_address + (index + run) * 4096) == physical + run * 4096) {
            ++run;
        }
        const size_t offset = this->cfg.wl_partition_start_addr + physical;
        if (offset > this->partition->get_flash_size() ||
                run * 4096 > this->partition->get_flash_size() - offset) {
            return ESP_ERR_INVALID_SIZE;
        }
        result = this->partition->erase_range(offset, run * 4096);
        WL_RESULT_CHECK(result);
        index += run;
    }
    return ESP_OK;
}
