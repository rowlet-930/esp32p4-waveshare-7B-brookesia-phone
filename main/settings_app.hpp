#pragma once

#include "lvgl.h"

inline constexpr char SETTINGS_APP_NAME[] = "设置";
void register_settings_app();
lv_obj_t *create_phone_keyboard(lv_obj_t *parent);
extern "C" {
LV_FONT_DECLARE(phone_settings_font);
}
