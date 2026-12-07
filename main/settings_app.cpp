#include "settings_app.hpp"

#include <cstring>
#include <memory>

#include "esp_brookesia.hpp"
#include "esp_lib_utils.h"
#include "phone_ota.h"
#include "wifi_station.h"

LV_IMAGE_DECLARE(speaker_image_middle_quick_settings_settings_48_48);

namespace {
using esp_brookesia::systems::base::App;
using PhoneApp = esp_brookesia::systems::phone::App;

constexpr uint32_t BACKGROUND = 0x101821;
constexpr uint32_t PANEL = 0x1B2733;
constexpr uint32_t FIELD = 0x263645;
constexpr uint32_t TEXT = 0xF2F6FA;
constexpr uint32_t MUTED = 0xAABBCB;
constexpr uint32_t ACCENT = 0x216B81;

constexpr const char *KEYBOARD_LOWER[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", LV_SYMBOL_BACKSPACE, "\n",
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", LV_SYMBOL_LEFT, LV_SYMBOL_RIGHT, "\n",
    "ABC", "a", "s", "d", "f", "g", "h", "j", "k", "l", LV_SYMBOL_OK, "\n",
    "1#", "z", "x", "c", "v", "b", "n", "m", "-", ".", " ", ""
};

constexpr const char *KEYBOARD_UPPER[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", LV_SYMBOL_BACKSPACE, "\n",
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", LV_SYMBOL_LEFT, LV_SYMBOL_RIGHT, "\n",
    "abc", "A", "S", "D", "F", "G", "H", "J", "K", "L", LV_SYMBOL_OK, "\n",
    "1#", "Z", "X", "C", "V", "B", "N", "M", "-", ".", " ", ""
};

constexpr const char *KEYBOARD_SYMBOLS[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", LV_SYMBOL_BACKSPACE, "\n",
    "abc", "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "_", "\n",
    "`", "~", "-", "+", "=", "[", "]", "{", "}", "\\", "|", ":", "\n",
    ";", "'", "\"", "<", ">", ",", ".", "?", "/", " ", LV_SYMBOL_OK, ""
};

constexpr auto KEY = static_cast<lv_buttonmatrix_ctrl_t>(3);
constexpr auto ARROW_KEY = static_cast<lv_buttonmatrix_ctrl_t>(2);
constexpr auto BACKSPACE_KEY = static_cast<lv_buttonmatrix_ctrl_t>(5);
constexpr auto SPACE_KEY = static_cast<lv_buttonmatrix_ctrl_t>(7);
constexpr auto MODE_KEY = static_cast<lv_buttonmatrix_ctrl_t>(static_cast<int>(LV_BUTTONMATRIX_CTRL_NO_REPEAT) | 5);
constexpr lv_buttonmatrix_ctrl_t LETTER_KEYS[] = {
    KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, BACKSPACE_KEY,
    KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, ARROW_KEY, ARROW_KEY,
    MODE_KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, MODE_KEY,
    MODE_KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, SPACE_KEY
};

constexpr lv_buttonmatrix_ctrl_t SYMBOL_KEYS[] = {
    KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, BACKSPACE_KEY,
    MODE_KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY,
    KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY,
    KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, KEY, SPACE_KEY, MODE_KEY
};

void keyboard_key_pressed(lv_event_t *event)
{
    auto *keyboard = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    const char *key = lv_buttonmatrix_get_button_text(keyboard, lv_buttonmatrix_get_selected_button(keyboard));
    if (!key) {
        return;
    }
    if (std::strcmp(key, "abc") == 0) {
        lv_keyboard_set_mode(keyboard, LV_KEYBOARD_MODE_USER_1);
    } else if (std::strcmp(key, "ABC") == 0) {
        lv_keyboard_set_mode(keyboard, LV_KEYBOARD_MODE_USER_2);
    } else if (std::strcmp(key, "1#") == 0) {
        lv_keyboard_set_mode(keyboard, LV_KEYBOARD_MODE_USER_3);
    } else {
        lv_keyboard_def_event_cb(event);
    }
}

lv_obj_t *label(lv_obj_t *parent, const char *text, uint32_t color = TEXT)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(obj, &phone_settings_font, 0);
    lv_label_set_text(obj, text);
    return obj;
}

