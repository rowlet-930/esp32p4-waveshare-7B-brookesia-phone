#pragma once
#include <stdint.h>
uint32_t esp_rom_crc32_le(uint32_t crc, const unsigned char *data, unsigned len);
