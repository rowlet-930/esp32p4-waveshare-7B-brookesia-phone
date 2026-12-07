#include "music_app.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include "esp_brookesia.hpp"
#include "esp_lib_utils.h"
#include "file_manager_fs.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "internal_storage.h"
#include "music_playback.hpp"
#include "settings_app.hpp"

namespace {

using esp_brookesia::systems::base::Context;
using PhoneApp = esp_brookesia::systems::phone::App;
using file_manager::Action;
using file_manager::Job;
using file_manager::Volume;
using file_manager::root_path;
using music_playback::State;

constexpr auto music_icon_pixels()
{
    std::array<uint32_t, 48 * 48> pixels{};
    for (int y = 4; y < 44; ++y) {
        for (int x = 4; x < 44; ++x) {
            const int cx = x < 12 ? 12 - x : x > 35 ? x - 35 : 0;
            const int cy = y < 12 ? 12 - y : y > 35 ? y - 35 : 0;
            if (cx * cx + cy * cy <= 64) {
                pixels[y * 48 + x] = 0xff224454;
            }
            const int dx = x - 18;
            const int dy = y - 31;
            if (dx * dx + dy * dy <= 25 || (x >= 21 && x <= 25 && y >= 13 && y <= 31) ||
                    (x >= 21 && x <= 34 && y >= 13 && y <= 18)) {
                pixels[y * 48 + x] = 0xff8ff2df;
            }
        }
    }
    return pixels;
}

constexpr auto ICON_PIXELS = music_icon_pixels();
const lv_image_dsc_t ICON = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 48, .h = 48, .stride = 48 * 4},
    .data_size = sizeof(ICON_PIXELS),
    .data = reinterpret_cast<const uint8_t *>(ICON_PIXELS.data()),
};

const lv_font_t *font()
{
    static lv_font_t chinese = phone_settings_font;
    chinese.fallback = &lv_font_source_han_sans_sc_16_cjk;
    static lv_font_t text = lv_font_montserrat_20;
    text.fallback = &chinese;
    return &text;
}

lv_obj_t *label(lv_obj_t *parent, const char *content)
{
    auto *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font(), 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(0xf3f7fb), 0);
    lv_label_set_text(obj, content);
    return obj;
}

lv_obj_t *group(lv_obj_t *parent, lv_flex_flow_t direction, bool panel = false)
{
    auto *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(obj, direction);
    lv_obj_set_style_pad_row(obj, 8, 0);
    lv_obj_set_style_pad_column(obj, 8, 0);
    if (panel) {
        lv_obj_set_style_bg_color(obj, lv_color_hex(0x1b2733), 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(obj, 12, 0);
        lv_obj_set_style_pad_all(obj, 14, 0);
    }
    return obj;
}

lv_obj_t *row(lv_obj_t *parent)
{
    auto *obj = group(parent, LV_FLEX_FLOW_ROW);
    lv_obj_set_size(obj, LV_PCT(100), 42);
    lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return obj;
}

lv_obj_t *button(lv_obj_t *parent, const char *content, int width)
{
    auto *obj = lv_button_create(parent);
    lv_obj_set_size(obj, width, 40);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x2a4052), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_center(label(obj, content));
    return obj;
}

struct Scan {
    Job job;
    std::atomic<Scan *> &completed;
};

void scan_task(void *data)
{
    auto *scan = static_cast<Scan *>(data);
    if (internal_storage_lock(portMAX_DELAY)) {
        file_manager::execute(scan->job);
        internal_storage_unlock();
    } else {
        scan->job.error = "Storage mutex unavailable";
    }
    scan->completed.store(scan, std::memory_order_release);
    vTaskDelete(nullptr);
}

enum Command { Back, Internal, Sd, Up, Refresh, Prev, Next, PlayPause, Stop, Count };

class MusicApp final : public PhoneApp {
public:
    MusicApp() : PhoneApp(MUSIC_APP_NAME, &ICON, true, true, false) {}
    bool launch(const std::string &path);

private:
    bool run() override;
    bool resume() override;
    bool back() override { return notifyCoreClosed(); }
    bool close() override;
    void control(Command command);
    void add_button(lv_obj_t *parent, Command command, const char *text, int width = 88);
    void apply_pending();
    void start_song(const std::string &path);
    void browse(Volume volume, std::string path, size_t page = 0);
    void begin_scan();
    void render_list(const Job &job);
    void refresh();

