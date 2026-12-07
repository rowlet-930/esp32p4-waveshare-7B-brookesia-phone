#include "op_guard.h"

#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

#define OP_BIT(op) (1u << (unsigned)(op))
#define OP_ALL_MASK ((1u << OP_GUARD_COUNT) - 1u)

static portMUX_TYPE s_guard_lock = portMUX_INITIALIZER_UNLOCKED;
static uint16_t s_counts[OP_GUARD_COUNT];

static uint32_t conflict_mask(op_guard_t op)
{
    switch (op) {
    case OP_GUARD_OTA:
        return OP_ALL_MASK;
    case OP_GUARD_VOICE_RECORD:
    case OP_GUARD_MUSIC_PLAY:
    case OP_GUARD_CAMERA_MEDIA:
        return OP_BIT(OP_GUARD_OTA);
    default:
        return OP_ALL_MASK;
    }
}

bool op_guard_try_acquire(op_guard_t op, op_guard_t *blocking_op)
{
    if (op >= OP_GUARD_COUNT) {
        return false;
    }
    const uint32_t conflicts = conflict_mask(op);
    bool acquired = true;
    op_guard_t blocker = OP_GUARD_COUNT;

    portENTER_CRITICAL(&s_guard_lock);
    for (unsigned i = 0; i < OP_GUARD_COUNT; ++i) {
        if ((conflicts & OP_BIT(i)) != 0u && s_counts[i] > 0u) {
            acquired = false;
            blocker = (op_guard_t)i;
            break;
        }
    }
    if (acquired) {
        ++s_counts[op];
    }
    portEXIT_CRITICAL(&s_guard_lock);

    if (!acquired && blocking_op) {
        *blocking_op = blocker;
    }
    return acquired;
}

void op_guard_release(op_guard_t op)
{
    if (op >= OP_GUARD_COUNT) {
        return;
    }
    portENTER_CRITICAL(&s_guard_lock);
    if (s_counts[op] > 0u) {
        --s_counts[op];
    }
    portEXIT_CRITICAL(&s_guard_lock);
}

bool op_guard_is_active(op_guard_t op)
{
    if (op >= OP_GUARD_COUNT) {
        return false;
    }
    portENTER_CRITICAL(&s_guard_lock);
    const bool active = s_counts[op] > 0u;
    portEXIT_CRITICAL(&s_guard_lock);
    return active;
}

const char *op_guard_name_en(op_guard_t op)
{
    switch (op) {
    case OP_GUARD_OTA:          return "firmware update";
    case OP_GUARD_VOICE_RECORD: return "voice recording";
    case OP_GUARD_MUSIC_PLAY:   return "music playback";
    case OP_GUARD_CAMERA_MEDIA: return "camera recording or photo saving";
    default:                    return "critical operation";
    }
}

const char *op_guard_name_zh(op_guard_t op)
{
    switch (op) {
    case OP_GUARD_OTA:          return "本机OTA升级";
    case OP_GUARD_VOICE_RECORD: return "录音";
    case OP_GUARD_MUSIC_PLAY:   return "音乐播放";
    case OP_GUARD_CAMERA_MEDIA: return "摄像头拍照或录像";
    default:                    return "关键操作";
    }
}