lv_obj_t *button(lv_obj_t *parent, const char *text, bool primary = false)
{
    lv_obj_t *obj = lv_button_create(parent);
    lv_obj_set_height(obj, 44);
    lv_obj_set_style_bg_color(obj, lv_color_hex(primary ? ACCENT : FIELD), 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 9, 0);
    lv_obj_center(label(obj, text));
    return obj;
}

lv_obj_t *panel(lv_obj_t *parent, int width)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_size(obj, width, LV_PCT(100));
    lv_obj_set_style_bg_color(obj, lv_color_hex(PANEL), 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 14, 0);
    lv_obj_set_style_pad_all(obj, 14, 0);
    lv_obj_set_style_pad_row(obj, 8, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(obj, LV_FLEX_FLOW_COLUMN);
    return obj;
}

lv_obj_t *text_field(lv_obj_t *parent, const char *placeholder, uint32_t max_length, bool password)
{
    lv_obj_t *obj = lv_textarea_create(parent);
    lv_obj_set_width(obj, LV_PCT(100));
    lv_textarea_set_one_line(obj, true);
    lv_textarea_set_max_length(obj, max_length);
    lv_textarea_set_password_mode(obj, password);
    lv_textarea_set_placeholder_text(obj, placeholder);
    lv_obj_set_style_bg_color(obj, lv_color_hex(FIELD), 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(TEXT), 0);
    lv_obj_set_style_text_font(obj, &phone_settings_font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(MUTED), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 8, 0);
    lv_obj_set_style_pad_ver(obj, 8, 0);
    return obj;
}

class SettingsApp final : public PhoneApp {
public:
    SettingsApp() : PhoneApp(SETTINGS_APP_NAME, &speaker_image_middle_quick_settings_settings_48_48, true, true, false) {}

private:
    bool run() override;
    bool back() override;
    bool close() override;
    void refresh();
    void render_networks(const wifi_station_status_t &status);
    void show_keyboard(lv_obj_t *field);
    void hide_keyboard();
    void connect();
    void scan();
#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
    void arm_ota();
#endif

    lv_obj_t *_keyboard = nullptr;
    lv_obj_t *_ssid = nullptr;
    lv_obj_t *_password = nullptr;
    lv_obj_t *_networks = nullptr;
    lv_obj_t *_scan_button = nullptr;
    lv_obj_t *_connect_button = nullptr;
    lv_obj_t *_status = nullptr;
    lv_obj_t *_feedback = nullptr;
    lv_obj_t *_ota_row = nullptr;
#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
    lv_obj_t *_ota_button = nullptr;
#endif
    lv_obj_t *_ota_info = nullptr;
    lv_timer_t *_refresh = nullptr;
    unsigned _scan_revision = 0;
    wifi_station_state_t _last_state = WIFI_STATION_UNAVAILABLE;
};

