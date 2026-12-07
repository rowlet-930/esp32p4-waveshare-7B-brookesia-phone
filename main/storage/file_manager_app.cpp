#include "file_manager_app.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include "esp_brookesia.hpp"
#include "esp_lib_utils.h"
#include "file_manager_fs.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "internal_storage.h"
#include "music_app.hpp"
#include "settings_app.hpp"

namespace {

using file_manager::Action;
using file_manager::Entry;
using file_manager::Job;
using file_manager::Volume;
using file_manager::root_path;
using PhoneApp = esp_brookesia::systems::phone::App;

constexpr uint32_t BACKGROUND = 0x101821;
constexpr uint32_t PANEL = 0x1b2733;
constexpr uint32_t BUTTON = 0x2a4052;
constexpr uint32_t TEXT = 0xf2f6fa;
constexpr uint32_t MUTED = 0xaabccb;

constexpr auto make_folder_icon()
{
    std::array<uint32_t, 48 * 48> pixels{};
    for (int y = 3; y < 45; ++y) {
        for (int x = 3; x < 45; ++x) {
            const int corner_x = x < 12 ? 12 - x : x > 35 ? x - 35 : 0;
            const int corner_y = y < 12 ? 12 - y : y > 35 ? y - 35 : 0;
            if (corner_x * corner_x + corner_y * corner_y <= 81) {
                pixels[y * 48 + x] = 0xff21384d;
            }
            if (x >= 10 && x < 38 && y >= 19 && y < 35) {
                pixels[y * 48 + x] = y < 23 ? 0xffdc9d41 : 0xffffca69;
            }
            if (x >= 10 && x < 23 && y >= 14 && y < 19) {
                pixels[y * 48 + x] = 0xffdc9d41;
            }
        }
    }
    return pixels;
}

constexpr auto FOLDER_PIXELS = make_folder_icon();
const lv_image_dsc_t FOLDER_ICON = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 48, .h = 48, .stride = 48 * 4},
    .data_size = sizeof(FOLDER_PIXELS),
    .data = reinterpret_cast<const uint8_t *>(FOLDER_PIXELS.data()),
};

enum Control { Back, Internal, Sd, Refresh, Eject, Format, Up, Prev, Next, Open, Rename, Copy, Paste, Remove, NewFolder, Count };
struct Request {
    Job job;
    std::atomic<Request *> &finished;
};

const lv_font_t *file_manager_font()
{
    static const lv_font_t localized = [] {
        lv_font_t font = phone_settings_font;
        font.fallback = &lv_font_source_han_sans_sc_16_cjk;
        return font;
    }();
    static const lv_font_t font = [] {
        lv_font_t font = lv_font_montserrat_20;
        font.fallback = &localized;
        return font;
    }();
    return &font;
}

lv_obj_t *label(lv_obj_t *parent, const char *text, uint32_t color = TEXT)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(obj, file_manager_font(), 0);
    lv_label_set_text(obj, text);
    return obj;
}

