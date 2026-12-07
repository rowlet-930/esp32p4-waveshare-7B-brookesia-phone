#include "recording_dsp.hpp"

#include <algorithm>
#include <cmath>

namespace voice_recording {
namespace {

constexpr float PI = 3.14159265358979323846f;
constexpr float FULL_SCALE = 32768.0f;
constexpr float DIGITAL_GAIN = 3.0f;
constexpr float PEAK_LIMIT = 0.94f * FULL_SCALE;
constexpr float MIN_NOISE_GAIN = 0.22f;

} // namespace

RecordingDsp::RecordingDsp(bool denoise) : _denoise(denoise), _gain(DIGITAL_GAIN)
{
    for (size_t i = 0; i < HOP; ++i) {
        const float angle = -2 * PI * i / FFT_SIZE;
        _twiddles[i] = {std::cos(angle), std::sin(angle)};
    }
    // A sine window on both passes sums to unity at 50% overlap.
    for (size_t i = 0; i < FFT_SIZE; ++i) {
        _window[i] = std::sin(PI * (i + 0.5f) / FFT_SIZE);
    }
    for (size_t i = 0; i <= SPECTRUM_BANDS; ++i) {
        _band_edges[i] = HOP * std::exp2((static_cast<float>(i) - SPECTRUM_BANDS) / 4.0f);
    }
}

void RecordingDsp::fft(bool inverse)
{
    for (size_t i = 1, j = 0; i < FFT_SIZE; ++i) {
        size_t bit = HOP;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(_bins[i], _bins[j]);
        }
    }
    for (size_t half = 1; half < FFT_SIZE; half *= 2) {
        const size_t stride = HOP / half;
        for (size_t start = 0; start < FFT_SIZE; start += 2 * half) {
            for (size_t k = 0; k < half; ++k) {
                auto &even = _bins[start + k];
                auto &odd = _bins[start + k + half];
                const auto &twiddle = _twiddles[k * stride];
                const float sine = inverse ? -twiddle[1] : twiddle[1];
                const float real = odd[0] * twiddle[0] - odd[1] * sine;
                const float imag = odd[0] * sine + odd[1] * twiddle[0];
                odd = {even[0] - real, even[1] - imag};
                even = {even[0] + real, even[1] + imag};
            }
        }
    }
}

void RecordingDsp::analyze()
{
    for (size_t k = 0; k <= HOP; ++k) {
        // Recover both real-input spectra from the packed complex FFT.
        auto &bin = _bins[k];
        auto &mirror = _bins[(FFT_SIZE - k) % FFT_SIZE];
        const float lr = (bin[0] + mirror[0]) * 0.5f;
        const float li = (bin[1] - mirror[1]) * 0.5f;
        const float rr = (bin[1] + mirror[1]) * 0.5f;
        const float ri = (mirror[0] - bin[0]) * 0.5f;
        auto &stats = _stats[k];
        constexpr float SMOOTH = 0.17f;
        stats.left_power += SMOOTH * (lr * lr + li * li - stats.left_power);
        stats.right_power += SMOOTH * (rr * rr + ri * ri - stats.right_power);
        if (!_denoise) {
            continue;
        }
        stats.cross[0] += SMOOTH * (lr * rr + li * ri - stats.cross[0]);
        stats.cross[1] += SMOOTH * (li * rr - lr * ri - stats.cross[1]);
        const float cross_power = stats.cross[0] * stats.cross[0] + stats.cross[1] * stats.cross[1];
        const float coherence = cross_power / (stats.left_power * stats.right_power + 1.0f);
        const float target = std::clamp((coherence - 0.08f) / 0.45f, MIN_NOISE_GAIN, 1.0f);
        stats.gain += (target > stats.gain ? 0.65f : 0.18f) * (target - stats.gain);

        // Use the same gain on both channels to preserve their stereo relationship.
        const float frequency = static_cast<float>(k * SAMPLE_RATE) / FFT_SIZE;
        const float high_pass = std::clamp((frequency - 30.0f) / 70.0f, 0.0f, 1.0f);
        const float gain = stats.gain * high_pass;
        bin = {bin[0] * gain, bin[1] * gain};
        if (k != 0 && k != HOP) {
            mirror = {mirror[0] * gain, mirror[1] * gain};
        }
    }
}

void RecordingDsp::update_spectrum()
{
    // Normalize averaged band power to a full-scale sine (0 dBFS).
    constexpr float NORMALIZE = 8.0f / (FFT_SIZE * FFT_SIZE * FULL_SCALE * FULL_SCALE);
    for (size_t band = 0; band < SPECTRUM_BANDS; ++band) {
        const float lower = _band_edges[band];
        const float upper = _band_edges[band + 1];
        Complex power{};
        for (size_t k = static_cast<size_t>(lower + 0.5f); k <= HOP && k - 0.5f < upper; ++k) {
            const float weight = std::min(upper, k + 0.5f) - std::max(lower, k - 0.5f);
            power[0] += weight * _stats[k].left_power;
            power[1] += weight * _stats[k].right_power;
        }
        for (size_t ch = 0; ch < CHANNELS; ++ch) {
            const float db = 10.0f * std::log10(std::max(power[ch] * NORMALIZE, 1e-9f));
            _spectrum[ch][band] = std::clamp(std::lround(db) + SPECTRUM_RANGE_DB, 0L,
                                            static_cast<long>(SPECTRUM_RANGE_DB));
        }
    }
}

void RecordingDsp::process(const Samples &input, Samples &output)
{
    for (size_t i = 0; i < HOP; ++i) {
        _bins[i] = {_previous[i * 2] * _window[i], _previous[i * 2 + 1] * _window[i]};
        _bins[i + HOP] = {input[i * 2] * _window[i + HOP], input[i * 2 + 1] * _window[i + HOP]};
    }
    fft(false);
    analyze();
    if ((_hops++ % 4) == 1) {
        update_spectrum();
    }
    if (_denoise) {
        fft(true);
    }

    float peak = 0;
    for (size_t i = 0; i < HOP; ++i) {
        for (size_t ch = 0; ch < CHANNELS; ++ch) {
            const float sample = _denoise ?
                _bins[i][ch] * (_window[i] / FFT_SIZE) + _overlap[i][ch] : _previous[i * 2 + ch];
            if (_denoise) {
                _overlap[i][ch] = _bins[i + HOP][ch] * (_window[i + HOP] / FFT_SIZE);
            }
            _bins[i][ch] = sample;
            peak = std::max(peak, std::abs(sample));
        }
    }

    // Apply fast attack and gradual recovery with the same limiter on both channels.
    const float target = std::min(DIGITAL_GAIN, PEAK_LIMIT / std::max(peak, 1.0f));
    _gain = std::min(_gain, target);
    for (size_t i = 0; i < HOP; ++i) {
        _gain += 0.0003f * (target - _gain);
        for (size_t ch = 0; ch < CHANNELS; ++ch) {
            output[i * 2 + ch] = static_cast<int16_t>(std::lround(_bins[i][ch] * _gain));
        }
    }
    _previous = input;
}

} // namespace voice_recording
