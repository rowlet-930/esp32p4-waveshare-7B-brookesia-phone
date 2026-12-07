#include "wav_pcm.hpp"

#include <climits>
#include <cstring>

namespace {

uint32_t little_endian(const uint8_t *bytes, unsigned width)
{
    uint32_t result = 0;
    for (unsigned i = 0; i < width; ++i) {
        result |= static_cast<uint32_t>(bytes[i]) << (i * 8);
    }
    return result;
}

void put_le(uint8_t *bytes, uint32_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i) {
        bytes[i] = value >> (i * 8);
    }
}

} // namespace

bool wav_read_header(FILE *file, WavPcm &format)
{
    if (std::fseek(file, 0, SEEK_END) != 0) {
        return false;
    }
    const long end = std::ftell(file);
    uint8_t riff[12];
    if (end < 44 || std::fseek(file, 0, SEEK_SET) != 0 ||
            std::fread(riff, 1, sizeof(riff), file) != sizeof(riff) ||
            std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) {
        return false;
    }
    const uint64_t riff_end = 8 + static_cast<uint64_t>(little_endian(riff + 4, 4));
    if (riff_end > static_cast<uint64_t>(end) || riff_end < 44) {
        return false;
    }
    const long limit = static_cast<long>(riff_end);
    bool valid_format = false;
    for (long offset = 12; limit - offset >= 8;) {
        uint8_t chunk[8];
        if (std::fseek(file, offset, SEEK_SET) != 0 || std::fread(chunk, 1, sizeof(chunk), file) != sizeof(chunk)) {
            return false;
        }
        const uint32_t size = little_endian(chunk + 4, 4);
        const long payload = offset + 8;
        const uint64_t next = static_cast<uint64_t>(payload) + size + (size & 1);
        if (next > static_cast<uint64_t>(limit)) {
            return false;
        }
        if (std::memcmp(chunk, "fmt ", 4) == 0) {
            uint8_t pcm[16];
            if (size < sizeof(pcm) || std::fread(pcm, 1, sizeof(pcm), file) != sizeof(pcm)) {
                return false;
            }
            format.channels = little_endian(pcm + 2, 2);
            format.sample_rate = little_endian(pcm + 4, 4);
            valid_format = little_endian(pcm, 2) == 1 && little_endian(pcm + 14, 2) == 16 &&
                           format.channels >= 1 && format.channels <= 2 &&
                           little_endian(pcm + 12, 2) == sizeof(int16_t) * format.channels &&
                           (format.sample_rate == 8000 || format.sample_rate == 11025 || format.sample_rate == 12000 ||
                            format.sample_rate == 16000 || format.sample_rate == 22050 || format.sample_rate == 24000 ||
                            format.sample_rate == 32000 || format.sample_rate == 44100 || format.sample_rate == 48000);
        } else if (std::memcmp(chunk, "data", 4) == 0 && valid_format) {
            format.data_offset = payload;
            format.data_bytes = size;
            return size > 0 && size % (format.channels * sizeof(int16_t)) == 0;
        }
        offset = static_cast<long>(next);
    }
    return false;
}

bool wav_write_header(FILE *file, const WavPcm &format)
{
    uint8_t header[44] = {};
    std::memcpy(header, "RIFF", 4);
    put_le(header + 4, 36 + format.data_bytes, 4);
    std::memcpy(header + 8, "WAVEfmt ", 8);
    put_le(header + 16, 16, 4);
    put_le(header + 20, 1, 2);
    put_le(header + 22, format.channels, 2);
    put_le(header + 24, format.sample_rate, 4);
    const uint16_t alignment = format.channels * sizeof(int16_t);
    put_le(header + 28, format.sample_rate * alignment, 4);
    put_le(header + 32, alignment, 2);
    put_le(header + 34, 16, 2);
    std::memcpy(header + 36, "data", 4);
    put_le(header + 40, format.data_bytes, 4);
    return std::fseek(file, 0, SEEK_SET) == 0 && std::fwrite(header, 1, sizeof(header), file) == sizeof(header);
}