lv_obj_t *button(lv_obj_t *parent, const char *text, int width)
{
    lv_obj_t *obj = lv_button_create(parent);
    lv_obj_set_size(obj, width, 40);
    lv_obj_set_style_bg_color(obj, lv_color_hex(BUTTON), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_center(label(obj, text));
    return obj;
}

lv_obj_t *layout(lv_obj_t *parent, lv_flex_flow_t flow, bool panel = false)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(obj, flow);
    lv_obj_set_style_pad_row(obj, 8, 0);
    lv_obj_set_style_pad_column(obj, 8, 0);
    if (panel) {
        lv_obj_set_style_bg_color(obj, lv_color_hex(PANEL), 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(obj, 12, 0);
        lv_obj_set_style_pad_all(obj, 12, 0);
    }
    return obj;
}

lv_obj_t *row(lv_obj_t *parent, int height = 40)
{
    lv_obj_t *obj = layout(parent, LV_FLEX_FLOW_ROW);
    lv_obj_set_size(obj, LV_PCT(100), height);
    lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return obj;
}

void run_request(void *arg)
{
    auto *request = static_cast<Request *>(arg);
    if (internal_storage_lock(portMAX_DELAY)) {
        file_manager::execute(request->job);
        internal_storage_unlock();
    } else {
        request->job.error = "ESP_ERR_NO_MEM";
    }
    request->finished.store(request, std::memory_order_release);
    vTaskDelete(nullptr);
}

class FileManager final : public PhoneApp {
public:
    FileManager() : PhoneApp(FILE_MANAGER_APP_NAME, &FOLDER_ICON, true, true, false) {}

private:
    bool run() override;
    bool back() override;
    bool close() override;
    void add_button(lv_obj_t *parent, Control id, const char *text, int width = 90);
    void control(Control id);
    void update_controls();
    void render();
    void select_volume(Volume volume);
    void select(size_t index);
    void open_dialog(Action action);
    void close_dialog();
    void accept_dialog();
    void submit(Action action, std::string directory, size_t page = 0,
                std::string path = {}, std::string name = {});
    void finish();

    std::atomic<Request *> _finished{nullptr};
    bool _busy = false;
    bool _available = true;
    bool _mounted = false;
    bool _has_next = false;
    size_t _page = 0;
    size_t _selection = 0;
    Volume _volume = Volume::Internal;
    std::string _directory = root_path(_volume);
    std::string _clipboard;
    uint64_t _free_bytes = 0;
    uint64_t _total_bytes = 0;
    std::vector<Entry> _entries;
    Action _dialog_action = Action::List;
    std::array<lv_obj_t *, Count> _controls{};
    lv_obj_t *_screen = nullptr;
    lv_obj_t *_list = nullptr;
    lv_obj_t *_path = nullptr;
    lv_obj_t *_capacity = nullptr;
    lv_obj_t *_selected_name = nullptr;
    lv_obj_t *_info = nullptr;
    lv_obj_t *_status = nullptr;
    lv_obj_t *_page_label = nullptr;
    lv_obj_t *_modal = nullptr;
    lv_obj_t *_input = nullptr;
    lv_timer_t *_timer = nullptr;
};

void FileManager::add_button(lv_obj_t *parent, Control id, const char *text, int width)
{
    auto *obj = button(parent, text, width);
    _controls[id] = obj;
    lv_obj_set_user_data(obj, reinterpret_cast<void *>(static_cast<uintptr_t>(id)));
    lv_obj_add_event_cb(obj, [](lv_event_t *e) {
        auto *app = static_cast<FileManager *>(lv_event_get_user_data(e));
        const auto id = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(e)));
        app->control(static_cast<Control>(id));
    }, LV_EVENT_CLICKED, this);
}