    std::array<lv_obj_t *, Count> _controls{};
    lv_obj_t *_list = nullptr;
    lv_obj_t *_breadcrumb = nullptr;
    lv_obj_t *_page_number = nullptr;
    lv_obj_t *_track_name = nullptr;
    lv_obj_t *_play_state = nullptr;
    lv_obj_t *_elapsed = nullptr;
    lv_obj_t *_progress = nullptr;
    lv_timer_t *_timer = nullptr;
    std::atomic<Scan *> _completed{nullptr};
    Volume _volume = Volume::Internal;
    std::string _directory = root_path(_volume);
    size_t _page = 0;
    bool _has_next = false;
    bool _scanning = false;
    bool _refresh_pending = false;
    bool _dragging_progress = false;
    int _volume_level = 35;
    std::string _pending_path;
    std::string _track;
    std::vector<file_manager::Entry> _entries;
};

MusicApp *music_app;

void MusicApp::add_button(lv_obj_t *parent, Command command, const char *text, int width)
{
    auto *obj = button(parent, text, width);
    _controls[command] = obj;
    lv_obj_set_user_data(obj, reinterpret_cast<void *>(static_cast<uintptr_t>(command)));
    lv_obj_add_event_cb(obj, [](lv_event_t *event) {
        auto *app = static_cast<MusicApp *>(lv_event_get_user_data(event));
        const auto command = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(event)));
        app->control(static_cast<Command>(command));
    }, LV_EVENT_CLICKED, this);
}

