#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace voice_recording {

inline constexpr unsigned SAMPLE_RATE = 16000;
inline constexpr unsigned CHANNELS = 2;
inline constexpr int SPECTRUM_RANGE_DB = 90;
inline constexpr size_t SPECTRUM_OCTAVES = 7;
inline constexpr size_t SPECTRUM_BANDS = SPECTRUM_OCTAVES * 4;
using Spectrum = std::array<std::array<uint8_t, SPECTRUM_BANDS>, CHANNELS>;

class RecordingDsp {
public:
    static constexpr size_t HOP = 256;
    using Samples = std::array<int16_t, HOP * CHANNELS>;

    explicit RecordingDsp(bool denoise);
    // Each call emits the preceding hop. Feed a silent hop to drain the last one.
    void process(const Samples &input, Samples &output);
    const Spectrum &spectrum() const { return _spectrum; }

private:
    static constexpr size_t FFT_SIZE = 2 * HOP;
    using Complex = std::array<float, 2>;

    struct BinStats {
        float left_power = 0;
        float right_power = 0;
        Complex cross{};
        float gain = 1;
    };

    void fft(bool inverse);
    void analyze();
    void update_spectrum();

    const bool _denoise;
    Samples _previous{};
    std::array<Complex, HOP> _overlap{};
    std::array<Complex, FFT_SIZE> _bins{};
    std::array<Complex, HOP> _twiddles;
    std::array<float, FFT_SIZE> _window;
    std::array<BinStats, HOP + 1> _stats{};
    std::array<float, SPECTRUM_BANDS + 1> _band_edges;
    Spectrum _spectrum{};
    unsigned _hops = 0;
    float _gain;
};

} // namespace voice_recording