bool SettingsApp::run()
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(BACKGROUND), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(screen, &phone_settings_font, 0);
    lv_obj_set_style_pad_all(screen, 14, 0);
    lv_obj_set_style_pad_row(screen, 10, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *header = lv_obj_create(screen);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_PCT(100), 46);
    lv_obj_t *back_button = button(header, "返回");
    lv_obj_set_width(back_button, 84);
    lv_obj_align(back_button, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_add_event_cb(back_button, [](lv_event_t *event) {
        static_cast<SettingsApp *>(lv_event_get_user_data(event))->back();
    }, LV_EVENT_CLICKED, this);
    lv_obj_align(label(header, "设置  /  Wi-Fi"), LV_ALIGN_LEFT_MID, 104, 0);
    _status = label(header, "", MUTED);
    lv_obj_set_width(_status, 510);
    lv_label_set_long_mode(_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(_status, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(_status, LV_ALIGN_RIGHT_MID, 0, 0);

    lv_obj_t *body = lv_obj_create(screen);
    lv_obj_remove_style_all(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(body, 12, 0);

    lv_obj_t *list_panel = panel(body, 358);
    lv_obj_t *list_header = lv_obj_create(list_panel);
    lv_obj_remove_style_all(list_header);
    lv_obj_set_size(list_header, LV_PCT(100), 44);
    lv_obj_align(label(list_header, "附近网络"), LV_ALIGN_LEFT_MID, 0, 0);
    _scan_button = button(list_header, "扫描");
    lv_obj_set_width(_scan_button, 84);
    lv_obj_align(_scan_button, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(_scan_button, [](lv_event_t *event) {
        static_cast<SettingsApp *>(lv_event_get_user_data(event))->scan();
    }, LV_EVENT_CLICKED, this);

    _networks = lv_obj_create(list_panel);
    lv_obj_remove_style_all(_networks);
    lv_obj_set_width(_networks, LV_PCT(100));
    lv_obj_set_flex_grow(_networks, 1);
    lv_obj_set_style_pad_row(_networks, 6, 0);
    lv_obj_set_flex_flow(_networks, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(_networks, LV_DIR_VER);

    lv_obj_t *form = panel(body, 0);
    lv_obj_set_flex_grow(form, 1);
    label(form, "连接网络");
    _ssid = text_field(form, "网络名称 (SSID)", 32, false);
    _password = text_field(form, "密码", 64, true);
    _connect_button = button(form, "连接并保存", true);
    lv_obj_set_width(_connect_button, 154);
    lv_obj_add_event_cb(_connect_button, [](lv_event_t *event) {
        static_cast<SettingsApp *>(lv_event_get_user_data(event))->connect();
    }, LV_EVENT_CLICKED, this);
    _feedback = label(form, "", MUTED);
    lv_obj_set_width(_feedback, LV_PCT(100));

    _ota_row = lv_obj_create(form);
    lv_obj_remove_style_all(_ota_row);
    lv_obj_set_size(_ota_row, LV_PCT(100), 44);
    lv_obj_clear_flag(_ota_row, LV_OBJ_FLAG_SCROLLABLE);
    _ota_info = label(_ota_row, "", MUTED);
    lv_obj_set_style_text_font(_ota_info, &lv_font_montserrat_16, 0);
#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
    _ota_button = button(_ota_row, "OTA");
    lv_obj_set_width(_ota_button, 84);
    lv_obj_align(_ota_button, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_add_event_cb(_ota_button, [](lv_event_t *event) {
        static_cast<SettingsApp *>(lv_event_get_user_data(event))->arm_ota();
    }, LV_EVENT_CLICKED, this);
    lv_obj_align(_ota_info, LV_ALIGN_LEFT_MID, 96, 0);
#else
    lv_obj_align(_ota_info, LV_ALIGN_LEFT_MID, 0, 0);
#endif

    _keyboard = create_phone_keyboard(screen);
    lv_obj_set_size(_keyboard, LV_PCT(100), LV_PCT(46));
    lv_obj_add_flag(_keyboard, LV_OBJ_FLAG_HIDDEN);
    for (lv_obj_t *field : {_ssid, _password}) {
        lv_obj_add_event_cb(field, [](lv_event_t *event) {
            static_cast<SettingsApp *>(lv_event_get_user_data(event))->show_keyboard(lv_event_get_target_obj(event));
        }, LV_EVENT_CLICKED, this);
    }
    for (lv_event_code_t event_code : {LV_EVENT_READY, LV_EVENT_CANCEL}) {
        lv_obj_add_event_cb(_keyboard, [](lv_event_t *event) {
            static_cast<SettingsApp *>(lv_event_get_user_data(event))->hide_keyboard();
        }, event_code, this);
    }

    wifi_station_status_t status;
    wifi_station_get_status(&status);
    lv_textarea_set_text(_ssid, status.ssid);
    _scan_revision = status.scan_revision;
    _last_state = WIFI_STATION_UNAVAILABLE;
    render_networks(status);
    refresh();
    _refresh = lv_timer_create([](lv_timer_t *timer) {
        static_cast<SettingsApp *>(lv_timer_get_user_data(timer))->refresh();
    }, 400, this);
    if (status.scan_revision == 0 && status.state != WIFI_STATION_UNAVAILABLE && status.state != WIFI_STATION_CONNECTING) {
        scan();
    }
    return true;
}

void SettingsApp::show_keyboard(lv_obj_t *field)
{
    lv_obj_add_flag(_ota_row, LV_OBJ_FLAG_HIDDEN);
    lv_keyboard_set_textarea(_keyboard, field);
    lv_obj_remove_flag(_keyboard, LV_OBJ_FLAG_HIDDEN);
}

void SettingsApp::hide_keyboard()
{
    lv_keyboard_set_textarea(_keyboard, nullptr);
    lv_obj_add_flag(_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(_ota_row, LV_OBJ_FLAG_HIDDEN);
}

bool SettingsApp::back()
{
    if (!lv_obj_has_flag(_keyboard, LV_OBJ_FLAG_HIDDEN)) {
        hide_keyboard();
        return true;
    }
    return notifyCoreClosed();
}

bool SettingsApp::close()
{
    if (_refresh) {
        lv_timer_delete(_refresh);
        _refresh = nullptr;
    }
    return true;
}

void SettingsApp::connect()
{
    esp_err_t err = wifi_station_connect(lv_textarea_get_text(_ssid), lv_textarea_get_text(_password));
    if (err == ESP_OK) {
        hide_keyboard();
        lv_textarea_set_text(_password, "");
        lv_label_set_text(_feedback, "正在连接…");
    } else {
        lv_label_set_text(_feedback, err == ESP_ERR_INVALID_ARG ?
                          "请输入网络名称和有效密码（8–64 字节）" : "Wi-Fi 暂不可用");
    }
}

void SettingsApp::scan()
{
    if (wifi_station_scan() == ESP_OK) {
        lv_obj_add_state(_scan_button, LV_STATE_DISABLED);
        lv_obj_clean(_networks);
        label(_networks, "正在扫描…", MUTED);
    } else {
        lv_label_set_text(_feedback, "Wi-Fi 暂不可用");
    }
}

#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
void SettingsApp::arm_ota()
{
    wifi_station_status_t status;
    wifi_station_get_status(&status);
    char code[PHONE_OTA_CODE_LENGTH + 1];
    if (status.state == WIFI_STATION_CONNECTED && phone_ota_arm(code) == ESP_OK) {
        lv_label_set_text_fmt(_ota_info, "http://%s   |   %s   (5 min)", status.ip, code);
    } else {
        lv_label_set_text(_ota_info, "OTA unavailable or busy");
    }
}
#endif

void SettingsApp::render_networks(const wifi_station_status_t &status)
{
    lv_obj_clean(_networks);
    if (status.network_count == 0) {
        const char *text = status.scan_revision == 0 ? "点按扫描查找网络" :
                           status.scan_result == ESP_OK ? "未找到网络" : "扫描失败，请重试";
        label(_networks, text, MUTED);
        return;
    }
    for (size_t i = 0; i < status.network_count; ++i) {
        const auto &network = status.networks[i];
        lv_obj_t *row = button(_networks, "");
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_t *name = lv_obj_get_child(row, 0);
        lv_label_set_text(name, network.ssid);
        lv_obj_set_width(name, 200);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_t *signal = label(row, "", MUTED);
        lv_label_set_text_fmt(signal, "%s %d", network.secured ? "加密" : "开放", network.rssi);
        lv_obj_align(signal, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_add_event_cb(row, [](lv_event_t *event) {
            auto *self = static_cast<SettingsApp *>(lv_event_get_user_data(event));
            const char *ssid = lv_label_get_text(lv_obj_get_child(lv_event_get_target_obj(event), 0));
            lv_textarea_set_text(self->_ssid, ssid);
            lv_textarea_set_text(self->_password, "");
            lv_label_set_text(self->_feedback, "");
        }, LV_EVENT_CLICKED, this);
    }
}

void SettingsApp::refresh()
{
    wifi_station_status_t status;
    wifi_station_get_status(&status);
    switch (status.state) {
    case WIFI_STATION_CONNECTED:
        lv_label_set_text_fmt(_status, "已连接  %s  ·  %s", status.ssid, status.ip);
        break;
    case WIFI_STATION_CONNECTING:
        lv_label_set_text_fmt(_status, "正在连接  %s", status.ssid);
        break;
    case WIFI_STATION_RETRYING:
        lv_label_set_text_fmt(_status, "正在重连  %s", status.ssid);
        break;
    case WIFI_STATION_FAILED:
        lv_label_set_text_fmt(_status, "连接失败  %s", status.ssid);
        break;
    case WIFI_STATION_UNAVAILABLE:
        lv_label_set_text(_status, "Wi-Fi 暂不可用");
        break;
    default:
        lv_label_set_text(_status, "未连接");
        break;
    }
    if (status.state != _last_state) {
        if (status.state != WIFI_STATION_CONNECTED) {
            lv_label_set_text(_ota_info, "");
        }
        if (status.state == WIFI_STATION_FAILED) {
            lv_label_set_text(_feedback, "请检查网络名称和密码后重试");
        } else if (status.state == WIFI_STATION_CONNECTED) {
            lv_label_set_text(_feedback, status.save_failed ? "已连接，保存失败" :
                              _last_state == WIFI_STATION_CONNECTING ? "已连接，已保存" : "");
        }
        _last_state = status.state;
    }
    if (status.scan_revision != _scan_revision) {
        _scan_revision = status.scan_revision;
        lv_obj_remove_state(_scan_button, LV_STATE_DISABLED);
        render_networks(status);
    }
    if (status.state == WIFI_STATION_CONNECTING || status.state == WIFI_STATION_UNAVAILABLE) {
        lv_obj_add_state(_connect_button, LV_STATE_DISABLED);
    } else {
        lv_obj_remove_state(_connect_button, LV_STATE_DISABLED);
    }
#ifdef CONFIG_PHONE_OTA_REQUIRE_CODE
    if (status.state == WIFI_STATION_CONNECTED) {
        lv_obj_remove_state(_ota_button, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(_ota_button, LV_STATE_DISABLED);
    }
#else
    if (status.state == WIFI_STATION_CONNECTED) {
        lv_label_set_text_fmt(_ota_info, "OTA   http://%s", status.ip);
    }
#endif
}

} // namespace

lv_obj_t *create_phone_keyboard(lv_obj_t *parent)
{
    lv_obj_t *keyboard = lv_keyboard_create(parent);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_USER_1, KEYBOARD_LOWER, LETTER_KEYS);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_USER_2, KEYBOARD_UPPER, LETTER_KEYS);
    lv_keyboard_set_map(keyboard, LV_KEYBOARD_MODE_USER_3, KEYBOARD_SYMBOLS, SYMBOL_KEYS);
    lv_keyboard_set_mode(keyboard, LV_KEYBOARD_MODE_USER_1);
    lv_obj_remove_event_cb(keyboard, lv_keyboard_def_event_cb);
    lv_obj_add_event_cb(keyboard, keyboard_key_pressed, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_set_style_pad_row(keyboard, 6, 0);
    lv_obj_set_style_pad_column(keyboard, 6, 0);
    lv_obj_set_style_text_font(keyboard, &lv_font_montserrat_24, LV_PART_ITEMS);
    return keyboard;
}

void register_settings_app()
{
    ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(App, SettingsApp, SETTINGS_APP_NAME, []() {
        return std::make_shared<SettingsApp>();
    })
}