bool MusicApp::run()
{
    auto *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101821), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(screen, 14, 0);
    lv_obj_set_style_pad_row(screen, 10, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);

    auto *header = row(screen);
    add_button(header, Back, "返回");
    lv_obj_set_flex_grow(label(header, MUSIC_APP_NAME), 1);
    add_button(header, Internal, "机内存储", 108);
    add_button(header, Sd, "SD 卡");
    add_button(header, Refresh, "刷新");

    auto *body = group(screen, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);
    auto *library = group(body, LV_FLEX_FLOW_COLUMN, true);
    lv_obj_set_size(library, 0, LV_PCT(100));
    lv_obj_set_flex_grow(library, 1);
    auto *nav = row(library);
    add_button(nav, Up, "上一级");
    _breadcrumb = label(nav, "");
    lv_obj_set_flex_grow(_breadcrumb, 1);
    lv_label_set_long_mode(_breadcrumb, LV_LABEL_LONG_DOT);
    _list = group(library, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(_list, LV_PCT(100));
    lv_obj_set_flex_grow(_list, 1);
    lv_obj_add_flag(_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(_list, LV_DIR_VER);
    auto *pages = row(library);
    add_button(pages, Prev, "上一页");
    _page_number = label(pages, "");
    lv_obj_set_flex_grow(_page_number, 1);
    add_button(pages, Next, "下一页");

    auto *player = group(body, LV_FLEX_FLOW_COLUMN, true);
    lv_obj_set_size(player, 335, LV_PCT(100));
    label(player, "当前歌曲");
    _track_name = label(player, "");
    lv_obj_set_width(_track_name, LV_PCT(100));
    lv_label_set_long_mode(_track_name, LV_LABEL_LONG_SCROLL_CIRCULAR);
    auto *volume_row = row(player);
    label(volume_row, "音量");
    auto *volume = lv_slider_create(volume_row);
    lv_obj_set_flex_grow(volume, 1);
    lv_obj_set_height(volume, 12);
    lv_slider_set_value(volume, _volume_level, LV_ANIM_OFF);
    lv_obj_add_event_cb(volume, [](lv_event_t *event) {
        auto *app = static_cast<MusicApp *>(lv_event_get_user_data(event));
        app->_volume_level = lv_slider_get_value(lv_event_get_target_obj(event));
        music_playback::set_volume(app->_volume_level);
    }, LV_EVENT_VALUE_CHANGED, this);
    _play_state = label(player, "");
    lv_obj_set_width(_play_state, LV_PCT(100));
    auto *progress_row = row(player);
    _progress = lv_slider_create(progress_row);
    lv_obj_set_flex_grow(_progress, 1);
    lv_obj_set_height(_progress, 12);
    lv_slider_set_range(_progress, 0, 1);
    lv_obj_add_event_cb(_progress, [](lv_event_t *event) {
        auto *app = static_cast<MusicApp *>(lv_event_get_user_data(event));
        switch (lv_event_get_code(event)) {
        case LV_EVENT_PRESSED:
            app->_dragging_progress = true;
            break;
        case LV_EVENT_RELEASED:
            if (app->_dragging_progress) {
                app->_dragging_progress = false;
                music_playback::seek(lv_slider_get_value(app->_progress));
            }
            break;
        case LV_EVENT_PRESS_LOST:
            app->_dragging_progress = false;
            break;
        default:
            break;
        }
    }, LV_EVENT_ALL, this);
    _elapsed = label(player, "");
    auto *controls = row(player);
    add_button(controls, PlayPause, "播放", 110);
    add_button(controls, Stop, "停止", 110);
    _dragging_progress = false;

    if (_pending_path.empty()) {
        browse(_volume, _directory, _page);
    } else {
        apply_pending();
    }
    _timer = lv_timer_create([](lv_timer_t *timer) {
        static_cast<MusicApp *>(lv_timer_get_user_data(timer))->refresh();
    }, 180, this);
    refresh();
    return true;
}

bool MusicApp::resume()
{
    apply_pending();
    refresh();
    return true;
}

bool MusicApp::close()
{
    if (_timer) {
        lv_timer_delete(_timer);
        _timer = nullptr;
    }
    music_playback::stop();
    return true;
}

bool MusicApp::launch(const std::string &path)
{
    auto *context = getSystemContext();
    if (!context || !context->checkAppID_Valid(getId())) {
        return false;
    }
    _pending_path = path;
    Context::AppEventData event{};
    event.type = Context::AppEventType::START;
    event.id = getId();
    if (context->sendAppEvent(&event) && _pending_path.empty()) {
        return true;
    }
    _pending_path.clear();
    return false;
}

void MusicApp::apply_pending()
{
    if (_pending_path.empty()) {
        return;
    }
    std::string path;
    path.swap(_pending_path);
    const auto directory = path.substr(0, path.find_last_of('/'));
    const auto volume = path.rfind(std::string(root_path(Volume::Sd)) + '/', 0) == 0 ? Volume::Sd : Volume::Internal;
    browse(volume, directory);
    start_song(path);
}

void MusicApp::start_song(const std::string &path)
{
    _track = path;
    lv_label_set_text(_track_name, _track.c_str() + _track.find_last_of('/') + 1);
    music_playback::play(_track);
}

void MusicApp::browse(Volume volume, std::string path, size_t page)
{
    _volume = volume;
    _directory = std::move(path);
    _page = page;
    _refresh_pending = true;
    _has_next = false;
    _entries.clear();
    lv_obj_clean(_list);
    label(_list, "正在读取目录");
    const auto *root = root_path(_volume);
    lv_label_set_text(_breadcrumb, _directory == root ? "/" : _directory.c_str() + std::char_traits<char>::length(root));
    lv_label_set_text_fmt(_page_number, "%u", static_cast<unsigned>(_page + 1));
    begin_scan();
}

void MusicApp::begin_scan()
{
    if (!_refresh_pending || _scanning) {
        return;
    }
    _refresh_pending = false;
    auto *scan = new (std::nothrow) Scan{
        {.action = Action::Mount, .volume = _volume, .directory = _directory, .page = _page, .music_only = true}, _completed,
    };
    if (!scan || xTaskCreate(scan_task, "music_browser", 8192, scan, 3, nullptr) != pdPASS) {
        delete scan;
        lv_obj_clean(_list);
        label(_list, "无法读取目录");
        return;
    }
    _scanning = true;
}

void MusicApp::render_list(const Job &job)
{
    _page = job.page;
    _has_next = job.has_next;
    _entries = job.entries;
    lv_label_set_text_fmt(_page_number, "%u", static_cast<unsigned>(_page + 1));
    lv_obj_clean(_list);
    if (!job.error.empty() || !job.mounted) {
        auto *error = label(_list, "");
        lv_label_set_text_fmt(error, "无法读取目录: %s", job.error.c_str());
        return;
    }
    if (_entries.empty()) {
        label(_list, "没有 MP3 或 WAV 文件");
    }
    for (size_t i = 0; i < _entries.size(); ++i) {
        auto *item = button(_list, "", LV_PCT(100));
        auto *text = lv_obj_get_child(item, 0);
        lv_label_set_text_fmt(text, "%s   %s", _entries[i].directory ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_AUDIO,
                              _entries[i].name.c_str());
        lv_obj_set_width(text, LV_PCT(96));
        lv_label_set_long_mode(text, LV_LABEL_LONG_DOT);
        lv_obj_set_user_data(item, reinterpret_cast<void *>(i));
        lv_obj_add_event_cb(item, [](lv_event_t *event) {
            auto *app = static_cast<MusicApp *>(lv_event_get_user_data(event));
            const auto i = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(event)));
            if (i < app->_entries.size()) {
                const auto path = app->_directory + '/' + app->_entries[i].name;
                if (app->_entries[i].directory) {
                    app->browse(app->_volume, path);
                } else {
                    app->start_song(path);
                }
            }
        }, LV_EVENT_CLICKED, this);
    }
}