bool FileManager::run()
{
    _screen = lv_screen_active();
    lv_obj_set_style_bg_color(_screen, lv_color_hex(BACKGROUND), 0);
    lv_obj_set_style_bg_opa(_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(_screen, file_manager_font(), 0);
    lv_obj_set_style_pad_all(_screen, 14, 0);
    lv_obj_set_style_pad_row(_screen, 10, 0);
    lv_obj_clear_flag(_screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(_screen, LV_FLEX_FLOW_COLUMN);

    auto *header = row(_screen);
    add_button(header, Back, "返回");
    auto *title = label(header, FILE_MANAGER_APP_NAME);
    lv_obj_set_flex_grow(title, 1);
    add_button(header, Internal, "机内存储", 106);
    add_button(header, Sd, "SD 卡");
    add_button(header, Refresh, "挂载");
    add_button(header, Eject, "弹出");
    add_button(header, Format, "格式化");

    auto *navigation = row(_screen);
    add_button(navigation, Up, "上一级");
    _path = label(navigation, "", MUTED);
    lv_obj_set_flex_grow(_path, 1);
    lv_label_set_long_mode(_path, LV_LABEL_LONG_DOT);
    _capacity = label(navigation, "", MUTED);

    auto *body = layout(_screen, LV_FLEX_FLOW_ROW);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);

    auto *files = layout(body, LV_FLEX_FLOW_COLUMN, true);
    lv_obj_set_size(files, 0, LV_PCT(100));
    lv_obj_set_flex_grow(files, 1);
    _list = layout(files, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(_list, LV_PCT(100));
    lv_obj_set_flex_grow(_list, 1);
    lv_obj_add_flag(_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(_list, LV_DIR_VER);
    auto *pages = row(files);
    add_button(pages, Prev, "上一页");
    _page_label = label(pages, "", MUTED);
    lv_obj_set_flex_grow(_page_label, 1);
    add_button(pages, Next, "下一页");

    auto *details = layout(body, LV_FLEX_FLOW_COLUMN, true);
    lv_obj_set_size(details, 324, LV_PCT(100));
    label(details, "文件信息");
    _selected_name = label(details, "", MUTED);
    lv_obj_set_width(_selected_name, LV_PCT(100));
    lv_label_set_long_mode(_selected_name, LV_LABEL_LONG_SCROLL_CIRCULAR);
    _info = label(details, "", MUTED);
    lv_obj_set_width(_info, LV_PCT(100));
    lv_obj_set_flex_grow(_info, 1);

    auto *actions = row(details);
    add_button(actions, Open, "打开");
    add_button(actions, Rename, "重命名");
    add_button(actions, Remove, "删除");
    actions = row(details);
    add_button(actions, Copy, "复制");
    add_button(actions, Paste, "粘贴");
    add_button(actions, NewFolder, "新建文件夹", 104);
    _status = label(_screen, "", MUTED);
    lv_obj_set_width(_status, LV_PCT(100));
    lv_label_set_long_mode(_status, LV_LABEL_LONG_DOT);

    render();
    _timer = lv_timer_create([](lv_timer_t *timer) {
        static_cast<FileManager *>(lv_timer_get_user_data(timer))->finish();
    }, 120, this);
    if (!_busy) {
        submit(_mounted ? Action::List : Action::Mount, _directory, _page);
    }
    return true;
}

bool FileManager::back()
{
    if (_modal) {
        close_dialog();
        return true;
    }
    return notifyCoreClosed();
}

bool FileManager::close()
{
    close_dialog();
    if (_timer) {
        lv_timer_delete(_timer);
        _timer = nullptr;
    }
    return true;
}

void FileManager::update_controls()
{
    const bool active = _mounted && !_busy;
    const bool selected = active && _selection < _entries.size();
    const bool folder = selected && _entries[_selection].directory;
    const bool music = selected && !folder && file_manager::is_audio_path(_entries[_selection].name);
    const std::array<bool, Count> enabled{
        true, !_busy, !_busy, !_busy, active && _volume == Volume::Sd, !_busy && _available,
        active && _directory != root_path(_volume), active && _page > 0,
        active && _has_next, folder || music, selected, selected && !folder, active && !_clipboard.empty(), selected, active,
    };
    for (size_t i = 0; i < enabled.size(); ++i) {
        lv_obj_set_state(_controls[i], LV_STATE_DISABLED, !enabled[i]);
    }
    lv_obj_set_style_bg_color(_controls[Internal], lv_color_hex(_volume == Volume::Internal ? 0x216b81 : BUTTON), 0);
    lv_obj_set_style_bg_color(_controls[Sd], lv_color_hex(_volume == Volume::Sd ? 0x216b81 : BUTTON), 0);
    lv_label_set_text(lv_obj_get_child(_controls[Refresh], 0), _mounted ? "刷新" : "挂载");
}

void FileManager::render()
{
    const size_t root_length = std::char_traits<char>::length(root_path(_volume));
    lv_label_set_text(_path, _directory.size() == root_length ? "/" : _directory.c_str() + root_length);
    if (_total_bytes) {
        const auto free_tenths = static_cast<unsigned>(_free_bytes * 10 / (1024 * 1024));
        const auto total_tenths = static_cast<unsigned>(_total_bytes * 10 / (1024 * 1024));
        lv_label_set_text_fmt(_capacity, "%u.%u / %u.%u MiB", free_tenths / 10, free_tenths % 10,
                              total_tenths / 10, total_tenths % 10);
    } else {
        lv_label_set_text(_capacity, "");
    }
    lv_label_set_text_fmt(_page_label, "%u", static_cast<unsigned>(_page + 1));
    lv_label_set_text(_selected_name, "请选择文件或文件夹");
    lv_label_set_text(_info, "");
    lv_obj_clean(_list);
    _selection = _entries.size();
    if (_entries.empty()) {
        label(_list, _mounted ? "此文件夹为空" : _volume == Volume::Sd ? "请插入 SD 卡" : "机内存储未挂载", MUTED);
    }
    for (size_t i = 0; i < _entries.size(); ++i) {
        auto *obj = button(_list, "", LV_PCT(100));
        auto *name = lv_obj_get_child(obj, 0);
        lv_label_set_text_fmt(name, "%s   %s", _entries[i].directory ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE,
                              _entries[i].name.c_str());
        lv_obj_set_width(name, LV_PCT(96));
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_user_data(obj, reinterpret_cast<void *>(i));
        lv_obj_add_event_cb(obj, [](lv_event_t *e) {
            auto *app = static_cast<FileManager *>(lv_event_get_user_data(e));
            const auto i = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(e)));
            app->select(i);
        }, LV_EVENT_CLICKED, this);
        if (!_entries[i].directory && file_manager::is_audio_path(_entries[i].name)) {
            lv_obj_add_event_cb(obj, [](lv_event_t *e) {
                auto *app = static_cast<FileManager *>(lv_event_get_user_data(e));
                const auto i = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(e)));
                if (i < app->_entries.size()) {
                    open_music_file(app->_directory + '/' + app->_entries[i].name);
                }
            }, LV_EVENT_DOUBLE_CLICKED, this);
        }
    }
    lv_obj_scroll_to_y(_list, 0, LV_ANIM_OFF);
    update_controls();
}

