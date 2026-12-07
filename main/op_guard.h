#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OP_GUARD_OTA = 0,
    OP_GUARD_VOICE_RECORD,
    OP_GUARD_MUSIC_PLAY,
    OP_GUARD_CAMERA_MEDIA,
    OP_GUARD_COUNT,
} op_guard_t;

bool op_guard_try_acquire(op_guard_t op, op_guard_t *blocking_op);
void op_guard_release(op_guard_t op);
bool op_guard_is_active(op_guard_t op);
const char *op_guard_name_en(op_guard_t op);
const char *op_guard_name_zh(op_guard_t op);

#ifdef __cplusplus
}
#endif
