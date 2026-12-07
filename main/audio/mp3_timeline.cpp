#include "mp3_timeline.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sys/stat.h>
#include "esp_heap_caps.h"

namespace {

struct Header {
    unsigned bytes = 0;
    unsigned sample_rate = 0;
    unsigned samples = 0;
    unsigned kbps = 0;
};

Header parse_header(const uint8_t *data)
{
    const unsigned version = (data[1] >> 3) & 3;
    const unsigned layer = (data[1] >> 1) & 3;
    const unsigned bit_rate_index = data[2] >> 4;
    const unsigned sample_rate_index = (data[2] >> 2) & 3;
    if (data[0] != 0xff || (data[1] & 0xe0) != 0xe0 || version == 1 || layer != 1 ||
            bit_rate_index == 0 || bit_rate_index == 15 || sample_rate_index == 3) {
        return {};
    }
    static constexpr unsigned rates[] = {44100, 48000, 32000};
    static constexpr unsigned bitrate_v1[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static constexpr unsigned bitrate_v2[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    const unsigned sample_rate = rates[sample_rate_index] / (version == 3 ? 1 : version == 2 ? 2 : 4);
    const unsigned kbps = (version == 3 ? bitrate_v1 : bitrate_v2)[bit_rate_index];
    const unsigned padding = (data[2] >> 1) & 1;
    return {(version == 3 ? 144000u : 72000u) * kbps / sample_rate + padding,
            sample_rate, version == 3 ? 1152u : 576u, kbps};
}

uint32_t read_be32(const uint8_t *data)
{
    return (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) | (uint32_t(data[2]) << 8) | data[3];
}

struct Reader {
    static constexpr size_t SIZE = 16384;
    FILE *file;
    long offset = -1;
    size_t length = 0;
    std::unique_ptr<uint8_t, decltype(&std::free)> buffer{
        static_cast<uint8_t *>(heap_caps_malloc(SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), &std::free};

    Header at(long position)
    {
        if (offset < 0 || position < offset || static_cast<size_t>(position - offset) + 4 > length) {
            if (std::fseek(file, position, SEEK_SET) != 0) {
                return {};
            }
            offset = position;
            length = std::fread(buffer.get(), 1, SIZE, file);
            if (length < 4) {
                return {};
            }
        }
        return parse_header(buffer.get() + (position - offset));
    }
};

} // namespace

unsigned Mp3Timeline::estimate_seconds(FILE *file, long data_offset)
{
    uint8_t data[54];
    if (std::fseek(file, data_offset, SEEK_SET) != 0) {
        return 0;
    }
    const size_t length = std::fread(data, 1, sizeof(data), file);
    if (length < 4) {
        return 0;
    }
    const Header header = parse_header(data);
    if (!header.bytes) {
        return 0;
    }

    const bool mono = (data[3] >> 6) == 3;
    const size_t xing_offset = header.samples == 1152 ? (mono ? 21 : 36) : (mono ? 13 : 21);
    const size_t limit = std::min<size_t>(length, header.bytes);
    if (limit >= xing_offset + 12) {
        const auto *tag = data + xing_offset;
        if ((std::memcmp(tag, "Xing", 4) == 0 || std::memcmp(tag, "Info", 4) == 0) && (read_be32(tag + 4) & 1)) {
            const uint32_t frames = read_be32(tag + 8);
            if (frames) {
                return (uint64_t(frames) * header.samples + header.sample_rate - 1) / header.sample_rate;
            }
        }
    }
    if (limit >= 54 && std::memcmp(data + 36, "VBRI", 4) == 0) {
        const uint32_t frames = read_be32(data + 50);
        if (frames) {
            return (uint64_t(frames) * header.samples + header.sample_rate - 1) / header.sample_rate;
        }
    }

    struct stat info{};
    if (fstat(fileno(file), &info) != 0 || info.st_size <= data_offset) {
        return 0;
    }
    const unsigned bits_per_second = header.kbps * 1000;
    return (uint64_t(info.st_size - data_offset) * 8 + bits_per_second - 1) / bits_per_second;
}

void Mp3Timeline::scan(FILE *file, long data_offset, const std::function<bool()> &canceled)
{
    constexpr size_t MAX_CHECKPOINTS = 2048;
    _frames = 0;
    _checkpoints.clear();
    _stride = 64;
    if (std::fseek(file, 0, SEEK_END) != 0) {
        return;
    }
    const long end = std::ftell(file);
    if (end - data_offset < 4) {
        return;
    }
    Reader reader{.file = file};
    if (!reader.buffer) {
        return;
    }
    long offset = data_offset;
    const long search_end = data_offset + std::min(8192L, end - 4 - data_offset);
    Header first;
    for (; offset <= search_end; ++offset) {
        const Header header = reader.at(offset);
        if (!header.bytes || header.bytes > static_cast<unsigned long>(end - offset)) {
            continue;
        }
        if (offset + header.bytes == end ||
                (end - offset - header.bytes >= 4 && reader.at(offset + header.bytes).sample_rate == header.sample_rate)) {
            first = header;
            break;
        }
    }
    if (!first.bytes) {
        return;
    }
    _rate = first.sample_rate;
    _samples_per_frame = first.samples;
    for (Header header = first; end - offset >= 4; header = reader.at(offset)) {
        if (header.sample_rate != _rate || header.samples != _samples_per_frame ||
                header.bytes > static_cast<unsigned long>(end - offset)) {
            break;
        }
        if (_frames % _stride == 0) {
            if (canceled()) {
                _frames = 0;
                _checkpoints.clear();
                return;
            }
            if (_checkpoints.size() == MAX_CHECKPOINTS) {
                for (size_t i = 0; i < MAX_CHECKPOINTS / 2; ++i) {
                    _checkpoints[i] = _checkpoints[i * 2];
                }
                _checkpoints.resize(MAX_CHECKPOINTS / 2);
                _stride *= 2;
            }
            if (_frames % _stride == 0) {
                _checkpoints.push_back(offset);
            }
        }
        ++_frames;
        offset += header.bytes;
    }
}

unsigned Mp3Timeline::seconds() const
{
    return _frames ? (static_cast<uint64_t>(_frames) * _samples_per_frame + _rate - 1) / _rate : 0;
}

Mp3Timeline::Position Mp3Timeline::seek(unsigned seconds) const
{
    if (!_frames) {
        return {};
    }
    const uint64_t sample = std::min(static_cast<uint64_t>(seconds) * _rate,
                                    static_cast<uint64_t>(_frames - 1) * _samples_per_frame);
    const uint32_t frame = sample / _samples_per_frame;
    // Start before the target to refill MP3's inter-frame bit reservoir.
    constexpr uint32_t PREFILL_FRAMES = 16;
    const size_t checkpoint = (frame > PREFILL_FRAMES ? frame - PREFILL_FRAMES : 0) / _stride;
    return {_checkpoints[checkpoint], static_cast<uint64_t>(checkpoint) * _stride * _samples_per_frame, sample};
}
