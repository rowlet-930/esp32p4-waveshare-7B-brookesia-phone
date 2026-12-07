#include "music_playback.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <strings.h>
#include "audio_session.h"
#include "bsp/esp-bsp.h"
#include "decoder/impl/esp_mp3_dec.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "internal_storage.h"
#include "mp3_timeline.hpp"
#include "op_guard.h"
#include "sd_storage.h"
#include "simple_dec/esp_audio_simple_dec.h"
#include "wav_pcm.hpp"

namespace music_playback {
namespace {

constexpr char TAG[] = "music";
std::mutex state_lock;
Status current;
TaskHandle_t worker;
unsigned generation;
int volume = 35;
std::string requested_path;
std::string open_path;
std::optional<unsigned> requested_seek;

bool same_or_child(const std::string &path, const std::string &root)
{
    return path.size() >= root.size() && strncasecmp(path.c_str(), root.c_str(), root.size()) == 0 &&
           (path.size() == root.size() || path[root.size()] == '/');
}

FILE *open_song(const std::string &path)
{
    if (!internal_storage_lock(portMAX_DELAY)) {
        return nullptr;
    }
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (same_or_child(path, INTERNAL_STORAGE_ROOT)) {
        err = internal_storage_mount();
    } else if (same_or_child(path, sd_storage_root())) {
        err = sd_storage_mount();
    }
    FILE *file = err == ESP_OK ? std::fopen(path.c_str(), "rb") : nullptr;
    if (file) {
        std::lock_guard guard(state_lock);
        open_path = path;
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "Mount for playback failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGE(TAG, "Open for playback failed: errno %d", errno);
    }
    internal_storage_unlock();
    return file;
}

void close_song(FILE *file)
{
    internal_storage_lock(portMAX_DELAY);
    std::fclose(file);
    {
        std::lock_guard guard(state_lock);
        open_path.clear();
    }
    internal_storage_unlock();
}

bool skip_id3(FILE *file)
{
    unsigned char header[10];
    if (std::fread(header, 1, sizeof(header), file) != sizeof(header) || std::memcmp(header, "ID3", 3) != 0) {
        return std::fseek(file, 0, SEEK_SET) == 0;
    }
    unsigned length = 0;
    for (size_t i = 6; i < sizeof(header); ++i) {
        if (header[i] & 0x80) {
            return false;
        }
        length = (length << 7) | header[i];
    }
    return std::fseek(file, sizeof(header) + length + (header[3] == 4 && (header[5] & 0x10) ? 10 : 0), SEEK_SET) == 0;
}

bool can_play(unsigned request, int &requested_volume)
{
    for (;;) {
        {
            std::lock_guard guard(state_lock);
            if (request != generation || requested_seek) {
                return false;
            }
            if (current.state != State::Paused) {
                requested_volume = volume;
                return true;
            }
        }
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

esp_codec_dev_handle_t open_speaker(unsigned rate)
{
    static esp_codec_dev_handle_t speaker;
    if (!speaker) {
        speaker = bsp_audio_codec_speaker_init();
    }
    esp_codec_dev_sample_info_t sample{};
    sample.bits_per_sample = 16;
    sample.channel = 1;
    sample.sample_rate = rate;
    return speaker && esp_codec_dev_open(speaker, &sample) == ESP_CODEC_DEV_OK ? speaker : nullptr;
}

bool write_samples(esp_codec_dev_handle_t speaker, int16_t *samples, size_t count, unsigned channels)
{
    if (channels == 2) {
        for (size_t i = 0; i < count; ++i) {
            samples[i] = (static_cast<int>(samples[2 * i]) + samples[2 * i + 1]) / 2;
        }
    }
    return esp_codec_dev_write(speaker, samples, count * sizeof(*samples)) == ESP_CODEC_DEV_OK;
}

void report_position(unsigned request, unsigned seconds)
{
    std::lock_guard guard(state_lock);
    if (request == generation && !requested_seek) {
        if (current.state == State::Loading) {
            current.state = State::Playing;
        }
        current.seconds = current.total_seconds ? std::min(seconds, current.total_seconds) : seconds;
    }
}

const char *decode(FILE *file, esp_audio_simple_dec_handle_t decoder, unsigned request,
                   const Mp3Timeline::Position &position, unsigned &played_seconds)
{
    constexpr size_t INPUT_SIZE = 4096;
    // MPEG-1 Layer III produces at most 1152 samples per channel per frame.
    constexpr size_t PCM_SIZE = 1152 * 2 * sizeof(int16_t);
    std::unique_ptr<uint8_t, decltype(&std::free)> input(
        static_cast<uint8_t *>(heap_caps_malloc(INPUT_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), &std::free);
    std::unique_ptr<uint8_t, decltype(&std::free)> pcm(
        static_cast<uint8_t *>(heap_caps_malloc(PCM_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), &std::free);
    if (!input || !pcm) {
        return "内存不足";
    }
    esp_codec_dev_handle_t speaker = nullptr;
    int speaker_volume = -1;
    esp_audio_simple_dec_info_t format{};
    uint64_t cursor = position.start_sample;
    bool emitted_audio = false;
    const char *error = nullptr;
    int requested_volume;
    while (!error && can_play(request, requested_volume)) {
        const size_t length = std::fread(input.get(), 1, INPUT_SIZE, file);
        if (std::ferror(file)) {
            ESP_LOGE(TAG, "MP3 read failed: errno %d", errno);
            error = "读取音乐失败";
            break;
        }
        if (length == 0) {
            break;
        }
        esp_audio_simple_dec_raw_t raw{
            .buffer = input.get(), .len = static_cast<uint32_t>(length), .eos = std::feof(file) != 0,
        };
        while (raw.len && can_play(request, requested_volume)) {
            esp_audio_simple_dec_out_t frame{.buffer = pcm.get(), .len = PCM_SIZE};
            raw.consumed = 0;
            const auto result = esp_audio_simple_dec_process(decoder, &raw, &frame);
            if ((result == ESP_AUDIO_ERR_DATA_LACK || result == ESP_AUDIO_ERR_CONTINUE) &&
                    cursor < position.target_sample && raw.consumed && raw.consumed <= raw.len) {
                raw.len -= raw.consumed;
                raw.buffer += raw.consumed;
                continue;
            }
            if (result != ESP_AUDIO_ERR_OK || raw.consumed > raw.len || (!raw.consumed && !frame.decoded_size)) {
                ESP_LOGE(TAG, "MP3 decode failed: %d, consumed %u", result, static_cast<unsigned>(raw.consumed));
                error = "MP3 解码失败";
                break;
            }
            raw.len -= raw.consumed;
            raw.buffer += raw.consumed;
            if (!frame.decoded_size) {
                continue;
            }
            if (!speaker) {
                if (esp_audio_simple_dec_get_info(decoder, &format) != ESP_AUDIO_ERR_OK ||
                        !format.sample_rate || format.bits_per_sample != 16 || format.channel < 1 || format.channel > 2) {
                    error = "音频格式不支持";
                    break;
                }
                speaker = open_speaker(format.sample_rate);
                if (!speaker) {
                    error = "扬声器启动失败";
                    break;
                }
                ESP_LOGI(TAG, "Playing MP3, %u Hz, %u input channels", static_cast<unsigned>(format.sample_rate),
                         static_cast<unsigned>(format.channel));
            }
            if (speaker_volume != requested_volume) {
                esp_codec_dev_set_out_vol(speaker, requested_volume);
                speaker_volume = requested_volume;
            }
            auto *samples = reinterpret_cast<int16_t *>(pcm.get());
            size_t count = frame.decoded_size / (sizeof(*samples) * format.channel);
            const size_t discard = cursor < position.target_sample ?
                                   std::min<uint64_t>(count, position.target_sample - cursor) : 0;
            cursor += count;
            samples += discard * format.channel;
            count -= discard;
            if (!count) {
                continue;
            }
            if (!write_samples(speaker, samples, count, format.channel)) {
                error = "扬声器输出失败";
                break;
            }
            emitted_audio = true;
            report_position(request, cursor / format.sample_rate);
        }
    }
    if (speaker) {
        if (!error && can_play(request, requested_volume)) {
            vTaskDelay(pdMS_TO_TICKS(40));
        }
        esp_codec_dev_close(speaker);
    }
    if (emitted_audio) {
        played_seconds = (cursor + format.sample_rate - 1) / format.sample_rate;
    }
    return error ? error : (emitted_audio || position.target_sample) ? nullptr : "没有找到可播放的音频";
}

const char *play_wav(FILE *file, unsigned request)
{
    WavPcm format;
    if (!wav_read_header(file, format)) {
        return "WAV 格式不支持";
    }
    const unsigned stride = format.channels * sizeof(int16_t);
    const uint32_t frames = format.data_bytes / stride;
    {
        std::lock_guard guard(state_lock);
        if (request != generation) {
            return nullptr;
        }
        current.total_seconds = (static_cast<uint64_t>(frames) + format.sample_rate - 1) / format.sample_rate;
    }
    auto speaker = open_speaker(format.sample_rate);
    if (!speaker) {
        return "扬声器启动失败";
    }
    ESP_LOGI(TAG, "Playing WAV, %u Hz, %u input channels", static_cast<unsigned>(format.sample_rate),
             static_cast<unsigned>(format.channels));
    const char *error = nullptr;
    uint32_t frame = 0;
    constexpr size_t SAMPLE_COUNT = 1024;
    std::unique_ptr<int16_t, decltype(&std::free)> samples(
        static_cast<int16_t *>(heap_caps_malloc(SAMPLE_COUNT * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
        &std::free);
    if (!samples) {
        esp_codec_dev_close(speaker);
        return "内存不足";
    }
    int active_volume = -1;
    for (;;) {
        if (std::fseek(file, format.data_offset + static_cast<long>(frame * stride), SEEK_SET) != 0) {
            error = "无法定位播放位置";
            break;
        }
        int requested_volume;
        while (frame < frames && can_play(request, requested_volume)) {
            const size_t count = std::min<size_t>(frames - frame, SAMPLE_COUNT / format.channels);
            if (std::fread(samples.get(), stride, count, file) != count) {
                error = "读取音乐失败";
                break;
            }
            if (active_volume != requested_volume) {
                esp_codec_dev_set_out_vol(speaker, requested_volume);
                active_volume = requested_volume;
            }
            if (!write_samples(speaker, samples.get(), count, format.channels)) {
                error = "扬声器输出失败";
                break;
            }
            frame += count;
            report_position(request, frame / format.sample_rate);
        }
        std::lock_guard guard(state_lock);
        if (request != generation || error) {
            break;
        }
        if (!requested_seek) {
            current.state = State::Finished;
            current.seconds = current.total_seconds;
            break;
        }
        frame = std::min(static_cast<uint64_t>(*requested_seek) * format.sample_rate,
                         static_cast<uint64_t>(frames - 1));
        requested_seek.reset();
    }
    if (!error && frame == frames) {
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    esp_codec_dev_close(speaker);
    return error;
}

const char *play_song(const std::string &path, unsigned request)
{
    if (!op_guard_try_acquire(OP_GUARD_MUSIC_PLAY, nullptr)) {
        return "固件升级中，无法播放";
    }
    struct MusicLease {
        ~MusicLease() { op_guard_release(OP_GUARD_MUSIC_PLAY); }
    } lease;

    std::unique_ptr<FILE, decltype(&close_song)> file(open_song(path), &close_song);
    if (!file) {
        return "无法打开音乐文件";
    }
    if (path.size() >= 4 && strcasecmp(path.c_str() + path.size() - 4, ".wav") == 0) {
        return play_wav(file.get(), request);
    }
    if (!skip_id3(file.get())) {
        return "MP3 文件标签无效";
    }
    const long data_start = std::ftell(file.get());
    if (data_start < 0) {
        return "读取音乐失败";
    }
    Mp3Timeline timeline;
    const unsigned estimated_seconds = Mp3Timeline::estimate_seconds(file.get(), data_start);
    if (std::ferror(file.get())) {
        ESP_LOGE(TAG, "MP3 header read failed: errno %d", errno);
        return "读取音乐失败";
    }
    {
        std::lock_guard guard(state_lock);
        if (request != generation) {
            return nullptr;
        }
        current.total_seconds = estimated_seconds;
    }
    static const auto registered = esp_mp3_dec_register();
    esp_audio_simple_dec_cfg_t config{.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3};
    if (registered != ESP_AUDIO_ERR_OK) {
        return "无法启动 MP3 解码器";
    }
    Mp3Timeline::Position position{.offset = data_start};
    bool indexed = false;
    for (;;) {
        if (std::fseek(file.get(), position.offset, SEEK_SET) != 0) {
            return "无法定位播放位置";
        }
        esp_audio_simple_dec_handle_t decoder;
        if (esp_audio_simple_dec_open(&config, &decoder) != ESP_AUDIO_ERR_OK) {
            return "无法启动 MP3 解码器";
        }
        unsigned played_seconds = 0;
        const char *error = decode(file.get(), decoder, request, position, played_seconds);
        esp_audio_simple_dec_close(decoder);
        std::unique_lock guard(state_lock);
        if (request != generation) {
            return nullptr;
        }
        if (!requested_seek) {
            current.state = error ? State::Error : State::Finished;
            current.error = error;
            if (!error && played_seconds) {
                current.seconds = played_seconds;
                current.total_seconds = played_seconds;
            }
            return error;
        }
        if (!indexed) {
            guard.unlock();
            timeline.scan(file.get(), data_start, [request] {
                vTaskDelay(1);
                std::lock_guard check(state_lock);
                return request != generation;
            });
            guard.lock();
            if (request != generation) {
                return nullptr;
            }
            if (std::ferror(file.get()) || !timeline.seconds()) {
                return "无法定位播放位置";
            }
            current.total_seconds = timeline.seconds();
            indexed = true;
        }
        position = timeline.seek(*requested_seek);
        requested_seek.reset();
    }
}

void playback_task(void *)
{
    for (;;) {
        std::string path;
        unsigned request;
        {
            std::lock_guard guard(state_lock);
            path.swap(requested_path);
            request = generation;
        }
        if (path.empty()) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        const char *error = audio_session_available() ? "音频设备正忙" : "扬声器启动失败";
        if (audio_session_take(pdMS_TO_TICKS(500))) {
            error = play_song(path, request);
            audio_session_release();
        }
        std::lock_guard guard(state_lock);
        if (request == generation) {
            if (error) {
                ESP_LOGW(TAG, "Playback failed: %s", error);
            }
            current.state = error ? State::Error : State::Finished;
            current.error = error;
            requested_seek.reset();
        }
    }
}

} // namespace

bool play(const std::string &path)
{
    std::lock_guard guard(state_lock);
    if (!worker && xTaskCreate(playback_task, "mp3_player", 8 * 1024, nullptr, 5, &worker) != pdPASS) {
        ESP_LOGE(TAG, "Unable to start playback task");
        current = {.state = State::Error, .error = "无法启动播放任务"};
        return false;
    }
    requested_path = path;
    requested_seek.reset();
    ++generation;
    current = {.state = State::Loading};
    xTaskNotifyGive(worker);
    return true;
}

void seek(unsigned seconds)
{
    std::lock_guard guard(state_lock);
    if (!current.total_seconds || (current.state != State::Playing && current.state != State::Paused)) {
        return;
    }
    current.seconds = std::min(seconds, current.total_seconds);
    requested_seek = current.seconds;
    xTaskNotifyGive(worker);
}

void toggle_pause()
{
    std::lock_guard guard(state_lock);
    if (current.state == State::Playing || current.state == State::Paused) {
        current.state = current.state == State::Paused ? State::Playing : State::Paused;
        xTaskNotifyGive(worker);
    }
}

void stop()
{
    std::lock_guard guard(state_lock);
    ++generation;
    requested_path.clear();
    requested_seek.reset();
    current = {};
    if (worker) {
        xTaskNotifyGive(worker);
    }
}

void set_volume(int value)
{
    std::lock_guard guard(state_lock);
    volume = std::clamp(value, 0, 100);
}

Status status()
{
    std::lock_guard guard(state_lock);
    return current;
}

bool uses_path(const std::string &path)
{
    std::lock_guard guard(state_lock);
    return !open_path.empty() && same_or_child(open_path, path);
}

} // namespace music_playback
