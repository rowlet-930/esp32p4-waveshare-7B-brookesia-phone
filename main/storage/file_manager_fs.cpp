#include "file_manager_fs.hpp"
#include "file_manager_http.h"
#include "storage_benchmark.h"
#include "nor_erase_batch.h"

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <algorithm>
#include <limits>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "esp_vfs_fat.h"
#include "internal_storage.h"
#include "mbedtls/base64.h"
#include "music_playback.hpp"
#include "voice_recording.hpp"
#include "sd_storage.h"
#include "camera_media.h"

namespace file_manager {
namespace {

constexpr size_t PAGE_SIZE = 48;
constexpr size_t MAX_NAME_BYTES = 255;

bool reserved_name(const std::string &directory, const char *name)
{
    (void)directory;
    return strncasecmp(name, ".write-", 7) == 0 && std::strlen(name) == 19 &&
           std::strspn(name + 7, "0123456789abcdefABCDEF") == 8 && strcasecmp(name + 15, ".tmp") == 0;
}

bool valid_name(const std::string &name)
{
    if (name.empty() || name.size() > MAX_NAME_BYTES || name.back() == ' ' || name.back() == '.' ||
            name.find_first_of("\\/:*?\"<>|") != std::string::npos) {
        return false;
    }
    for (unsigned char ch : name) {
        if (ch < 32 || ch == 127) {
            return false;
        }
    }
    return true;
}

void list(Job &job)
{
    DIR *dir = opendir(job.directory.c_str());
    if (!dir) {
        job.error = std::strerror(errno);
        return;
    }
    size_t skip = job.page * PAGE_SIZE;
    for (;;) {
        errno = 0;
        const dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) {
                job.error = std::strerror(errno);
            }
            break;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (reserved_name(job.directory, entry->d_name)) {
            continue;
        }
        if (job.music_only && entry->d_type != DT_DIR && !is_audio_path(entry->d_name)) {
            continue;
        }
        if (skip) {
            --skip;
        } else if (job.entries.size() < PAGE_SIZE) {
            job.entries.push_back({entry->d_name, entry->d_type == DT_DIR});
        } else {
            job.has_next = true;
            break;
        }
    }
    closedir(dir);
    if (job.error.empty() && job.entries.empty() && job.page > 0) {
        job.page = 0;
        list(job);
        return;
    }
    job.listed = job.error.empty();
}

int info(Job &job)
{
    struct stat details;
    if (stat(job.path.c_str(), &details) != 0) {
        return errno;
    }
    const bool folder = S_ISDIR(details.st_mode);
    char modified[24] = "-";
    struct tm local;
    if (details.st_mtime && localtime_r(&details.st_mtime, &local)) {
        strftime(modified, sizeof(modified), "%Y-%m-%d %H:%M:%S", &local);
    }
    char text[128];
    if (folder) {
        std::snprintf(text, sizeof(text), "文件夹\n修改时间\n%s", modified);
    } else {
        // FAT file sizes are unsigned 32-bit even when off_t is signed 32-bit.
        std::snprintf(text, sizeof(text), "文件\n大小  %" PRIu32 " B\n修改时间\n%s",
                      static_cast<uint32_t>(details.st_size), modified);
    }
    job.info = text;
    return 0;
}

int rename_without_replacing(const std::string &from, const std::string &to)
{
    struct stat details;
    if (strcasecmp(from.c_str(), to.c_str()) != 0) {
        if (stat(to.c_str(), &details) == 0) {
            return EEXIST;
        }
        if (errno != ENOENT) {
            return errno;
        }
    }
    return rename(from.c_str(), to.c_str()) == 0 ? 0 : errno;
}

std::string temporary_path(const std::string &directory)
{
    char suffix[24];
    std::snprintf(suffix, sizeof(suffix), "/.write-%08" PRIx32 ".tmp", esp_random());
    return directory + suffix;
}

int copy_file(const std::string &from, const std::string &to)
{
    struct stat details;
    if (stat(from.c_str(), &details) != 0) {
        return errno;
    }
    if (!S_ISREG(details.st_mode)) {
        return EISDIR;
    }
    constexpr size_t BUFFER_SIZE = 16 * 1024;
    std::unique_ptr<void, decltype(&std::free)> buffer(
        heap_caps_malloc(BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT), &std::free);
    if (!buffer) {
        return ENOMEM;
    }
    const int input = open(from.c_str(), O_RDONLY);
    if (input < 0) {
        return errno;
    }
    const std::string temporary = temporary_path(to.substr(0, to.find_last_of('/')));
    const int output = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (output < 0) {
        const int error = errno;
        close(input);
        return error;
    }
    int error = 0;
    for (;;) {
        const ssize_t read_size = read(input, buffer.get(), BUFFER_SIZE);
        if (read_size <= 0) {
            error = read_size < 0 ? errno : 0;
            break;
        }
        const ssize_t written = write(output, buffer.get(), read_size);
        if (written != read_size) {
            error = written < 0 ? errno : ENOSPC;
            break;
        }
    }
    if (error == 0 && fsync(output) != 0) {
        error = errno;
    }
    if (close(output) != 0 && error == 0) {
        error = errno;
    }
    close(input);
    if (error == 0) {
        error = rename_without_replacing(temporary, to);
    }
    if (error) {
        unlink(temporary.c_str());
    }
    return error;
}

int paste(Job &job)
{
    const std::string original = job.path.substr(job.path.find_last_of('/') + 1);
    std::string name = original;
    const size_t dot = original.find_last_of('.');
    const bool has_extension = dot != std::string::npos && dot != 0;
    for (unsigned i = 2; i <= 1000; ++i) {
        if (!valid_name(name) || reserved_name(job.directory, name.c_str())) {
            return ENAMETOOLONG;
        }
        const std::string destination = job.directory + '/' + name;
        struct stat details;
        if (stat(destination.c_str(), &details) != 0) {
            return errno == ENOENT ? copy_file(job.path, destination) : errno;
        }
        name = original.substr(0, has_extension ? dot : original.size()) + " (" + std::to_string(i) + ")" +
               (has_extension ? original.substr(dot) : "");
    }
    return EEXIST;
}

int file_action(Job &job)
{
    switch (job.action) {
    case Action::Info:
        return info(job);
    case Action::Rename:
        if (reserved_name(job.directory, job.name.c_str())) {
            return EINVAL;
        }
        return valid_name(job.name) ? rename_without_replacing(job.path, job.directory + '/' + job.name) : EINVAL;
    case Action::NewFolder:
        if (!valid_name(job.name) ||
                reserved_name(job.directory, job.name.c_str())) {
            return EINVAL;
        }
        return mkdir((job.directory + '/' + job.name).c_str(), 0777) == 0 ? 0 : errno;
    case Action::Paste:
        return paste(job);
    case Action::Remove: {
        struct stat details;
        if (stat(job.path.c_str(), &details) != 0) {
            return errno;
        }
        const int result = S_ISDIR(details.st_mode) ? rmdir(job.path.c_str()) : unlink(job.path.c_str());
        return result == 0 ? 0 : errno;
    }
    default:
        return 0;
    }
}

esp_err_t reject_file(httpd_req_t *request, httpd_err_code_t status, const char *message)
{
    httpd_resp_set_hdr(request, "Connection", "close");
    httpd_resp_send_err(request, status, message);
    return ESP_FAIL;
}

esp_err_t mount_volume(Volume volume)
{
    return volume == Volume::Internal ? internal_storage_mount() : sd_storage_mount();
}

const char *store_file(httpd_req_t *request, Volume volume, const std::string &directory,
                       const std::string &name, bool *collision = nullptr)
{
    char bulk_header[4] = {};
    const bool has_bulk_header =
        httpd_req_get_hdr_value_str(request, "X-NOR-Bulk", bulk_header, sizeof(bulk_header)) == ESP_OK;
    const bool use_bulk = volume == Volume::Internal &&
        (has_bulk_header ? std::strcmp(bulk_header, "1") == 0 : request->content_len >= 64 * 1024);
    NorEraseBatchScope batching(use_bulk);
    uint64_t free_bytes;
    if (esp_vfs_fat_info(root_path(volume), nullptr, &free_bytes) != ESP_OK) {
        return "Could not read available space.";
    }
    if (request->content_len > free_bytes) {
        return "Not enough space on the selected volume.";
    }
    const std::string destination = directory + '/' + name;
    struct stat details;
    if (stat(destination.c_str(), &details) == 0) {
        if (collision) *collision = true;
        return "A file with this name already exists.";
    }
    if (errno != ENOENT) {
        return "Could not check the destination filename.";
    }
    constexpr size_t SD_CHUNK = 32 * 1024;
    constexpr size_t FLASH_CHUNK = 16 * 1024;
    const bool to_sd = volume == Volume::Sd;
    const size_t bulk_size = std::min<size_t>(512 * 1024,
        std::max<size_t>(FLASH_CHUNK, request->content_len / 4096 * 4096));
    const size_t buffer_size = to_sd ? SD_CHUNK : use_bulk ? bulk_size : FLASH_CHUNK;
    void *memory = heap_caps_aligned_alloc(128, buffer_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    std::unique_ptr<char, decltype(&std::free)> buffer(static_cast<char *>(memory), &std::free);
    if (!buffer) {
        return "Out of memory.";
    }
    const std::string temporary = temporary_path(directory);
    const int output = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (output < 0) {
        return "Could not create the file.";
    }
    const char *error = nullptr;
    bool sd_io_failed = false;
    size_t remaining = request->content_len;
    size_t buffered = 0;
    while (remaining && !error) {
        const size_t limit = std::min(remaining, buffer_size - buffered);
        const int length = httpd_req_recv(request, buffer.get() + buffered, limit);
        if (length <= 0) {
            error = length == HTTPD_SOCK_ERR_TIMEOUT ? "接收文件超时。" : "上传连接已断开。";
            break;
        }
        remaining -= length;
        buffered += length;
        // TCP packets are arbitrary sizes. Submit full, aligned batches to both volumes.
        if (buffered == buffer_size || remaining == 0) {
            const auto written = write(output, buffer.get(), buffered);
            if (written < 0 || static_cast<size_t>(written) != buffered) {
                ESP_LOGW("web_storage", "%s write failed after %zu bytes: errno=%d, written=%d",
                         to_sd ? "TF" : "flash", request->content_len - remaining - buffered, errno, (int)written);
                sd_io_failed = to_sd;
                error = to_sd ? "TF 卡写入失败，文件未保存。" : "机内存储写入失败。";
            }
            buffered = 0;
        }
    }
    if (!error && fsync(output) != 0) {
        ESP_LOGW("web_storage", "File sync failed: errno=%d", errno);
        sd_io_failed = to_sd;
        error = to_sd ? "TF 卡同步失败，文件未保存。" : "机内存储同步失败。";
    }
    if (close(output) != 0) {
        ESP_LOGW("web_storage", "File close failed: errno=%d", errno);
        sd_io_failed = to_sd;
        if (!error) error = "文件关闭失败，文件未保存。";
    }
    if (!error) {
        const int result = rename_without_replacing(temporary, destination);
        if (result != 0) {
            if (collision) *collision = result == EEXIST;
            error = "Could not save the file under the selected name.";
        }
    }
    if (error) {
        // A failed SD transaction can leave FatFs unable to flush or list directories.
        if (sd_io_failed && !camera_media_uses_path(root_path(volume)) && !voice_recording::uses_path(root_path(volume)) &&
                !music_playback::uses_path(root_path(volume))) {
            if (sd_storage_unmount() == ESP_OK && sd_storage_mount() == ESP_OK) {
                unlink(temporary.c_str());
            }
        } else {
            unlink(temporary.c_str());
        }
    }
    return error;
}

} // namespace

const char *root_path(Volume volume)
{
    return volume == Volume::Internal ? INTERNAL_STORAGE_ROOT : sd_storage_root();
}

bool is_audio_path(const std::string &path)
{
    if (path.size() < 4) {
        return false;
    }
    const char *extension = path.c_str() + path.size() - 4;
    return strcasecmp(extension, ".mp3") == 0 || strcasecmp(extension, ".wav") == 0;
}

void execute(Job &job)
{
    const bool internal = job.volume == Volume::Internal;
    job.available = !internal || internal_storage_available();
    job.mounted = internal ? internal_storage_is_mounted() : sd_storage_is_mounted();
    const bool volume_change = job.action == Action::Eject || job.action == Action::Format;
    const bool entry_change = job.action == Action::Remove || job.action == Action::Rename;
    if ((volume_change && camera_media_uses_path(root_path(job.volume))) ||
            (entry_change && camera_media_uses_path(job.path.c_str()))) {
        job.error = "请先停止录像并等待照片保存完成";
        return;
    }
    if ((volume_change && voice_recording::uses_path(root_path(job.volume))) ||
            (entry_change && voice_recording::uses_path(job.path))) {
        job.error = "请先停止录音";
        return;
    }
    if ((volume_change && music_playback::uses_path(root_path(job.volume))) ||
            (entry_change && music_playback::uses_path(job.path))) {
        job.error = "请先停止播放";
        return;
    }
    esp_err_t result = ESP_OK;
    switch (job.action) {
    case Action::Mount:
        result = mount_volume(job.volume);
        break;
    case Action::Eject:
        result = internal ? ESP_ERR_NOT_SUPPORTED : sd_storage_unmount();
        break;
    case Action::Format:
        result = internal ? internal_storage_format() : sd_storage_format();
        break;
    default:
        break;
    }
    job.mounted = internal ? internal_storage_is_mounted() : sd_storage_is_mounted();
    if (result != ESP_OK) {
        job.error = esp_err_to_name(result);
        return;
    }
    if (!job.mounted) {
        return;
    }
    const int error = file_action(job);
    if (error) {
        job.error = std::strerror(error);
    } else if (job.action != Action::Info) {
        list(job);
        if (job.listed && !job.music_only) {
            esp_vfs_fat_info(root_path(job.volume), &job.total_bytes, &job.free_bytes);
        }
    }
}

extern "C" esp_err_t internal_storage_receive_file(httpd_req_t *request)
{
    char type[sizeof("application/octet-stream")];
    if (httpd_req_get_hdr_value_str(request, "Content-Type", type, sizeof(type)) != ESP_OK ||
            std::strcmp(type, "application/octet-stream") != 0) {
        return reject_file(request, HTTPD_400_BAD_REQUEST, "Send the file as application/octet-stream.");
    }
    char header[((MAX_NAME_BYTES + 2) / 3) * 4 + 1];
    unsigned char filename[MAX_NAME_BYTES];
    size_t length;
    if (httpd_req_get_hdr_value_str(request, "X-File-Name", header, sizeof(header)) != ESP_OK ||
            mbedtls_base64_decode(filename, sizeof(filename), &length,
                                  reinterpret_cast<const unsigned char *>(header), std::strlen(header)) != 0) {
        return reject_file(request, HTTPD_400_BAD_REQUEST, "Invalid filename header.");
    }
    const std::string name(reinterpret_cast<const char *>(filename), length);
    if (!valid_name(name) || name.front() == ' ' || reserved_name(INTERNAL_STORAGE_ROOT, name.c_str())) {
        return reject_file(request, HTTPD_400_BAD_REQUEST, "Invalid filename.");
    }
    if (!internal_storage_lock(pdMS_TO_TICKS(1000))) {
        return reject_file(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Storage is busy. Retry shortly.");
    }
    const char *error = mount_volume(Volume::Internal) == ESP_OK
                        ? store_file(request, Volume::Internal, INTERNAL_STORAGE_ROOT, name)
                        : "Internal storage is unavailable.";
    internal_storage_unlock();
    if (error) {
        return reject_file(request, HTTPD_500_INTERNAL_SERVER_ERROR, error);
    }
    return httpd_resp_sendstr(request, "File saved to internal storage.");
}


namespace {

extern const char storage_page_start[] asm("_binary_storage_page_html_start");
constexpr size_t MAX_WEB_PATH_BYTES = 1024;
constexpr size_t TRANSFER_CHUNK = 16 * 1024;

class StorageLock {
public:
    StorageLock() : held(internal_storage_lock(pdMS_TO_TICKS(1000))) {}
    ~StorageLock() { if (held) internal_storage_unlock(); }
    explicit operator bool() const { return held; }

private:
    bool held;
};

std::string query_value(const std::string &query, const char *key)
{
    std::string value(query.size() + 1, '\0');
    if (httpd_query_key_value(query.c_str(), key, value.data(), value.size()) != ESP_OK) {
        return {};
    }
    value.resize(std::strlen(value.c_str()));
    return value;
}

bool decode_base64(std::string encoded, std::string &decoded)
{
    std::replace(encoded.begin(), encoded.end(), '-', '+');
    std::replace(encoded.begin(), encoded.end(), '_', '/');
    encoded.append((4 - encoded.size() % 4) % 4, '=');
    decoded.resize(encoded.size() / 4 * 3);
    size_t length = 0;
    if (!encoded.empty() &&
        mbedtls_base64_decode(reinterpret_cast<unsigned char *>(decoded.data()), decoded.size(), &length,
                             reinterpret_cast<const unsigned char *>(encoded.data()), encoded.size()) != 0) {
        return false;
    }
    decoded.resize(length);
    return decoded.find('\0') == std::string::npos;
}

bool read_web_name(httpd_req_t *req, std::string &name)
{
    char encoded[(MAX_NAME_BYTES + 2) / 3 * 4 + 1];
    return httpd_req_get_hdr_value_str(req, "X-File-Name", encoded, sizeof(encoded)) == ESP_OK &&
           decode_base64(encoded, name) && valid_name(name) && name.front() != ' ';
}

struct FileRequest {
    Volume volume = Volume::Internal;
    std::string path;
    std::string action;
    size_t page = 0;
    bool preview = false;
};

bool parse_file_request(httpd_req_t *req, FileRequest &params)
{
    const size_t length = httpd_req_get_url_query_len(req);
    std::string query(length + 1, '\0');
    if (length && httpd_req_get_url_query_str(req, query.data(), query.size()) != ESP_OK) {
        return false;
    }

    const std::string volume = query_value(query, "v");
    if (volume == "sd") {
        params.volume = Volume::Sd;
    } else if (volume != "internal") {
        return false;
    }
    if (!decode_base64(query_value(query, "p"), params.path) || params.path.size() > MAX_WEB_PATH_BYTES) {
        return false;
    }

    params.action = query_value(query, "a");
    params.preview = query_value(query, "view") == "1";
    const std::string page = query_value(query, "page");
    if (!page.empty()) {
        char *last;
        const unsigned long number = std::strtoul(page.c_str(), &last, 10);
        if (*last || number > 100000) {
            return false;
        }
        params.page = number;
    }
    return true;
}

bool resolve_web_path(const FileRequest &params, std::string &absolute)
{
    absolute = root_path(params.volume);
    for (size_t start = 0; start < params.path.size();) {
        const size_t separator = params.path.find('/', start);
        const std::string name = params.path.substr(start, separator - start);
        if (!valid_name(name) || reserved_name(absolute, name.c_str())) {
            return false;
        }

        // Resolve actual long directory entries instead of accepting FAT short-name aliases.
        DIR *dir = opendir(absolute.c_str());
        if (!dir) {
            return false;
        }
        std::string canonical;
        while (const dirent *entry = readdir(dir)) {
            if (strcasecmp(entry->d_name, name.c_str()) == 0 && !reserved_name(absolute, entry->d_name)) {
                canonical = entry->d_name;
                break;
            }
        }
        closedir(dir);
        if (canonical.empty()) {
            return false;
        }
        absolute += '/' + canonical;
        if (separator == std::string::npos) {
            return true;
        }
        start = separator + 1;
        if (start == params.path.size()) {
            return false;
        }
    }
    return true;
}

esp_err_t storage_unavailable(httpd_req_t *req, Volume volume)
{
    return reject_file(req, HTTPD_404_NOT_FOUND, volume == Volume::Sd ? "TF 卡未就绪或无法挂载。"
                                                                    : "机内存储无法挂载。");
}

esp_err_t storage_conflict(httpd_req_t *req, const char *message)
{
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, message);
    return ESP_FAIL;
}

esp_err_t show_storage_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    return httpd_resp_sendstr(req, storage_page_start);
}

esp_err_t send_file_listing(httpd_req_t *req, const Job &job)
{
    const std::unique_ptr<cJSON, decltype(&cJSON_Delete)> response(cJSON_CreateObject(), cJSON_Delete);
    cJSON *entries = response ? cJSON_AddArrayToObject(response.get(), "entries") : nullptr;
    if (!entries || !cJSON_AddNumberToObject(response.get(), "page", job.page) ||
        !cJSON_AddBoolToObject(response.get(), "has_next", job.has_next) ||
        !cJSON_AddNumberToObject(response.get(), "free_bytes", job.free_bytes) ||
        !cJSON_AddNumberToObject(response.get(), "total_bytes", job.total_bytes)) {
        return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足。");
    }

    for (const auto &entry : job.entries) {
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddItemToArray(entries, item)) {
            cJSON_Delete(item);
            return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足。");
        }
        if (!cJSON_AddStringToObject(item, "name", entry.name.c_str()) ||
            !cJSON_AddBoolToObject(item, "directory", entry.directory)) {
            return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足。");
        }
        struct stat details;
        if (!entry.directory && stat((job.directory + '/' + entry.name).c_str(), &details) == 0) {
            if (!cJSON_AddNumberToObject(item, "size", static_cast<uint32_t>(details.st_size))) {
                return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足。");
            }
        }
    }

