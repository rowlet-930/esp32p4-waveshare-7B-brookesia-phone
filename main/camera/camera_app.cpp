#include "camera_app.hpp"
#include "camera_service.hpp"
#include "camera_media.h"

#include <array>
#include <memory>

#include "esp_brookesia.hpp"
#include "esp_heap_caps.h"
#include "esp_lib_utils.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "settings_app.hpp"
#include "wifi_station.h"

namespace {
using PhoneApp = esp_brookesia::systems::phone::App;
constexpr char TAG[] = "camera_preview";

constexpr auto camera_icon_pixels()
{
    std::array<uint32_t, 48 * 48> pixels{};
    for (int y = 4; y < 44; ++y) {
        for (int x = 4; x < 44; ++x) {
            const int dx = x - 24;
            const int dy = y - 25;
            uint32_t color = 0xff233e46;
            if ((x >= 11 && x <= 36 && y >= 16 && y <= 34) ||
                    (x >= 17 && x <= 24 && y >= 13 && y < 16)) {
                color = dx * dx + dy * dy <= 36 ? 0xff233e46 : 0xff92dfcf;
            }
            pixels[y * 48 + x] = color;
        }
    }
    return pixels;
}

constexpr auto ICON_PIXELS = camera_icon_pixels();
const lv_image_dsc_t ICON = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 48, .h = 48, .stride = 48 * 4},
    .data_size = sizeof(ICON_PIXELS),
    .data = reinterpret_cast<const uint8_t *>(ICON_PIXELS.data()),
};

class CameraApp final : public PhoneApp {
public:
    CameraApp() : PhoneApp(CAMERA_APP_NAME, &ICON, true, true, false) {}

private:
    bool run() override;
    bool back() override { return notifyCoreClosed(); }
    bool pause() override;
    bool resume() override;
    bool close() override;
    void display_frame();

    uint32_t _sequence = 0;
    int64_t _started_at = 0;
    int64_t _network_updated_at = 0;
    int64_t _media_updated_at = 0;
    uint16_t *_canvas_pixels = nullptr;
    lv_obj_t *_canvas = nullptr;
    lv_obj_t *_status = nullptr;
    lv_obj_t *_network = nullptr;
    lv_obj_t *_record_button = nullptr;
    lv_obj_t *_record_text = nullptr;
    lv_obj_t *_photo_button = nullptr;
    lv_obj_t *_media_status = nullptr;
    lv_timer_t *_timer = nullptr;
};

bool CameraApp::run()
{
    auto *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    auto *back_button = lv_button_create(screen);
    lv_obj_set_size(back_button, 56, 40);
    lv_obj_align(back_button, LV_ALIGN_TOP_LEFT, 16, 10);
    auto *arrow = lv_label_create(back_button);
    lv_label_set_text(arrow, LV_SYMBOL_LEFT);
    lv_obj_center(arrow);
    lv_obj_add_event_cb(back_button, [](lv_event_t *event) {
        static_cast<CameraApp *>(lv_event_get_user_data(event))->back();
    }, LV_EVENT_CLICKED, this);

    _canvas_pixels = static_cast<uint16_t *>(heap_caps_aligned_calloc(64, 1, CAMERA_FRAME_BYTES, MALLOC_CAP_SPIRAM));
    if (_canvas_pixels) {
        _canvas = lv_canvas_create(screen);
        lv_canvas_set_buffer(_canvas, _canvas_pixels, CAMERA_FRAME_WIDTH, CAMERA_FRAME_HEIGHT, LV_COLOR_FORMAT_RGB565);
        lv_obj_align(_canvas, LV_ALIGN_CENTER, 0, 18);
    }
    _status = lv_label_create(screen);
    lv_obj_set_style_text_font(_status, &lv_font_source_han_sans_sc_16_cjk, 0);
    lv_obj_set_style_text_color(_status, lv_color_white(), 0);
    lv_obj_center(_status);

    _network = lv_label_create(screen);
    lv_obj_set_style_text_font(_network, &lv_font_source_han_sans_sc_16_cjk, 0);
    lv_obj_set_style_text_color(_network, lv_color_white(), 0);
    lv_obj_align(_network, LV_ALIGN_TOP_RIGHT, -16, 20);
    lv_label_set_text(_network, "");
    _photo_button = lv_button_create(screen);
    lv_obj_set_size(_photo_button, 150, 42);
    lv_obj_align(_photo_button, LV_ALIGN_BOTTOM_MID, -85, -8);
    auto *photo_text = lv_label_create(_photo_button);
    lv_obj_set_style_text_font(photo_text, &lv_font_source_han_sans_sc_16_cjk, 0);
    lv_label_set_text(photo_text, "拍照到 TF");
    lv_obj_center(photo_text);
    lv_obj_add_event_cb(_photo_button, [](lv_event_t *) {
        camera_media_take_photo();
    }, LV_EVENT_CLICKED, this);
    _record_button = lv_button_create(screen);
    lv_obj_set_size(_record_button, 150, 42);
    lv_obj_align(_record_button, LV_ALIGN_BOTTOM_MID, 85, -8);
    _record_text = lv_label_create(_record_button);
    lv_obj_set_style_text_font(_record_text, &lv_font_source_han_sans_sc_16_cjk, 0);
    lv_label_set_text(_record_text, "开始录像");
    lv_obj_center(_record_text);
    lv_obj_add_event_cb(_record_button, [](lv_event_t *) {
        camera_media_status_t media{};
        camera_media_get_status(&media);
        if (media.recording == CAMERA_RECORD_ACTIVE) camera_media_record_stop();
        else camera_media_record_start();
    }, LV_EVENT_CLICKED, this);
    _media_status = lv_label_create(screen);
    lv_obj_set_style_text_font(_media_status, &lv_font_source_han_sans_sc_16_cjk, 0);
    lv_obj_set_style_text_color(_media_status, lv_color_white(), 0);
    lv_obj_set_width(_media_status, 270);
    lv_obj_align(_media_status, LV_ALIGN_BOTTOM_LEFT, 12, -10);
    lv_label_set_text(_media_status, "照片 1080p\n录像 640×480 / 无声 AVI");
    return resume();
}