void FileManager::select_volume(Volume volume)
{
    if (volume == _volume) {
        return;
    }
    _volume = volume;
    _directory = root_path(volume);
    _page = 0;
    _available = true;
    _mounted = false;
    _has_next = false;
    _total_bytes = 0;
    _entries.clear();
    render();
    submit(Action::Mount, _directory);
}

void FileManager::select(size_t index)
{
    if (_busy || index >= _entries.size()) {
        return;
    }
    if (_selection < _entries.size() && _selection != index) {
        lv_obj_set_style_bg_color(lv_obj_get_child(_list, _selection), lv_color_hex(BUTTON), 0);
    }
    _selection = index;
    lv_obj_set_style_bg_color(lv_obj_get_child(_list, index), lv_color_hex(0x216b81), 0);
    lv_label_set_text(_selected_name, _entries[index].name.c_str());
    lv_label_set_text(_info, "");
    submit(Action::Info, _directory, _page, _directory + '/' + _entries[index].name);
}

void FileManager::control(Control id)
{
    if (id == Back) {
        back();
        return;
    }
    if (_busy) {
        return;
    }
    const std::string path = _selection < _entries.size() ? _directory + '/' + _entries[_selection].name : "";
    switch (id) {
    case Internal:
        select_volume(Volume::Internal);
        break;
    case Sd:
        select_volume(Volume::Sd);
        break;
    case Refresh:
        submit(_mounted ? Action::List : Action::Mount, _directory, _page);
        break;
    case Eject:
        submit(Action::Eject, root_path(_volume));
        break;
    case Up:
        submit(Action::List, _directory.substr(0, _directory.find_last_of('/')));
        break;
    case Prev:
        submit(Action::List, _directory, _page - 1);
        break;
    case Next:
        submit(Action::List, _directory, _page + 1);
        break;
    case Open:
        if (_selection < _entries.size() && _entries[_selection].directory) {
            submit(Action::List, path);
        } else if (file_manager::is_audio_path(path) && !open_music_file(path)) {
            lv_label_set_text(_status, "无法打开音乐播放器");
        }
        break;
    case Copy:
        _clipboard = path;
        lv_label_set_text(_status, "已复制。打开目标文件夹后粘贴");
        update_controls();
        break;
    case Paste:
        submit(Action::Paste, _directory, _page, _clipboard);
        break;
    case Format:
        open_dialog(Action::Format);
        break;
    case Remove:
        open_dialog(Action::Remove);
        break;
    case Rename:
        open_dialog(Action::Rename);
        break;
    case NewFolder:
        open_dialog(Action::NewFolder);
        break;
    default:
        break;
    }
}

