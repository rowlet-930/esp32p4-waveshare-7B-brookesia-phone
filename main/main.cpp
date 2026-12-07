/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <cstdlib>
#include <ctime>
#include <new>
#include <vector>

#include "bsp/esp-bsp.h"
#include "audio_session.h"
#include "camera_app.hpp"
#include "esp_brookesia.hpp"
#include "esp_lib_utils.h"
#include "file_manager_app.hpp"
#include "internal_storage.h"
#include "music_app.hpp"
#include "nvs_flash.h"
#include "recorder_app.hpp"
#include "settings_app.hpp"
#include "wifi_station.h"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "Main"

using namespace esp_brookesia;
using namespace esp_brookesia::gui;
using namespace esp_brookesia::systems::phone;

static StatusBar::WifiState wifi_icon_state(const wifi_station_status_t &wifi)
{
    if (wifi.state != WIFI_STATION_CONNECTED) {
        return StatusBar::WifiState::DISCONNECTED;
    }
    if (wifi.rssi >= -60) {
        return StatusBar::WifiState::SIGNAL_3;
    }
    if (wifi.rssi >= -72) {
        return StatusBar::WifiState::SIGNAL_2;
    }
    return StatusBar::WifiState::SIGNAL_1;
}

static void init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_UTILS_LOGW("NVS partition requires erase (%s); erasing and reinitializing", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_UTILS_LOGE("NVS initialization failed: %s", esp_err_to_name(err));
    }
}

extern "C" void app_main(void)
{
    ESP_UTILS_LOGI("Display ESP-Brookesia phone demo");
    init_nvs();
    internal_storage_init();
    audio_session_init();
    setenv("TZ", "CST-8", 1);
    tzset();

    bsp_display_cfg_t cfg = {
        .lv_adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG(),
        .rotation = ESP_LV_ADAPTER_ROTATE_180,
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL,
        // The GT911 coordinates already match the displayed orientation on this board.
        .touch_flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };

    ESP_UTILS_CHECK_NULL_EXIT(bsp_display_start_with_config(&cfg), "Start display failed");
    ESP_UTILS_CHECK_ERROR_EXIT(bsp_display_backlight_on(), "Turn on display backlight failed");

    LvLock::registerCallbacks(
        [](int timeout_ms) {
            return bsp_display_lock(timeout_ms);
        },
        []() {
            bsp_display_unlock();
            return true;
        }
    );

    Phone *phone = new (std::nothrow) Phone();
    ESP_UTILS_CHECK_NULL_EXIT(phone, "Create phone failed");

    Stylesheet *stylesheet = new (std::nothrow) Stylesheet(STYLESHEET_1024_600_DARK);
    ESP_UTILS_CHECK_NULL_EXIT(stylesheet, "Create stylesheet failed");
    static lv_font_t launcher_font = lv_font_montserrat_22;
    static lv_font_t launcher_chinese_font = phone_settings_font;
    launcher_chinese_font.fallback = &lv_font_source_han_sans_sc_16_cjk;
    launcher_font.fallback = &launcher_chinese_font;
    const auto launcher_text = StyleFont::CUSTOM_SIZE(22, &launcher_font);
    stylesheet->display.app_launcher.data.icon.label.text_font = launcher_text;
    stylesheet->display.recents_screen.data.snapshot_table.snapshot.title.text_font = launcher_text;
    ESP_UTILS_CHECK_FALSE_EXIT(phone->addStylesheet(stylesheet), "Add stylesheet failed");
    ESP_UTILS_CHECK_FALSE_EXIT(phone->activateStylesheet(stylesheet), "Activate stylesheet failed");
    delete stylesheet;

    {
        LvLockGuard gui_guard;

        ESP_UTILS_CHECK_FALSE_EXIT(phone->begin(), "Begin failed");

        register_settings_app();
        register_file_manager_app();
        register_music_app();
        register_recorder_app();
        register_camera_app();
        std::vector<systems::base::Manager::RegistryAppInfo> inited_apps;
        ESP_UTILS_CHECK_FALSE_EXIT(phone->initAppFromRegistry(inited_apps), "Init app registry failed");
        std::vector<std::string> order = {"Squareline", SETTINGS_APP_NAME, FILE_MANAGER_APP_NAME,
                                          MUSIC_APP_NAME, RECORDER_APP_NAME, CAMERA_APP_NAME};
        ESP_UTILS_CHECK_FALSE_EXIT(phone->installAppFromRegistry(inited_apps, &order), "Install app registry failed");

        lv_timer_create([](lv_timer_t *timer) {
            time_t now;
            struct tm timeinfo;
            Phone *active_phone = static_cast<Phone *>(timer->user_data);

            ESP_UTILS_CHECK_NULL_EXIT(active_phone, "Invalid phone");

            time(&now);
            localtime_r(&now, &timeinfo);
            auto *status_bar = active_phone->getDisplay().getStatusBar();
            wifi_station_status_t wifi;
            wifi_station_get_status(&wifi);
            static auto previous_wifi = StatusBar::WifiState::DISCONNECTED;
            const auto icon = wifi_icon_state(wifi);
            if (icon != previous_wifi && status_bar->setWifiIconState(icon)) {
                previous_wifi = icon;
            }
            ESP_UTILS_CHECK_FALSE_EXIT(
                status_bar->setClock(timeinfo.tm_hour, timeinfo.tm_min),
                "Refresh status bar failed"
            );
        }, 1000, phone);
    }

    wifi_station_start();
}
