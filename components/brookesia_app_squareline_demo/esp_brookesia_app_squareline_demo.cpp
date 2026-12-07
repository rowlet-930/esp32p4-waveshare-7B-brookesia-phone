/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstdio>
#include <ctime>
#include "lvgl.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:Squareline"
#include "esp_lib_utils.h"
#include "ui/ui.h"
#include "esp_brookesia_app_squareline_demo.hpp"

#define APP_NAME "Squareline"

using namespace std;
using namespace esp_brookesia::gui;
using namespace esp_brookesia::systems;

LV_IMG_DECLARE(esp_brookesia_app_icon_launcher_squareline_112_112);

namespace esp_brookesia::apps {

SquarelineDemo *SquarelineDemo::_instance = nullptr;

SquarelineDemo *SquarelineDemo::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new SquarelineDemo(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

namespace {

systems::phone::App::Config make_phone_config(bool use_status_bar, bool use_navigation_bar)
{
    auto cfg = systems::phone::App::Config::SIMPLE_CONSTRUCTOR(
                   &esp_brookesia_app_icon_launcher_squareline_112_112,
                   use_status_bar,
                   use_navigation_bar
               );
    if (use_navigation_bar) {
        // Keep the navigation bar fixed so Back/Home/Recents are always visible and clickable.
        cfg.navigation_bar_visual_mode = systems::phone::NavigationBar::VisualMode::SHOW_FIXED;
        cfg.flags.enable_navigation_gesture = 0;
    }
    return cfg;
}

} // namespace

SquarelineDemo::SquarelineDemo(bool use_status_bar, bool use_navigation_bar):
    App(
        systems::base::App::Config::SIMPLE_CONSTRUCTOR(
            APP_NAME, &esp_brookesia_app_icon_launcher_squareline_112_112, false
        ),
        make_phone_config(use_status_bar, use_navigation_bar)
    )
{
}

SquarelineDemo::~SquarelineDemo()
{
}

void SquarelineDemo::syncClock(bool force)
{
    if (!_running || !ui_clock_label_clock_number || !ui_clock_small_label_date ||
            !ui_clock_image_hour || !ui_clock_image_min || !ui_clock_image_sec) {
        return;
    }

    time_t now = 0;
    struct tm timeinfo = {};
    time(&now);
    localtime_r(&now, &timeinfo);

    if (!force && timeinfo.tm_sec == _last_sec && timeinfo.tm_min == _last_min && timeinfo.tm_mday == _last_mday) {
        return;
    }

    if (force || timeinfo.tm_min != _last_min) {
        char time_str[16];
        std::snprintf(time_str, sizeof(time_str), "%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);
        lv_label_set_text(ui_clock_label_clock_number, time_str);
    }

    if (force || timeinfo.tm_mday != _last_mday) {
        char date_str[32];
        if (std::strftime(date_str, sizeof(date_str), "%a %d %b %Y", &timeinfo) > 0) {
            lv_label_set_text(ui_clock_small_label_date, date_str);
        }
    }

    const int32_t sec_angle = timeinfo.tm_sec * 60;
    const int32_t min_angle = timeinfo.tm_min * 60 + timeinfo.tm_sec;
    const int32_t hour_angle = (timeinfo.tm_hour % 12) * 300 + timeinfo.tm_min * 5 + timeinfo.tm_sec / 12;

    lv_image_set_rotation(ui_clock_image_sec, sec_angle);
    lv_image_set_rotation(ui_clock_image_min, min_angle);
    lv_image_set_rotation(ui_clock_image_hour, hour_angle);

    _last_sec = timeinfo.tm_sec;
    _last_min = timeinfo.tm_min;
    _last_mday = timeinfo.tm_mday;
}

void SquarelineDemo::scheduleSplashTransition(void)
{
    if (!_running) {
        return;
    }
    if (_splash_timer) {
        lv_timer_delete(_splash_timer);
        _splash_timer = nullptr;
    }
    _splash_timer = lv_timer_create([](lv_timer_t *timer) {
        auto *self = static_cast<SquarelineDemo *>(lv_timer_get_user_data(timer));
        if (!self) {
            return;
        }
        self->_splash_timer = nullptr;
        if (self->_running && ui_screen_clock && lv_screen_active() == ui_screen_splash) {
            self->syncClock(true);
            lv_screen_load_anim(ui_screen_clock, LV_SCR_LOAD_ANIM_FADE_ON, 200, 0, false);
        }
    }, 1200, this);
    if (_splash_timer) {
        lv_timer_set_repeat_count(_splash_timer, 1);
    }
}

bool SquarelineDemo::run(void)
{
    ESP_UTILS_LOGD("Run");

    lv_display_t *dispp = lv_display_get_default();
    _prev_theme = dispp ? lv_display_get_theme(dispp) : nullptr;
    _last_sec = -1;
    _last_min = -1;
    _last_mday = -1;
    _running = true;

    // Create all UI resources here
    phone_app_squareline_ui_init();
    syncClock(true);

    _clock_timer = lv_timer_create([](lv_timer_t *timer) {
        auto *self = static_cast<SquarelineDemo *>(lv_timer_get_user_data(timer));
        if (self) {
            self->syncClock(false);
        }
    }, 250, this);

    return true;
}

bool SquarelineDemo::back(void)
{
    ESP_UTILS_LOGD("Back");

    // If the app needs to exit, call notifyCoreClosed() to notify the core to close the app
    ESP_UTILS_CHECK_FALSE_RETURN(notifyCoreClosed(), false, "Notify core closed failed");

    return true;
}

bool SquarelineDemo::pause(void)
{
    ESP_UTILS_LOGD("Pause");
    if (_clock_timer) {
        lv_timer_pause(_clock_timer);
    }
    if (_splash_timer) {
        lv_timer_pause(_splash_timer);
    }
    return true;
}

bool SquarelineDemo::resume(void)
{
    ESP_UTILS_LOGD("Resume");
    if (_clock_timer) {
        lv_timer_resume(_clock_timer);
    }
    if (_splash_timer) {
        lv_timer_resume(_splash_timer);
    }
    syncClock(true);
    return true;
}

bool SquarelineDemo::close(void)
{
    ESP_UTILS_LOGD("Close");

    _running = false;
    if (_splash_timer) {
        lv_timer_delete(_splash_timer);
        _splash_timer = nullptr;
    }
    if (_clock_timer) {
        lv_timer_delete(_clock_timer);
        _clock_timer = nullptr;
    }
    if (_prev_theme) {
        lv_display_t *dispp = lv_display_get_default();
        if (dispp) {
            lv_display_set_theme(dispp, _prev_theme);
        }
        _prev_theme = nullptr;
    }
    ui_screen_splash = nullptr;
    ui_screen_clock = nullptr;
    ui_clock_label_clock_number = nullptr;
    ui_clock_small_label_date = nullptr;
    ui_clock_image_hour = nullptr;
    ui_clock_image_min = nullptr;
    ui_clock_image_sec = nullptr;

    return true;
}

extern "C" {

    /**
     * The following functions are generated by Squareline and records resources before and after creating animations,
     * allowing for automatic cleanup of animation resources when the app exits. This prevents errors that may occur when
     * animations call UI elements that have already been cleaned up.
     *
     */
    void upanim_Animation(lv_obj_t *TargetObject, int delay)
    {
        ui_anim_user_data_t *PropertyAnimation_0_user_data = (ui_anim_user_data_t *)lv_malloc(sizeof(ui_anim_user_data_t));
        PropertyAnimation_0_user_data->target = TargetObject;
        PropertyAnimation_0_user_data->val = -1;
        lv_anim_t PropertyAnimation_0;
        lv_anim_init(&PropertyAnimation_0);
        lv_anim_set_time(&PropertyAnimation_0, 200);
        lv_anim_set_user_data(&PropertyAnimation_0, PropertyAnimation_0_user_data);
        lv_anim_set_custom_exec_cb(&PropertyAnimation_0, _ui_anim_callback_set_y);
        lv_anim_set_values(&PropertyAnimation_0, -30, 0);
        lv_anim_set_path_cb(&PropertyAnimation_0, lv_anim_path_ease_out);
        lv_anim_set_delay(&PropertyAnimation_0, delay + 0);
        lv_anim_set_deleted_cb(&PropertyAnimation_0, _ui_anim_callback_free_user_data);
        lv_anim_set_playback_time(&PropertyAnimation_0, 0);
        lv_anim_set_playback_delay(&PropertyAnimation_0, 0);
        lv_anim_set_repeat_count(&PropertyAnimation_0, 0);
        lv_anim_set_repeat_delay(&PropertyAnimation_0, 0);
        lv_anim_set_early_apply(&PropertyAnimation_0, false);
        lv_anim_set_get_value_cb(&PropertyAnimation_0, &_ui_anim_callback_get_y);

        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->startRecordResource(), "Start record resource failed"
        );
        lv_anim_start(&PropertyAnimation_0);
        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->endRecordResource(), "End record resource failed"
        );

        ui_anim_user_data_t *PropertyAnimation_1_user_data = (ui_anim_user_data_t *)lv_malloc(sizeof(ui_anim_user_data_t));
        PropertyAnimation_1_user_data->target = TargetObject;
        PropertyAnimation_1_user_data->val = -1;
        lv_anim_t PropertyAnimation_1;
        lv_anim_init(&PropertyAnimation_1);
        lv_anim_set_time(&PropertyAnimation_1, 100);
        lv_anim_set_user_data(&PropertyAnimation_1, PropertyAnimation_1_user_data);
        lv_anim_set_custom_exec_cb(&PropertyAnimation_1, _ui_anim_callback_set_opacity);
        lv_anim_set_values(&PropertyAnimation_1, 0, 255);
        lv_anim_set_path_cb(&PropertyAnimation_1, lv_anim_path_linear);
        lv_anim_set_delay(&PropertyAnimation_1, delay + 0);
        lv_anim_set_deleted_cb(&PropertyAnimation_1, _ui_anim_callback_free_user_data);
        lv_anim_set_playback_time(&PropertyAnimation_1, 0);
        lv_anim_set_playback_delay(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_count(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_delay(&PropertyAnimation_1, 0);
        lv_anim_set_early_apply(&PropertyAnimation_1, true);

        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->startRecordResource(), "Start record resource failed"
        );
        lv_anim_start(&PropertyAnimation_1);
        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->endRecordResource(), "End record resource failed"
        );

    }
    void phone_app_squareline_schedule_splash_exit(void)
    {
        SquarelineDemo::requestInstance()->scheduleSplashTransition();
    }

    void phone_app_squareline_sync_clock(void)
    {
        SquarelineDemo::requestInstance()->syncClock(true);
    }

    void hour_Animation(lv_obj_t *TargetObject, int delay)
    {
        SquarelineDemo::requestInstance()->syncClock(true);

        ui_anim_user_data_t *PropertyAnimation_1_user_data = (ui_anim_user_data_t *)lv_malloc(sizeof(ui_anim_user_data_t));
        PropertyAnimation_1_user_data->target = TargetObject;
        PropertyAnimation_1_user_data->val = -1;
        lv_anim_t PropertyAnimation_1;
        lv_anim_init(&PropertyAnimation_1);
        lv_anim_set_time(&PropertyAnimation_1, 300);
        lv_anim_set_user_data(&PropertyAnimation_1, PropertyAnimation_1_user_data);
        lv_anim_set_custom_exec_cb(&PropertyAnimation_1, _ui_anim_callback_set_opacity);
        lv_anim_set_values(&PropertyAnimation_1, 0, 255);
        lv_anim_set_path_cb(&PropertyAnimation_1, lv_anim_path_linear);
        lv_anim_set_delay(&PropertyAnimation_1, delay + 0);
        lv_anim_set_deleted_cb(&PropertyAnimation_1, _ui_anim_callback_free_user_data);
        lv_anim_set_playback_time(&PropertyAnimation_1, 0);
        lv_anim_set_playback_delay(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_count(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_delay(&PropertyAnimation_1, 0);
        lv_anim_set_early_apply(&PropertyAnimation_1, true);

        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->startRecordResource(), "Start record resource failed"
        );
        lv_anim_start(&PropertyAnimation_1);
        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->endRecordResource(), "End record resource failed"
        );
    }
    void min_Animation(lv_obj_t *TargetObject, int delay)
    {
        SquarelineDemo::requestInstance()->syncClock(true);

        ui_anim_user_data_t *PropertyAnimation_1_user_data = (ui_anim_user_data_t *)lv_malloc(sizeof(ui_anim_user_data_t));
        PropertyAnimation_1_user_data->target = TargetObject;
        PropertyAnimation_1_user_data->val = -1;
        lv_anim_t PropertyAnimation_1;
        lv_anim_init(&PropertyAnimation_1);
        lv_anim_set_time(&PropertyAnimation_1, 200);
        lv_anim_set_user_data(&PropertyAnimation_1, PropertyAnimation_1_user_data);
        lv_anim_set_custom_exec_cb(&PropertyAnimation_1, _ui_anim_callback_set_opacity);
        lv_anim_set_values(&PropertyAnimation_1, 0, 255);
        lv_anim_set_path_cb(&PropertyAnimation_1, lv_anim_path_linear);
        lv_anim_set_delay(&PropertyAnimation_1, delay + 0);
        lv_anim_set_deleted_cb(&PropertyAnimation_1, _ui_anim_callback_free_user_data);
        lv_anim_set_playback_time(&PropertyAnimation_1, 0);
        lv_anim_set_playback_delay(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_count(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_delay(&PropertyAnimation_1, 0);
        lv_anim_set_early_apply(&PropertyAnimation_1, true);

        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->startRecordResource(), "Start record resource failed"
        );
        lv_anim_start(&PropertyAnimation_1);
        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->endRecordResource(), "End record resource failed"
        );
    }
    void sec_Animation(lv_obj_t *TargetObject, int delay)
    {
        SquarelineDemo::requestInstance()->syncClock(true);

        ui_anim_user_data_t *PropertyAnimation_1_user_data = (ui_anim_user_data_t *)lv_malloc(sizeof(ui_anim_user_data_t));
        PropertyAnimation_1_user_data->target = TargetObject;
        PropertyAnimation_1_user_data->val = -1;
        lv_anim_t PropertyAnimation_1;
        lv_anim_init(&PropertyAnimation_1);
        lv_anim_set_time(&PropertyAnimation_1, 200);
        lv_anim_set_user_data(&PropertyAnimation_1, PropertyAnimation_1_user_data);
        lv_anim_set_custom_exec_cb(&PropertyAnimation_1, _ui_anim_callback_set_opacity);
        lv_anim_set_values(&PropertyAnimation_1, 0, 255);
        lv_anim_set_path_cb(&PropertyAnimation_1, lv_anim_path_linear);
        lv_anim_set_delay(&PropertyAnimation_1, delay + 0);
        lv_anim_set_deleted_cb(&PropertyAnimation_1, _ui_anim_callback_free_user_data);
        lv_anim_set_playback_time(&PropertyAnimation_1, 0);
        lv_anim_set_playback_delay(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_count(&PropertyAnimation_1, 0);
        lv_anim_set_repeat_delay(&PropertyAnimation_1, 0);
        lv_anim_set_early_apply(&PropertyAnimation_1, true);

        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->startRecordResource(), "Start record resource failed"
        );
        lv_anim_start(&PropertyAnimation_1);
        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->endRecordResource(), "End record resource failed"
        );
    }
    void scrolldot_Animation(lv_obj_t *TargetObject, int delay)
    {
        ui_anim_user_data_t *PropertyAnimation_0_user_data = (ui_anim_user_data_t *)lv_malloc(sizeof(ui_anim_user_data_t));
        PropertyAnimation_0_user_data->target = TargetObject;
        PropertyAnimation_0_user_data->val = -1;
        lv_anim_t PropertyAnimation_0;
        lv_anim_init(&PropertyAnimation_0);
        lv_anim_set_time(&PropertyAnimation_0, 300);
        lv_anim_set_user_data(&PropertyAnimation_0, PropertyAnimation_0_user_data);
        lv_anim_set_custom_exec_cb(&PropertyAnimation_0, _ui_anim_callback_set_y);
        lv_anim_set_values(&PropertyAnimation_0, 30, -8);
        lv_anim_set_path_cb(&PropertyAnimation_0, lv_anim_path_ease_out);
        lv_anim_set_delay(&PropertyAnimation_0, delay + 0);
        lv_anim_set_deleted_cb(&PropertyAnimation_0, _ui_anim_callback_free_user_data);
        lv_anim_set_playback_time(&PropertyAnimation_0, 0);
        lv_anim_set_playback_delay(&PropertyAnimation_0, 0);
        lv_anim_set_repeat_count(&PropertyAnimation_0, 0);
        lv_anim_set_repeat_delay(&PropertyAnimation_0, 0);
        lv_anim_set_early_apply(&PropertyAnimation_0, true);

        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->startRecordResource(), "Start record resource failed"
        );
        lv_anim_start(&PropertyAnimation_0);
        ESP_UTILS_CHECK_FALSE_EXIT(
            SquarelineDemo::requestInstance()->endRecordResource(), "End record resource failed"
        );
    }

} // extern "C"

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, SquarelineDemo, APP_NAME, []()
{
    return std::shared_ptr<SquarelineDemo>(SquarelineDemo::requestInstance(), [](SquarelineDemo * p) {});
})

} // namespace esp_brookesia::apps
