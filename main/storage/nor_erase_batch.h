#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Switch only while holding internal_storage_lock() and excluding other writers.
bool nor_erase_batch_enabled(void);
bool nor_erase_batch_on_drive(unsigned drive);
void nor_erase_batch_set_enabled(bool enabled);

#ifdef __cplusplus
}

class NorEraseBatchScope {
    bool previous;
public:
    explicit NorEraseBatchScope(bool enabled) : previous(nor_erase_batch_enabled()) {
        nor_erase_batch_set_enabled(enabled);
    }
    ~NorEraseBatchScope() { nor_erase_batch_set_enabled(previous); }
    NorEraseBatchScope(const NorEraseBatchScope &) = delete;
    NorEraseBatchScope &operator=(const NorEraseBatchScope &) = delete;
};
#endif
