#pragma once

#include <cstdint>
#include <cstdio>

struct WavPcm {
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    long data_offset = 0;
    uint32_t data_bytes = 0;
};

bool wav_read_header(FILE *file, WavPcm &format);
bool wav_write_header(FILE *file, const WavPcm &format);