void MusicApp::control(Command command)
{
    switch (command) {
    case Back:
        back();
        break;
    case Internal:
        browse(Volume::Internal, root_path(Volume::Internal));
        break;
    case Sd:
        browse(Volume::Sd, root_path(Volume::Sd));
        break;
    case Up:
        browse(_volume, _directory.substr(0, _directory.find_last_of('/')));
        break;
    case Prev:
        browse(_volume, _directory, _page - 1);
        break;
    case Next:
        browse(_volume, _directory, _page + 1);
        break;
    case Refresh:
        browse(_volume, _directory, _page);
        break;
    case PlayPause: {
        const State state = music_playback::status().state;
        if (state == State::Playing || state == State::Paused) {
            music_playback::toggle_pause();
        } else if (!_track.empty()) {
            start_song(_track);
        }
        break;
    }
    case Stop:
        music_playback::stop();
        break;
    default:
        break;
    }
    if (command != Back) {
        refresh();
    }
}

void MusicApp::refresh()
{
    std::unique_ptr<Scan> scan(_completed.exchange(nullptr, std::memory_order_acquire));
    if (scan) {
        _scanning = false;
        if (_refresh_pending) {
            begin_scan();
        } else {
            render_list(scan->job);
        }
    }
    lv_obj_set_style_bg_color(_controls[Internal], lv_color_hex(_volume == Volume::Internal ? 0x216b81 : 0x2a4052), 0);
    lv_obj_set_style_bg_color(_controls[Sd], lv_color_hex(_volume == Volume::Sd ? 0x216b81 : 0x2a4052), 0);
    lv_obj_set_state(_controls[Up], LV_STATE_DISABLED, _scanning || _directory == root_path(_volume));
    lv_obj_set_state(_controls[Prev], LV_STATE_DISABLED, _scanning || _page == 0);
    lv_obj_set_state(_controls[Next], LV_STATE_DISABLED, _scanning || !_has_next);

    const auto status = music_playback::status();
    const bool playing = status.state == State::Playing;
    const bool paused = status.state == State::Paused;
    const bool loading = status.state == State::Loading;
    const char *state = status.error ? status.error : playing ? "正在播放" : paused ? "已暂停" :
                        loading ? "正在打开" : status.state == State::Finished ? "播放完成" : "请选择歌曲";
    lv_label_set_text(_play_state, state);
    lv_label_set_text(lv_obj_get_child(_controls[PlayPause], 0), playing ? "暂停" : paused ? "继续" : "播放");
    lv_obj_set_state(_controls[PlayPause], LV_STATE_DISABLED, _track.empty() || loading);
    lv_obj_set_state(_controls[Stop], LV_STATE_DISABLED, !(playing || paused || loading));
    const bool seekable = status.total_seconds && (playing || paused);
    lv_obj_set_state(_progress, LV_STATE_DISABLED, !seekable);
    if (!_dragging_progress || !seekable) {
        _dragging_progress = false;
        lv_slider_set_range(_progress, 0, status.total_seconds ? status.total_seconds : 1);
        lv_slider_set_value(_progress, status.total_seconds ? status.seconds : 0, LV_ANIM_OFF);
    }
    const unsigned seconds = _dragging_progress ? lv_slider_get_value(_progress) : status.seconds;
    if (status.total_seconds) {
        lv_label_set_text_fmt(_elapsed, "%02u:%02u / %02u:%02u", seconds / 60, seconds % 60,
                              status.total_seconds / 60, status.total_seconds % 60);
    } else {
        lv_label_set_text_fmt(_elapsed, "%02u:%02u / --:--", seconds / 60, seconds % 60);
    }
    if (!_track.empty()) {
        const char *name = _track.c_str() + _track.find_last_of('/') + 1;
        if (std::strcmp(lv_label_get_text(_track_name), name) != 0) {
            lv_label_set_text(_track_name, name);
        }
    }
}

} // namespace

void register_music_app()
{
    using esp_brookesia::systems::base::App;
    ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(App, MusicApp, MUSIC_APP_NAME, []() {
        auto app = std::make_shared<MusicApp>();
        music_app = app.get();
        return app;
    })
}

bool open_music_file(const std::string &path)
{
    return music_app && file_manager::is_audio_path(path) && music_app->launch(path);
}