    const std::unique_ptr<char, decltype(&cJSON_free)> json(cJSON_PrintUnformatted(response.get()), cJSON_free);
    if (!json) {
        return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足。");
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json.get());
}

esp_err_t list_web_files(httpd_req_t *req)
{
    FileRequest params;
    if (!parse_file_request(req, params)) {
        return reject_file(req, HTTPD_400_BAD_REQUEST, "卷名或文件路径无效。");
    }
    StorageLock lock;
    if (!lock) {
        return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "存储正在使用，请稍后重试。");
    }
    if (mount_volume(params.volume) != ESP_OK) {
        return storage_unavailable(req, params.volume);
    }

    Job job{.action = Action::List, .volume = params.volume, .page = params.page};
    if (!resolve_web_path(params, job.directory)) {
        return reject_file(req, HTTPD_404_NOT_FOUND, "找不到该目录。");
    }
    if (params.action == "probe") {
        return httpd_resp_sendstr(req, "OK");
    }
    execute(job);
    if (!job.listed) {
        return reject_file(req, HTTPD_404_NOT_FOUND, "无法读取该目录。");
    }
    return send_file_listing(req, job);
}

esp_err_t change_web_files(httpd_req_t *req)
{
    char source[2];
    FileRequest params;
    if (httpd_req_get_hdr_value_str(req, "X-Storage-Request", source, sizeof(source)) != ESP_OK ||
        source[0] != '1' || !parse_file_request(req, params)) {
        return reject_file(req, HTTPD_400_BAD_REQUEST, "文件操作参数无效。");
    }
    StorageLock lock;
    if (!lock) {
        return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "存储正在使用，请稍后重试。");
    }
    if (mount_volume(params.volume) != ESP_OK) {
        return storage_unavailable(req, params.volume);
    }

    std::string path;
    if (!resolve_web_path(params, path)) {
        return reject_file(req, HTTPD_404_NOT_FOUND, "找不到该文件或目录。");
    }
    Job job{.volume = params.volume};
    std::string name;
    if (params.action != "delete" && !read_web_name(req, name)) {
        return reject_file(req, HTTPD_400_BAD_REQUEST, "文件名无效。");
    }

    if (params.action == "upload" || params.action == "mkdir" || params.action == "ensure-dir") {
        if (params.path.size() + (params.path.empty() ? 0 : 1) + name.size() > MAX_WEB_PATH_BYTES) {
            return reject_file(req, HTTPD_400_BAD_REQUEST, "文件路径过长。");
        }
        struct stat details;
        if (stat(path.c_str(), &details) != 0 || !S_ISDIR(details.st_mode)) {
            return reject_file(req, HTTPD_404_NOT_FOUND, "找不到上传目录。");
        }
        if (reserved_name(path, name.c_str())) {
            return reject_file(req, HTTPD_400_BAD_REQUEST, "该名称保留给系统使用。");
        }
        if (params.action == "upload") {
            char type[sizeof("application/octet-stream")];
            if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
                std::strcmp(type, "application/octet-stream") != 0) {
                return reject_file(req, HTTPD_400_BAD_REQUEST, "上传格式无效。");
            }
            bool collision = false;
            const char *error = store_file(req, params.volume, path, name, &collision);
            if (collision) {
                return storage_conflict(req, "同名文件或文件夹已存在。");
            }
            return error ? reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, error)
                         : httpd_resp_sendstr(req, "OK");
        }
        job.action = Action::NewFolder;
        job.directory = path;
        job.name = name;
        const int result = file_action(job);
        if (!result) return httpd_resp_sendstr(req, "OK");
        if (result == EEXIST) {
            if (params.action == "ensure-dir") {
                params.path += (params.path.empty() ? "" : "/") + name;
                std::string existing;
                if (resolve_web_path(params, existing) && stat(existing.c_str(), &details) == 0 && S_ISDIR(details.st_mode)) {
                    return httpd_resp_sendstr(req, "OK");
                }
            }
            return storage_conflict(req, "同名文件或文件夹已存在。");
        }
        return reject_file(req, HTTPD_400_BAD_REQUEST, std::strerror(result));
    } else if (!params.path.empty() && (params.action == "rename" || params.action == "delete")) {
        const size_t separator = params.path.rfind('/');
        const size_t prefix = separator == std::string::npos ? 0 : separator + 1;
        if (params.action == "rename" && prefix + name.size() > MAX_WEB_PATH_BYTES) {
            return reject_file(req, HTTPD_400_BAD_REQUEST, "文件路径过长。");
        }
        job.action = params.action == "rename" ? Action::Rename : Action::Remove;
        job.path = path;
        job.directory = path.substr(0, path.find_last_of('/'));
    } else {
        return reject_file(req, HTTPD_400_BAD_REQUEST, "文件操作无效。");
    }
    job.name = name;
    execute(job);
    return job.error.empty() ? httpd_resp_sendstr(req, "OK")
                             : reject_file(req, HTTPD_400_BAD_REQUEST, job.error.c_str());
}

