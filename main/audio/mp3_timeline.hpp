#pragma once

#include <cstdio>
#include <cstdint>
#include <functional>
#include <vector>

class Mp3Timeline {
public:
    struct Position {
        long offset = 0;
        uint64_t start_sample = 0;
        uint64_t target_sample = 0;
    };

    static unsigned estimate_seconds(FILE *file, long data_offset);
    void scan(FILE *file, long data_offset, const std::function<bool()> &canceled);
    unsigned seconds() const;
    Position seek(unsigned seconds) const;

private:
    unsigned _rate = 0;
    unsigned _samples_per_frame = 0;
    uint32_t _frames = 0;
    uint32_t _stride = 64;
    std::vector<long> _checkpoints;
};