bool CameraApp::resume()
{
    if (_timer) return true;
    lv_obj_clear_flag(_status, LV_OBJ_FLAG_HIDDEN);
    if (!_canvas_pixels) {
        lv_label_set_text(_status, "摄像头预览内存不足");
        return true;
    }
    if (camera_service_start() != ESP_OK) {
        lv_label_set_text(_status, "无法启动摄像头预览");
        return true;
    }
    _sequence = 0;
    _started_at = esp_timer_get_time();
    _network_updated_at = 0;
    _media_updated_at = 0;
    lv_label_set_text(_status, "正在启动摄像头…");
    _timer = lv_timer_create([](lv_timer_t *timer) {
        static_cast<CameraApp *>(lv_timer_get_user_data(timer))->display_frame();
    }, 50, this);
    if (!_timer) lv_label_set_text(_status, "无法启动摄像头预览");
    return true;
}

bool CameraApp::pause()
{
    if (_timer) {
        lv_timer_delete(_timer);
        _timer = nullptr;
    }
    // Remote consumers continue using the shared camera when this app is closed.
    return true;
}

bool CameraApp::close()
{
    pause();
    if (_canvas) {
        lv_obj_delete(_canvas);
        _canvas = nullptr;
    }
    heap_caps_free(_canvas_pixels);
    _canvas_pixels = nullptr;
    _status = nullptr;
    _network = nullptr;
    _record_button = _record_text = _photo_button = _media_status = nullptr;
    return true;
}

void CameraApp::display_frame()
{
    const int64_t now = esp_timer_get_time();
    if (!_media_updated_at || now - _media_updated_at >= 250000) {
        camera_media_status_t media{};
        camera_media_get_status(&media);
        const bool active = media.recording == CAMERA_RECORD_ACTIVE;
        const bool transition = media.recording == CAMERA_RECORD_STARTING || media.recording == CAMERA_RECORD_STOPPING;
        lv_label_set_text(_record_text, media.recording == CAMERA_RECORD_STARTING ? "准备录像…" :
                          media.recording == CAMERA_RECORD_STOPPING ? "正在保存…" : active ? "停止录像" : "开始录像");
        lv_obj_set_style_bg_color(_record_button, lv_color_hex(active ? 0xa7483a : 0x2c6244), 0);
        if (transition) lv_obj_add_state(_record_button, LV_STATE_DISABLED);
        else lv_obj_remove_state(_record_button, LV_STATE_DISABLED);
        if (media.photo == CAMERA_PHOTO_PENDING || media.photo == CAMERA_PHOTO_SAVING) lv_obj_add_state(_photo_button, LV_STATE_DISABLED);
        else lv_obj_remove_state(_photo_button, LV_STATE_DISABLED);
        if (active) {
            lv_label_set_text_fmt(_media_status, "录像中 %02u:%02u\n%lu 帧 / 丢帧 %lu",
                media.seconds / 60, media.seconds % 60, static_cast<unsigned long>(media.frames), static_cast<unsigned long>(media.dropped));
        } else if (transition) {
            lv_label_set_text(_media_status, media.video_message);
        } else if (media.photo == CAMERA_PHOTO_PENDING || media.photo == CAMERA_PHOTO_SAVING ||
                   media.photo == CAMERA_PHOTO_SAVED || media.photo == CAMERA_PHOTO_ERROR) {
            lv_label_set_text(_media_status, media.photo_message);
        } else if (media.video_message[0]) {
            lv_label_set_text(_media_status, media.video_message);
        }
        _media_updated_at = now;
    }
    if (now - _network_updated_at >= 1000000 || !_network_updated_at) {
        wifi_station_status_t wifi;
        wifi_station_get_status(&wifi);
        if (wifi.state == WIFI_STATION_CONNECTED) {
            lv_label_set_text_fmt(_network, "局域网 http://%s:81/", wifi.ip);
        } else {
            lv_label_set_text(_network, "连接 Wi-Fi 后可通过局域网查看");
        }
        _network_updated_at = now;
    }
    const bool first_frame = _sequence == 0;
    if (camera_service_copy_preview(_canvas_pixels, _sequence)) {
        lv_obj_invalidate(_canvas);
        lv_obj_add_flag(_status, LV_OBJ_FLAG_HIDDEN);
        _started_at = now;
        if (first_frame) ESP_LOGI(TAG, "First shared camera frame displayed");
    } else if (now - _started_at > 5000000) {
        lv_label_set_text(_status, "摄像头暂不可用，正在重试…");
        lv_obj_clear_flag(_status, LV_OBJ_FLAG_HIDDEN);
    }
}

} // namespace

void register_camera_app()
{
    using esp_brookesia::systems::base::App;
    ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(App, CameraApp, CAMERA_APP_NAME, []() {
        return std::make_shared<CameraApp>();
    })
}