const char *preview_type(const std::string &path)
{
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) {
        return nullptr;
    }
    const char *extension = path.c_str() + dot;
    static const struct { const char *extension; const char *type; } formats[] = {
        {".txt", "text/plain; charset=utf-8"}, {".csv", "text/plain; charset=utf-8"},
        {".log", "text/plain; charset=utf-8"}, {".json", "text/plain; charset=utf-8"},
        {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"},
        {".webp", "image/webp"}, {".gif", "image/gif"}, {".bmp", "image/bmp"},
        {".mp3", "audio/mpeg"}, {".wav", "audio/wav"}, {".mp4", "video/mp4"}
    };
    for (const auto &format : formats) {
        if (strcasecmp(extension, format.extension) == 0) {
            return format.type;
        }
    }
    return nullptr;
}

std::string encode_filename(const char *name)
{
    constexpr const char *HEX = "0123456789ABCDEF";
    std::string value;
    for (; *name; ++name) {
        const auto c = static_cast<unsigned char>(*name);
        value += '%';
        value += HEX[c >> 4];
        value += HEX[c & 15];
    }
    return value;
}

bool parse_range(const char *text, uint64_t total, uint64_t &start, uint64_t &count)
{
    if (!total || std::strncmp(text, "bytes=", 6) != 0) {
        return false;
    }
    text += 6;
    char *end;
    uint64_t last = total - 1;
    if (*text == '-') {
        const uint64_t suffix = std::strtoull(text + 1, &end, 10);
        if (*end || !suffix || text[1] < '0' || text[1] > '9') {
            return false;
        }
        start = suffix >= total ? 0 : total - suffix;
    } else {
        if (*text < '0' || *text > '9') return false;
        start = std::strtoull(text, &end, 10);
        if (*end != '-') return false;
        text = end + 1;
        if (*text) {
            if (*text < '0' || *text > '9') return false;
            last = std::min(std::strtoull(text, &end, 10), static_cast<unsigned long long>(last));
            if (*end) return false;
        }
    }
    if (start > last || start > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
        return false;
    }
    count = last - start + 1;
    return true;
}

