#include "avi_mjpeg.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <numeric>
#include <unistd.h>

namespace {
constexpr uint32_t HEADER_BYTES = 224;
constexpr uint32_t MOVI_TYPE_OFFSET = 220;
constexpr uint32_t MAX_FILE_BYTES = 1024 * 1024 * 1024;
constexpr uint32_t MAX_FRAMES = 100000;

void number(uint8_t *output, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) output[i] = value >> (8 * i);
}

void fourcc(uint8_t *output, const char *value)
{
    std::memcpy(output, value, 4);
}

bool write_all(int file, const void *buffer, size_t length)
{
    const auto *data = static_cast<const uint8_t *>(buffer);
    while (length) {
        const ssize_t count = write(file, data, std::min<size_t>(length, 4096));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            if (!count) errno = ENOSPC;
            return false;
        }
        data += count;
        length -= count;
    }
    return true;
}
} // namespace

bool AviMjpeg::header(uint64_t duration_us, bool indexed, uint32_t file_end)
{
    std::array<uint8_t, HEADER_BYTES> data{};
    auto *h = data.data();
    const uint32_t period = _frames ? std::max<uint64_t>(1, duration_us / _frames) : 1000000 / _fps;
    uint64_t scale = _frames ? std::max<uint64_t>(1, (duration_us + 999) / 1000) : 1;
    uint64_t rate = _frames ? static_cast<uint64_t>(_frames) * 1000 : _fps;
    const uint64_t divisor = std::gcd(scale, rate);
    scale /= divisor;
    rate /= divisor;
    while (scale > UINT32_MAX || rate > UINT32_MAX) {
        scale = std::max<uint64_t>(1, (scale + 1) / 2);
        rate = std::max<uint64_t>(1, (rate + 1) / 2);
    }
    fourcc(h, "RIFF"); number(h + 4, file_end - 8); fourcc(h + 8, "AVI ");
    fourcc(h + 12, "LIST"); number(h + 16, 192); fourcc(h + 20, "hdrl");
    fourcc(h + 24, "avih"); number(h + 28, 56);
    number(h + 32, period); number(h + 36, _max_frame * _fps);
    number(h + 44, indexed ? 0x10 : 0); number(h + 48, _frames);
    number(h + 56, 1); number(h + 60, _max_frame);
    number(h + 64, _width); number(h + 68, _height);
    fourcc(h + 88, "LIST"); number(h + 92, 116); fourcc(h + 96, "strl");
    fourcc(h + 100, "strh"); number(h + 104, 56);
    fourcc(h + 108, "vids"); fourcc(h + 112, "MJPG");
    number(h + 128, scale); number(h + 132, rate); number(h + 140, _frames);
    number(h + 144, _max_frame); number(h + 148, UINT32_MAX);
    h[160] = _width; h[161] = _width >> 8;
    h[162] = _height; h[163] = _height >> 8;
    fourcc(h + 164, "strf"); number(h + 168, 40);
    number(h + 172, 40); number(h + 176, _width); number(h + 180, _height);
    h[184] = 1; h[186] = 24; fourcc(h + 188, "MJPG");
    number(h + 192, _width * _height * 3);
    fourcc(h + 212, "LIST"); number(h + 216, _good_end - 216 - 4);
    fourcc(h + 220, "movi");
    return lseek(_file, 0, SEEK_SET) == 0 && write_all(_file, h, data.size());
}

bool AviMjpeg::begin(int file, int index, unsigned width, unsigned height, unsigned fps)
{
    _file = file;
    _index = index;
    _width = width;
    _height = height;
    _fps = fps;
    _frames = _max_frame = 0;
    _good_end = HEADER_BYTES;
    _error = 0;
    if (!width || !height || !fps || !header(0, false, HEADER_BYTES)) {
        _error = errno ? errno : EINVAL;
        return false;
    }
    return true;
}

bool AviMjpeg::append(const uint8_t *jpeg, size_t length)
{
    const uint64_t next = static_cast<uint64_t>(_good_end) + 8 + length + (length & 1);
    if (length < 4 || length > UINT32_MAX || _frames >= MAX_FRAMES ||
            next + 8 + static_cast<uint64_t>(_frames + 1) * 16 > MAX_FILE_BYTES) {
        _error = length < 4 ? EINVAL : EFBIG;
        return false;
    }
    uint8_t chunk[8];
    fourcc(chunk, "00dc");
    number(chunk + 4, length);
    const uint8_t zero = 0;
    uint8_t index[16];
    fourcc(index, "00dc");
    number(index + 4, 0x10); // Every JPEG is a key frame.
    number(index + 8, _good_end - MOVI_TYPE_OFFSET);
    number(index + 12, length);
    if (!write_all(_file, chunk, sizeof(chunk)) || !write_all(_file, jpeg, length) ||
            ((length & 1) && !write_all(_file, &zero, 1)) || !write_all(_index, index, sizeof(index))) {
        _error = errno ? errno : EIO;
        return false;
    }
    _good_end = next;
    _max_frame = std::max<uint32_t>(_max_frame, length);
    ++_frames;
    return true;
}

bool AviMjpeg::finish(uint64_t duration_us, bool &indexed)
{
    indexed = false;
    if (!_frames || ftruncate(_file, _good_end) != 0 || lseek(_file, _good_end, SEEK_SET) < 0) return false;
    uint8_t chunk[8];
    fourcc(chunk, "idx1");
    number(chunk + 4, _frames * 16);
    bool copied = lseek(_index, 0, SEEK_SET) == 0 && write_all(_file, chunk, sizeof(chunk));
    std::array<uint8_t, 512> buffer;
    size_t left = static_cast<size_t>(_frames) * 16;
    while (copied && left) {
        const size_t wanted = std::min(left, buffer.size());
        const ssize_t count = read(_index, buffer.data(), wanted);
        copied = count == static_cast<ssize_t>(wanted) && write_all(_file, buffer.data(), wanted);
        left -= copied ? wanted : 0;
    }
    indexed = copied && !left;
    // An AVI index is optional. If a full card cannot fit it, preserve a valid
    // sequential AVI containing only complete frames and a corrected header.
    if (!indexed && ftruncate(_file, _good_end) != 0) return false;
    const uint32_t end = indexed ? _good_end + 8 + _frames * 16 : _good_end;
    return header(duration_us, indexed, end) && fsync(_file) == 0;
}
