#include "voice_recording.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <new>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "audio_session.h"
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "internal_storage.h"
#include "music_playback.hpp"
#include "op_guard.h"
#include "sd_storage.h"
#include "camera_media.h"
#include "wav_pcm.hpp"

namespace voice_recording {
namespace {

using file_manager::Volume;
constexpr char TAG[] = "voice_recorder";
constexpr unsigned FRAME_BYTES = CHANNELS * sizeof(int16_t);
constexpr unsigned BYTE_RATE = SAMPLE_RATE * FRAME_BYTES;
constexpr float MIC_GAIN_DB = 30.0f;
constexpr uintptr_t SD_DESTINATION = 1;
constexpr uintptr_t ENABLE_DENOISE = 2;
constexpr uint64_t HEADROOM = 16 * 1024;
constexpr size_t SD_WRITE_BUFFER = 4096;
constexpr uint32_t SD_DMA_CAPS = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
std::mutex state_lock;
Status current;
std::atomic_bool stop_requested;
std::string active_path;

struct Recording {
    FILE *file = nullptr;
    std::unique_ptr<char, decltype(&std::free)> buffer{nullptr, &std::free};
    std::string final_path;
    std::string temporary_path;
    uint32_t limit = LONG_MAX - 44;
};

int ensure_recording_directory(const std::string &directory)
{
    struct stat info;
    if (stat(directory.c_str(), &info) == 0) {
        return S_ISDIR(info.st_mode) ? 0 : ENOTDIR;
    }
    if (errno != ENOENT) {
        return errno;
    }
    return mkdir(directory.c_str(), 0777) == 0 ? 0 : errno;
}

const char *open_recording(Volume volume, Recording &recording)
{
    const auto *root = file_manager::root_path(volume);
    const bool to_sd = volume == Volume::Sd;
    const esp_err_t mount = to_sd ? sd_storage_mount() : internal_storage_mount();
    if (mount != ESP_OK) {
        ESP_LOGE(TAG, "Mount %s failed: %s", root, esp_err_to_name(mount));
        return to_sd ? "TF 卡挂载失败" : "机内存储挂载失败";
    }
    const std::string directory = std::string(root) + "/Recordings";
    int directory_error = ensure_recording_directory(directory);
    if (to_sd && (directory_error == EIO || directory_error == ENODEV || directory_error == ETIMEDOUT) &&
            !music_playback::uses_path(root) && !camera_media_uses_path(root)) {
        ESP_LOGW(TAG, "Recovering TF mount after access to %s failed: errno %d", directory.c_str(), directory_error);
        esp_err_t recovered = sd_storage_unmount();
        if (recovered == ESP_OK) {
            recovered = sd_storage_mount();
        }
        if (recovered != ESP_OK) {
            ESP_LOGE(TAG, "Remount %s failed: %s", root, esp_err_to_name(recovered));
            return "TF 卡重新挂载失败";
        }
        directory_error = ensure_recording_directory(directory);
    }
    if (directory_error) {
        ESP_LOGE(TAG, "Prepare %s failed: errno %d", directory.c_str(), directory_error);
        return directory_error == ENOTDIR ? "录音目录被同名文件占用" : "无法访问录音目录";
    }

    if (to_sd) {
        // A missing FAT32 free-cluster count can make the initial space check scan the entire card.
        recording.buffer.reset(static_cast<char *>(heap_caps_malloc(
            SD_WRITE_BUFFER, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (!recording.buffer) {
            return "内存不足";
        }
    } else {
        uint64_t free_bytes;
        const esp_err_t space = esp_vfs_fat_info(root, nullptr, &free_bytes);
        if (space != ESP_OK) {
            ESP_LOGE(TAG, "Query free space on %s failed: %s", root, esp_err_to_name(space));
            return "无法读取存储空间";
        }
        if (free_bytes <= HEADROOM + RecordingDsp::HOP * FRAME_BYTES) {
            return "存储空间不足";
        }
        recording.limit = std::min<uint64_t>(free_bytes - HEADROOM, recording.limit);
    }
    const time_t now = std::time(nullptr);
    std::tm local;
    char stamp[22] = "REC";
    if (localtime_r(&now, &local) && local.tm_year >= 124) {
        std::strftime(stamp, sizeof(stamp), "REC-%Y%m%d-%H%M%S", &local);
    }
    for (unsigned i = 0; i < 1000; ++i) {
        recording.final_path = directory + '/' + stamp + (i ? "-" + std::to_string(i) : "") + ".wav";
        struct stat info;
        if (stat(recording.final_path.c_str(), &info) == 0) {
            continue;
        }
        if (errno != ENOENT) {
            break;
        }
        recording.temporary_path = recording.final_path + ".part";
        const int fd = open(recording.temporary_path.c_str(), O_RDWR | O_CREAT | O_EXCL, 0666);
        if (fd >= 0) {
            recording.file = fdopen(fd, "w+b");
            if (!recording.file) {
                ESP_LOGE(TAG, "Open recording stream failed: errno %d", errno);
                close(fd);
                unlink(recording.temporary_path.c_str());
                return "无法创建录音文件";
            }
            // Flush TF audio in sector-sized groups, using the same alignment as file uploads.
            const int buffering = to_sd ? std::setvbuf(recording.file, recording.buffer.get(), _IOFBF, SD_WRITE_BUFFER)
                                  : std::setvbuf(recording.file, nullptr, _IONBF, 0);
            if (buffering != 0) {
                std::fclose(recording.file);
                recording.file = nullptr;
                unlink(recording.temporary_path.c_str());
                return "无法设置录音缓冲";
            }
            {
                std::lock_guard guard(state_lock);
                active_path = recording.temporary_path;
            }
            return nullptr;
        }
        if (errno != EEXIST) {
            break;
        }
    }
    ESP_LOGE(TAG, "Create recording in %s failed: errno %d", directory.c_str(), errno);
    return "无法创建录音文件";
}

const char *write_error()
{
    const int error = errno;
    ESP_LOGE(TAG, "Write recording failed: errno %d, DMA free %zu, largest block %zu", error,
             heap_caps_get_free_size(SD_DMA_CAPS), heap_caps_get_largest_free_block(SD_DMA_CAPS));
    return error == ENOSPC ? "存储空间不足" : "写入录音失败";
}

const char *write_samples(Recording &recording, WavPcm &format, const RecordingDsp::Samples &samples,
                          size_t frames, const Spectrum &spectrum)
{
    const size_t saved = std::fwrite(samples.data(), FRAME_BYTES, frames, recording.file);
    format.data_bytes += saved * FRAME_BYTES;
    if (saved != frames || std::ferror(recording.file)) {
        return write_error();
    }

    int left = 0;
    int right = 0;
    for (size_t i = 0; i < frames; ++i) {
        left = std::max(left, std::abs(static_cast<int>(samples[i * 2])));
        right = std::max(right, std::abs(static_cast<int>(samples[i * 2 + 1])));
    }
    std::lock_guard guard(state_lock);
    current.state = State::Recording;
    current.seconds = format.data_bytes / BYTE_RATE;
    current.left = std::min(100, left * 100 / 32768);
    current.right = std::min(100, right * 100 / 32768);
    current.spectrum = spectrum;
    return nullptr;
}

const char *capture(Recording &recording, WavPcm &format, bool denoise)
{
    const std::unique_ptr<RecordingDsp> dsp(new (std::nothrow) RecordingDsp(denoise));
    if (!dsp) {
        return "内存不足";
    }
    static esp_codec_dev_handle_t microphone;
    if (!microphone) {
        microphone = bsp_audio_codec_microphone_init();
    }
    esp_codec_dev_sample_info_t sample{};
    sample.sample_rate = SAMPLE_RATE;
    sample.channel = CHANNELS;
    sample.bits_per_sample = 16;
    if (!microphone || esp_codec_dev_open(microphone, &sample) != ESP_CODEC_DEV_OK) {
        return "麦克风启动失败";
    }
    if (esp_codec_dev_set_in_gain(microphone, MIC_GAIN_DB) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Could not set microphone gain");
    }
    ESP_LOGI(TAG, "Recording at %u Hz, %u channels, denoise %s, DMA free %zu, largest block %zu",
             SAMPLE_RATE, CHANNELS, denoise ? "on" : "off", heap_caps_get_free_size(SD_DMA_CAPS),
             heap_caps_get_largest_free_block(SD_DMA_CAPS));
    RecordingDsp::Samples input;
    RecordingDsp::Samples output;
    size_t pending_frames = 0;
    const char *error = nullptr;
    while (!stop_requested.load()) {
        const size_t remaining_frames = (recording.limit - format.data_bytes) / FRAME_BYTES - pending_frames;
        const size_t frames = std::min(RecordingDsp::HOP, remaining_frames);
        if (!frames) {
            error = "存储空间不足";
            break;
        }
        if (esp_codec_dev_read(microphone, input.data(), frames * FRAME_BYTES) != ESP_CODEC_DEV_OK) {
            error = "读取麦克风失败";
            break;
        }
        std::fill(input.begin() + frames * CHANNELS, input.end(), 0);
        dsp->process(input, output);
        if (pending_frames) {
            error = write_samples(recording, format, output, pending_frames, dsp->spectrum());
            if (error) {
                pending_frames = 0;
                break;
            }
        }
        pending_frames = frames;
    }
    esp_codec_dev_close(microphone);
    if (pending_frames) {
        input.fill(0);
        dsp->process(input, output);
        if (const auto *write_failure = write_samples(recording, format, output, pending_frames, dsp->spectrum())) {
            error = write_failure;
        }
    }
    return error;
}

void record(uintptr_t options)
{
    struct RecordLease {
        ~RecordLease() { op_guard_release(OP_GUARD_VOICE_RECORD); }
    } lease;
    const Volume volume = options & SD_DESTINATION ? Volume::Sd : Volume::Internal;
    Recording recording;
    const char *message = nullptr;
    bool saved = false;
    if (!audio_session_take(pdMS_TO_TICKS(3000))) {
        message = audio_session_available() ? "音频设备正忙" : "麦克风启动失败";
    } else {
        if (internal_storage_lock(portMAX_DELAY)) {
            message = open_recording(volume, recording);
            internal_storage_unlock();
        } else {
            message = "存储正忙";
        }
        WavPcm format{.sample_rate = SAMPLE_RATE, .channels = CHANNELS};
        if (recording.file) {
            message = wav_write_header(recording.file, format) ?
                      capture(recording, format, options & ENABLE_DENOISE) : write_error();
            {
                std::lock_guard guard(state_lock);
                current.state = State::Saving;
            }
        }
        audio_session_release();
        if (recording.file) {
            internal_storage_lock(portMAX_DELAY);
            if (format.data_bytes > 0 && !std::ferror(recording.file)) {
                saved = std::fflush(recording.file) == 0 && wav_write_header(recording.file, format) &&
                        std::fflush(recording.file) == 0 && fsync(fileno(recording.file)) == 0;
                if (!saved) {
                    message = write_error();
                }
            }
            const int closed = std::fclose(recording.file);
            if (saved && (closed != 0 || rename(recording.temporary_path.c_str(), recording.final_path.c_str()) != 0)) {
                ESP_LOGE(TAG, "Save %s failed: errno %d", recording.final_path.c_str(), errno);
                message = "保存录音失败";
                saved = false;
            }
            if (!saved) {
                unlink(recording.temporary_path.c_str());
            } else {
                ESP_LOGI(TAG, "Saved %s (%lu PCM bytes)", recording.final_path.c_str(),
                         static_cast<unsigned long>(format.data_bytes));
            }
            {
                std::lock_guard guard(state_lock);
                active_path.clear();
            }
            internal_storage_unlock();
        }
    }
    {
        std::lock_guard guard(state_lock);
        if (saved) {
            current.last_file = std::move(recording.final_path);
        }
        current.left = current.right = 0;
        current.spectrum = {};
        current.state = saved ? State::Saved : message ? State::Error : State::Idle;
        current.message = message;
    }
}

} // namespace

bool start(Volume volume, bool denoise)
{
    std::lock_guard guard(state_lock);
    if (current.state == State::Starting || current.state == State::Recording || current.state == State::Saving) {
        return false;
    }
    if (!op_guard_try_acquire(OP_GUARD_VOICE_RECORD, nullptr)) {
        current.state = State::Error;
        current.message = "固件升级中，无法录音";
        return false;
    }
    music_playback::stop();
    stop_requested.store(false);
    current.state = State::Starting;
    current.message = nullptr;
    current.seconds = 0;
    const uintptr_t options = (volume == Volume::Sd ? SD_DESTINATION : 0) | (denoise ? ENABLE_DENOISE : 0);
    auto *arg = reinterpret_cast<void *>(options);
    // Keep TF recording's stack out of the internal DMA heap used by SPI and I2S.
    const BaseType_t started = volume == Volume::Sd ? xTaskCreateWithCaps([](void *data) {
        record(reinterpret_cast<uintptr_t>(data));
        vTaskDeleteWithCaps(nullptr);
    }, "voice_recorder", 8192, arg, 5, nullptr, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : xTaskCreate([](void *data) {
        record(reinterpret_cast<uintptr_t>(data));
        vTaskDelete(nullptr);
    }, "voice_recorder", 8192, arg, 5, nullptr);
    if (started != pdPASS) {
        op_guard_release(OP_GUARD_VOICE_RECORD);
        current.state = State::Error;
        current.message = "无法启动录音";
        return false;
    }
    return true;
}

void stop()
{
    stop_requested.store(true);
}

Status status()
{
    std::lock_guard guard(state_lock);
    return current;
}

bool uses_path(const std::string &path)
{
    std::lock_guard guard(state_lock);
    return !active_path.empty() && active_path.size() >= path.size() &&
           strncasecmp(active_path.c_str(), path.c_str(), path.size()) == 0 &&
           (active_path.size() == path.size() || active_path[path.size()] == '/');
}

} // namespace voice_recording
