#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int64_t erase_us;
    int64_t write_us;
    uint32_t erase_calls;
    uint32_t write_calls;
    uint32_t erase_bytes;
    uint32_t write_bytes;
    uint32_t physical_erase_calls;
    uint32_t physical_erase_max_bytes;
    uint32_t block64k_eligible;
    uint32_t sector4k_eligible;
} flash_io_profile_t;

void flash_io_profile_begin(void);
flash_io_profile_t flash_io_profile_end(void);

#ifdef __cplusplus
}
#endif
