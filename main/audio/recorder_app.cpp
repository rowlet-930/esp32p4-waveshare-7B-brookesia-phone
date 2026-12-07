#include "recorder_app.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include "esp_brookesia.hpp"
#include "esp_lib_utils.h"
#include "music_app.hpp"
#include "settings_app.hpp"
#include "voice_recording.hpp"

namespace {

using PhoneApp = esp_brookesia::systems::phone::App;
using file_manager::Volume;
using voice_recording::State;

constexpr std::array MIC_COLORS{0xf79aae, 0x64dbed};

constexpr auto mic_icon_pixels()
{
    std::array<uint32_t, 48 * 48> pixels{};
    for (int y = 4; y < 44; ++y) {
        for (int x = 4; x < 44; ++x) {
            const int cx = x < 12 ? 12 - x : x > 35 ? x - 35 : 0;
            const int cy = y < 12 ? 12 - y : y > 35 ? y - 35 : 0;
            if (cx * cx + cy * cy <= 64) {
                pixels[y * 48 + x] = 0xff543442;
            }
            const int dx = x - 24;
            const int dy = y < 16 ? 16 - y : y > 24 ? y - 24 : 0;
            if (dx * dx + dy * dy <= 25 || (y >= 26 && y <= 29 && x >= 16 && x <= 32) ||
                    (x >= 23 && x <= 25 && y >= 29 && y <= 36) ||
                    (y >= 35 && y <= 37 && x >= 18 && x <= 30)) {
                pixels[y * 48 + x] = 0xffffc2cf;
            }
        }
    }
    return pixels;
}

constexpr auto ICON_PIXELS = mic_icon_pixels();
const lv_image_dsc_t ICON = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 48, .h = 48, .stride = 48 * 4},
    .data_size = sizeof(ICON_PIXELS),
    .data = reinterpret_cast<const uint8_t *>(ICON_PIXELS.data()),
};

const lv_font_t *font()
{
    static lv_font_t chinese = phone_settings_font;
    chinese.fallback = &lv_font_source_han_sans_sc_16_cjk;
    static lv_font_t text = lv_font_montserrat_22;
    text.fallback = &chinese;
    return &text;
}

lv_obj_t *label(lv_obj_t *parent, const char *content)
{
    auto *object = lv_label_create(parent);
    lv_obj_set_style_text_font(object, font(), 0);
    lv_obj_set_style_text_color(object, lv_color_hex(0xf5f6fb), 0);
    lv_label_set_text(object, content);
    return object;
}

