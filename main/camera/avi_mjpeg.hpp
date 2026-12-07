#pragma once

#include <cstddef>
#include <cstdint>

// Single video stream, RIFF AVI 1.0. The caller owns the two file descriptors.
class AviMjpeg {
public:
    bool begin(int file, int index, unsigned width, unsigned height, unsigned fps);
    bool append(const uint8_t *jpeg, size_t length);
    // Use actual elapsed capture time, including frames skipped by a slow card.
    bool finish(uint64_t duration_us, bool &indexed);
    uint32_t frames() const { return _frames; }
    uint64_t bytes() const { return _good_end; }
    int error() const { return _error; }

private:
    bool header(uint64_t duration_us, bool indexed, uint32_t file_end);
    int _file = -1;
    int _index = -1;
    unsigned _width = 0;
    unsigned _height = 0;
    unsigned _fps = 10;
    uint32_t _frames = 0;
    uint32_t _max_frame = 0;
    uint32_t _good_end = 224;
    int _error = 0;
};
