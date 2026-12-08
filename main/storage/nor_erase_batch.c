#include "nor_erase_batch.h"

#include <stdatomic.h>
#include "ff.h"
#include "wear_levelling.h"

// Enabled only within a locked upload/benchmark scope; ordinary writers use IDF.
static atomic_bool enabled = ATOMIC_VAR_INIT(false);
extern wl_handle_t ff_wl_handles[FF_VOLUMES];

bool nor_erase_batch_enabled(void)
{
    return atomic_load(&enabled);
}

bool nor_erase_batch_on_drive(unsigned drive)
{
    return nor_erase_batch_enabled() && drive < FF_VOLUMES &&
           ff_wl_handles[drive] != WL_INVALID_HANDLE;
}

void nor_erase_batch_set_enabled(bool value)
{
    atomic_store(&enabled, value);
}