void FileManager::open_dialog(Action action)
{
    _dialog_action = action;
    _modal = lv_obj_create(_screen);
    lv_obj_remove_style_all(_modal);
    lv_obj_add_flag(_modal, LV_OBJ_FLAG_FLOATING);
    lv_obj_clear_flag(_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(_modal, LV_PCT(100), LV_PCT(100));
    lv_obj_center(_modal);
    lv_obj_set_style_bg_color(_modal, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(_modal, LV_OPA_70, 0);

    const bool input = action == Action::Rename || action == Action::NewFolder;
    auto *dialog = layout(_modal, LV_FLEX_FLOW_COLUMN, true);
    lv_obj_set_size(dialog, 540, LV_SIZE_CONTENT);
    if (input) {
        lv_obj_align(dialog, LV_ALIGN_TOP_MID, 0, 34);
    } else {
        lv_obj_center(dialog);
    }
    const char *title = action == Action::Format ? (_volume == Volume::Internal ? "格式化机内存储" : "格式化 SD 卡") :
                        action == Action::Remove ? "删除" :
                        action == Action::Rename ? "重命名" : "新建文件夹";
    label(dialog, title);
    if (input) {
        _input = lv_textarea_create(dialog);
        lv_obj_set_width(_input, LV_PCT(100));
        lv_obj_set_style_text_font(_input, file_manager_font(), 0);
        lv_textarea_set_one_line(_input, true);
        lv_textarea_set_max_length(_input, 255);
        if (action == Action::Rename) {
            lv_textarea_set_text(_input, _entries[_selection].name.c_str());
            lv_textarea_set_cursor_pos(_input, LV_TEXTAREA_CURSOR_LAST);
        }
        auto *keyboard = create_phone_keyboard(_modal);
        lv_obj_set_size(keyboard, LV_PCT(100), LV_PCT(46));
        lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_keyboard_set_textarea(keyboard, _input);
        lv_obj_add_event_cb(keyboard, [](lv_event_t *e) {
            auto *app = static_cast<FileManager *>(lv_event_get_user_data(e));
            auto *keyboard = lv_event_get_target_obj(e);
            // The keyboard's default handler checks its textarea after dispatching READY.
            lv_keyboard_set_textarea(keyboard, nullptr);
            app->accept_dialog();
        }, LV_EVENT_READY, this);
    } else {
        auto *warning = label(dialog, action == Action::Format ? "格式化将清空所选存储上的所有文件" :
                              _entries[_selection].name.c_str(), MUTED);
        lv_obj_set_width(warning, LV_PCT(100));
    }
    auto *actions = row(dialog);
    auto *cancel = button(actions, "取消", 105);
    auto *confirm = button(actions, title, 172);
    if (!input) {
        lv_obj_set_style_bg_color(confirm, lv_color_hex(0x9e4040), 0);
    }
    lv_obj_add_event_cb(cancel, [](lv_event_t *e) {
        static_cast<FileManager *>(lv_event_get_user_data(e))->close_dialog();
    }, LV_EVENT_CLICKED, this);
    lv_obj_add_event_cb(confirm, [](lv_event_t *e) {
        static_cast<FileManager *>(lv_event_get_user_data(e))->accept_dialog();
    }, LV_EVENT_CLICKED, this);
}

void FileManager::close_dialog()
{
    if (_modal) {
        lv_obj_delete(_modal);
        _modal = nullptr;
        _input = nullptr;
    }
}

void FileManager::accept_dialog()
{
    const std::string name = _input ? lv_textarea_get_text(_input) : "";
    const std::string path = _selection < _entries.size() ? _directory + '/' + _entries[_selection].name : "";
    close_dialog();
    if (_dialog_action == Action::Format) {
        submit(Action::Format, root_path(_volume));
    } else {
        submit(_dialog_action, _directory, _page, path, name);
    }
}

void FileManager::submit(Action action, std::string directory, size_t page, std::string path, std::string name)
{
    auto *request = new (std::nothrow) Request{
        {action, _volume, std::move(directory), std::move(path), std::move(name), page}, _finished,
    };
    if (!request || xTaskCreate(run_request, "sd_file_task", 8192, request, 3, nullptr) != pdPASS) {
        delete request;
        lv_label_set_text(_status, "启动文件操作失败");
        return;
    }
    _busy = true;
    lv_label_set_text(_status, "正在处理，请稍候");
    update_controls();
}

void FileManager::finish()
{
    std::unique_ptr<Request> request(_finished.exchange(nullptr, std::memory_order_acquire));
    if (!request) {
        return;
    }
    _busy = false;
    Job &job = request->job;
    _available = job.available;
    _mounted = job.mounted;
    if (job.action == Action::Eject || job.action == Action::Format) {
        if (_clipboard.rfind(std::string(root_path(job.volume)) + '/', 0) == 0) {
            _clipboard.clear();
        }
    }
    if (job.listed) {
        _directory = std::move(job.directory);
        _page = job.page;
        _has_next = job.has_next;
        _total_bytes = job.total_bytes;
        _free_bytes = job.free_bytes;
        _entries = std::move(job.entries);
        render();
    } else if (!_mounted) {
        _directory = root_path(_volume);
        _page = 0;
        _has_next = false;
        _total_bytes = 0;
        _entries.clear();
        render();
    }
    if (!job.available) {
        lv_label_set_text(_status, "请更新分区表以启用机内存储");
    } else if (!job.error.empty()) {
        lv_label_set_text_fmt(_status, "操作失败: %s", job.error.c_str());
    } else if (job.action == Action::Info) {
        lv_label_set_text(_info, job.info.c_str());
        lv_label_set_text(_status, "");
    } else if (job.action == Action::Eject) {
        lv_label_set_text(_status, "可以取出 SD 卡");
    } else if (job.action == Action::Mount || job.action == Action::List) {
        lv_label_set_text(_status, "");
    } else {
        lv_label_set_text(_status, "操作完成");
    }
    update_controls();
}

} // namespace

void register_file_manager_app()
{
    using esp_brookesia::systems::base::App;
    ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(App, FileManager, FILE_MANAGER_APP_NAME, []() {
        return std::make_shared<FileManager>();
    })
}