esp_err_t download_web_file(httpd_req_t *req)
{
    FileRequest params;
    if (!parse_file_request(req, params) || params.path.empty()) {
        return reject_file(req, HTTPD_400_BAD_REQUEST, "文件路径无效。");
    }
    StorageLock lock;
    if (!lock) {
        return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "存储正在使用，请稍后重试。");
    }
    if (mount_volume(params.volume) != ESP_OK) {
        return storage_unavailable(req, params.volume);
    }
    std::string path;
    struct stat details;
    if (!resolve_web_path(params, path) || stat(path.c_str(), &details) != 0 || !S_ISREG(details.st_mode)) {
        return reject_file(req, HTTPD_404_NOT_FOUND, "找不到该文件。");
    }
    if (voice_recording::uses_path(path)) {
        return reject_file(req, HTTPD_400_BAD_REQUEST, "请先停止录音。");
    }
    if (camera_media_uses_path(path.c_str())) {
        return reject_file(req, HTTPD_400_BAD_REQUEST, "文件正在保存，请先停止录像并等待保存完成。");
    }

    const auto total = static_cast<uint32_t>(details.st_size);
    char range[80];
    char content_range[85];
    uint64_t start = 0;
    uint64_t count = total;
    const bool partial = httpd_req_get_hdr_value_len(req, "Range") > 0;
    if (partial && (httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) != ESP_OK ||
                    !parse_range(range, total, start, count))) {
        std::snprintf(content_range, sizeof(content_range), "bytes */%" PRIu32, total);
        httpd_resp_set_status(req, "416 Range Not Satisfiable");
        httpd_resp_set_hdr(req, "Content-Range", content_range);
        return httpd_resp_send(req, nullptr, 0);
    }

    struct InputFile {
        int fd;
        ~InputFile() { if (fd >= 0) close(fd); }
    };
    const InputFile input{open(path.c_str(), O_RDONLY)};
    if (input.fd < 0 || (start && lseek(input.fd, static_cast<off_t>(start), SEEK_SET) < 0)) {
        return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "无法读取文件。");
    }
    const std::unique_ptr<char, decltype(&std::free)> buffer(
        static_cast<char *>(heap_caps_aligned_alloc(128, TRANSFER_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), &std::free);
    if (!buffer) {
        return reject_file(req, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足。");
    }
    const char *type = params.preview ? preview_type(path) : nullptr;
    httpd_resp_set_type(req, type ? type : "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
    const std::string disposition = type ? "inline" :
        "attachment; filename=\"download\"; filename*=UTF-8''" + encode_filename(path.c_str() + path.find_last_of('/') + 1);
    httpd_resp_set_hdr(req, "Content-Disposition", disposition.c_str());
    if (partial) {
        std::snprintf(content_range, sizeof(content_range), "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu32,
                      start, start + count - 1, total);
        httpd_resp_set_status(req, "206 Partial Content");
        httpd_resp_set_hdr(req, "Content-Range", content_range);
    }
    while (count) {
        const size_t wanted = std::min<uint64_t>(count, TRANSFER_CHUNK);
        // Keep the aligned request intact down to FatFs/SDMMC; stdio can split
        // fread into its smaller refill buffer and lose multi-sector DMA.
        const ssize_t actual = read(input.fd, buffer.get(), wanted);
        if (actual < 0 || static_cast<size_t>(actual) != wanted ||
            httpd_resp_send_chunk(req, buffer.get(), actual) != ESP_OK) {
            return ESP_FAIL;
        }
        count -= actual;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

} // namespace

extern "C" esp_err_t file_manager_http_register(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        {.uri = "/storage", .method = HTTP_GET, .handler = show_storage_page},
        {.uri = "/files", .method = HTTP_POST, .handler = internal_storage_receive_file},
        {.uri = "/api/files", .method = HTTP_GET, .handler = list_web_files},
        {.uri = "/api/files", .method = HTTP_POST, .handler = change_web_files},
        {.uri = "/api/files/download", .method = HTTP_GET, .handler = download_web_file},
        {.uri = "/api/storage/benchmark", .method = HTTP_POST, .handler = storage_benchmark_http},
    };
    for (const auto &route : routes) {
        const esp_err_t err = httpd_register_uri_handler(server, &route);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

} // namespace file_manager