lv_obj_t *row(lv_obj_t *parent, unsigned height = 48)
{
    auto *object = lv_obj_create(parent);
    lv_obj_remove_style_all(object);
    lv_obj_clear_flag(object, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(object, LV_PCT(100), height);
    lv_obj_set_flex_flow(object, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(object, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(object, 12, 0);
    return object;
}

enum Command { Back, Internal, Sd, Record, Stop, Play, Denoise, Count };

class RecorderApp final : public PhoneApp {
public:
    RecorderApp() : PhoneApp(RECORDER_APP_NAME, &ICON, true, true, false) {}

private:
    bool run() override;
    bool back() override { return notifyCoreClosed(); }
    bool pause() override { voice_recording::stop(); return true; }
    bool close() override;
    void add_button(lv_obj_t *parent, Command command, const char *text, unsigned width);
    void act(Command command);
    void refresh();
    void draw_spectrum(lv_layer_t *layer);

    std::array<lv_obj_t *, Count> _buttons{};
    std::array<lv_obj_t *, 2> _levels{};
    lv_obj_t *_elapsed = nullptr;
    lv_obj_t *_plot = nullptr;
    lv_obj_t *_message = nullptr;
    lv_obj_t *_filename = nullptr;
    lv_timer_t *_timer = nullptr;
    Volume _volume = Volume::Internal;
    bool _denoise = true;
    voice_recording::Spectrum _spectrum{};
};

void RecorderApp::add_button(lv_obj_t *parent, Command command, const char *text, unsigned width)
{
    auto *button = lv_button_create(parent);
    _buttons[command] = button;
    lv_obj_set_size(button, width, 44);
    lv_obj_set_style_bg_color(button, lv_color_hex(command == Record ? 0xa3475c : 0x2a4052), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_center(label(button, text));
    lv_obj_set_user_data(button, reinterpret_cast<void *>(static_cast<uintptr_t>(command)));
    lv_obj_add_event_cb(button, [](lv_event_t *event) {
        auto *app = static_cast<RecorderApp *>(lv_event_get_user_data(event));
        auto id = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(event)));
        app->act(static_cast<Command>(id));
    }, LV_EVENT_CLICKED, this);
}

bool RecorderApp::run()
{
    auto *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101821), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(screen, 14, 0);
    lv_obj_set_style_pad_row(screen, 12, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);

    auto *header = row(screen);
    add_button(header, Back, "返回", 88);
    lv_obj_set_flex_grow(label(header, RECORDER_APP_NAME), 1);
    add_button(header, Internal, "机内存储", 108);
    add_button(header, Sd, "SD 卡", 88);

    auto *panel = lv_obj_create(screen);
    lv_obj_set_width(panel, LV_PCT(100));
    lv_obj_set_flex_grow(panel, 1);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x1b2733), 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_radius(panel, 12, 0);
    lv_obj_set_style_pad_all(panel, 20, 0);
    lv_obj_set_style_pad_row(panel, 12, 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);

    auto *controls = row(panel, 52);
    _elapsed = label(controls, "00:00");
    lv_obj_set_width(_elapsed, 142);
    lv_obj_set_style_text_font(_elapsed, &lv_font_montserrat_44, 0);
    add_button(controls, Record, "开始录音", 140);
    add_button(controls, Stop, "停止并保存", 150);
    add_button(controls, Play, "播放上次录音", 172);
    add_button(controls, Denoise, "双麦降噪", 164);

    auto *levels = row(panel, 32);
    for (size_t i = 0; i < _levels.size(); ++i) {
        auto *legend = label(levels, i == 0 ? "MIC 1" : "MIC 2");
        lv_obj_set_style_text_color(legend, lv_color_hex(MIC_COLORS[i]), 0);
        _levels[i] = lv_bar_create(levels);
        lv_obj_set_flex_grow(_levels[i], 1);
        lv_obj_set_height(_levels[i], 12);
        lv_obj_set_style_bg_color(_levels[i], lv_color_hex(MIC_COLORS[i]), LV_PART_INDICATOR);
    }
    label(panel, "双麦频谱（降噪前）    dBFS / Hz");
    _plot = lv_obj_create(panel);
    lv_obj_remove_style_all(_plot);
    lv_obj_set_width(_plot, LV_PCT(100));
    lv_obj_set_flex_grow(_plot, 1);
    lv_obj_clear_flag(_plot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(_plot, [](lv_event_t *event) {
        auto *app = static_cast<RecorderApp *>(lv_event_get_user_data(event));
        app->draw_spectrum(lv_event_get_layer(event));
    }, LV_EVENT_DRAW_MAIN, this);

    _message = label(panel, "");
    lv_obj_set_width(_message, LV_PCT(100));
    _filename = label(panel, "");
    lv_obj_set_width(_filename, LV_PCT(100));
    lv_label_set_long_mode(_filename, LV_LABEL_LONG_DOT);
    _timer = lv_timer_create([](lv_timer_t *timer) {
        static_cast<RecorderApp *>(lv_timer_get_user_data(timer))->refresh();
    }, 120, this);
    refresh();
    return true;
}

void RecorderApp::draw_spectrum(lv_layer_t *layer)
{
    using namespace voice_recording;
    lv_area_t area;
    lv_obj_get_coords(_plot, &area);
    const int x0 = area.x1 + 48;
    const int x1 = area.x2 - 28;
    const int y0 = area.y1 + 10;
    const int y1 = area.y2 - 25;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.width = 1;
    line.color = lv_color_hex(0x3b4b5d);
    const auto draw_line = [&](int xa, int ya, int xb, int yb) {
        line.p1.x = xa;
        line.p1.y = ya;
        line.p2.x = xb;
        line.p2.y = yb;
        lv_draw_line(layer, &line);
    };
    lv_draw_label_dsc_t tick;
    lv_draw_label_dsc_init(&tick);
    tick.font = &lv_font_montserrat_16;
    tick.color = lv_color_hex(0xb3c1cf);
    tick.align = LV_TEXT_ALIGN_CENTER;
    const auto draw_tick = [&](const char *text, lv_area_t bounds) {
        tick.text = text;
        lv_draw_label(layer, &tick, &bounds);
    };
    constexpr std::array DB_LABELS{"0", "-30", "-60", "-90"};
    for (int i = 0; i < static_cast<int>(DB_LABELS.size()); ++i) {
        const int y = y0 + (y1 - y0) * i / 3;
        draw_line(x0, y, x1, y);
        draw_tick(DB_LABELS[i], {area.x1, y - 9, x0 - 3, y + 10});
    }
    constexpr std::array HZ_LABELS{"62.5", "125", "250", "500", "1k", "2k", "4k", "8k"};
    static_assert(HZ_LABELS.size() == SPECTRUM_OCTAVES + 1);
    for (int i = 0; i <= static_cast<int>(SPECTRUM_OCTAVES); ++i) {
        const int x = x0 + (x1 - x0) * i / static_cast<int>(SPECTRUM_OCTAVES);
        draw_line(x, y0, x, y1);
        draw_tick(HZ_LABELS[i], {x - 26, y1 + 5, x + 26, area.y2});
    }
    line.width = 2;
    constexpr int BANDS = SPECTRUM_BANDS;
    for (size_t ch = 0; ch < _spectrum.size(); ++ch) {
        line.color = lv_color_hex(MIC_COLORS[ch]);
        const auto band_x = [&](int band) { return x0 + (x1 - x0) * (2 * band + 1) / (2 * BANDS); };
        const auto band_y = [&](int band) { return y1 - (y1 - y0) * _spectrum[ch][band] / SPECTRUM_RANGE_DB; };
        for (int band = 1; band < BANDS; ++band) {
            draw_line(band_x(band - 1), band_y(band - 1), band_x(band), band_y(band));
        }
    }
}

bool RecorderApp::close()
{
    voice_recording::stop();
    if (_timer) {
        lv_timer_delete(_timer);
        _timer = nullptr;
    }
    return true;
}

void RecorderApp::act(Command command)
{
    switch (command) {
    case Back:
        back();
        return;
    case Internal:
        _volume = Volume::Internal;
        break;
    case Sd:
        _volume = Volume::Sd;
        break;
    case Record:
        voice_recording::start(_volume, _denoise);
        break;
    case Stop:
        voice_recording::stop();
        break;
    case Play:
        if (open_music_file(voice_recording::status().last_file)) {
            return;
        }
        break;
    case Denoise:
        _denoise = !_denoise;
        break;
    default:
        break;
    }
    refresh();
}

void RecorderApp::refresh()
{
    const auto status = voice_recording::status();
    const bool recording = status.state == State::Recording;
    const bool starting = status.state == State::Starting;
    const bool busy = recording || starting || status.state == State::Saving;
    lv_obj_set_state(_buttons[Internal], LV_STATE_DISABLED, busy);
    lv_obj_set_state(_buttons[Sd], LV_STATE_DISABLED, busy);
    lv_obj_set_state(_buttons[Record], LV_STATE_DISABLED, busy);
    lv_obj_set_state(_buttons[Stop], LV_STATE_DISABLED, !recording && !starting);
    lv_obj_set_state(_buttons[Play], LV_STATE_DISABLED, busy || status.last_file.empty());
    lv_obj_set_state(_buttons[Denoise], LV_STATE_DISABLED, busy);
    lv_label_set_text(lv_obj_get_child(_buttons[Denoise], 0), _denoise ? "双麦降噪 开" : "双麦降噪 关");
    lv_obj_set_style_bg_color(_buttons[Denoise], lv_color_hex(_denoise ? 0x216b81 : 0x2a4052), 0);
    lv_obj_set_style_bg_color(_buttons[Internal], lv_color_hex(_volume == Volume::Internal ? 0x216b81 : 0x2a4052), 0);
    lv_obj_set_style_bg_color(_buttons[Sd], lv_color_hex(_volume == Volume::Sd ? 0x216b81 : 0x2a4052), 0);
    lv_label_set_text_fmt(_elapsed, "%02u:%02u", status.seconds / 60, status.seconds % 60);
    lv_bar_set_value(_levels[0], status.left, LV_ANIM_OFF);
    lv_bar_set_value(_levels[1], status.right, LV_ANIM_OFF);
    if (_spectrum != status.spectrum) {
        _spectrum = status.spectrum;
        lv_obj_invalidate(_plot);
    }
    const char *message = starting ? "正在启动" : recording ? "录音中" : status.state == State::Saving ? "正在保存" :
                          status.state == State::Saved ? "录音已保存" : status.message ? status.message : "准备录音";
    if (status.state == State::Saved && status.message) {
        lv_label_set_text_fmt(_message, "%s · %s", message, status.message);
    } else {
        lv_label_set_text(_message, message);
    }
    lv_label_set_text(_filename, status.last_file.empty() ? "保存目录  /Recordings" :
                      status.last_file.c_str() + status.last_file.find_last_of('/') + 1);
}

} // namespace

void register_recorder_app()
{
    using esp_brookesia::systems::base::App;
    ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(App, RecorderApp, RECORDER_APP_NAME, []() {
        return std::make_shared<RecorderApp>();
    })
}
