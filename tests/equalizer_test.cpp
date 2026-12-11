#include "../RyazhTune/source/impl/equalizer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr float kPi = 3.14159265358979323846f;

std::vector<std::int16_t> MakeSine(float frequency_hz, float amplitude,
                                   std::size_t frames) {
    std::vector<std::int16_t> samples(frames * 2);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const float phase = 2.0f * kPi * frequency_hz
                          * static_cast<float>(frame)
                          / static_cast<float>(tune::impl::FiveBandEqualizer::SampleRate);
        const auto value = static_cast<std::int16_t>(
            std::lround(std::sin(phase) * amplitude * 32767.0f));
        samples[frame * 2] = value;
        samples[frame * 2 + 1] = value;
    }
    return samples;
}

double Rms(const std::vector<std::int16_t>& samples, std::size_t first_frame) {
    double sum = 0.0;
    std::size_t count = 0;
    for (std::size_t frame = first_frame; frame < samples.size() / 2; ++frame) {
        const double sample = static_cast<double>(samples[frame * 2]) / 32768.0;
        sum += sample * sample;
        ++count;
    }
    return std::sqrt(sum / static_cast<double>(count));
}

double FilteredRms(float frequency_hz) {
    constexpr std::size_t frames = tune::impl::FiveBandEqualizer::SampleRate;
    auto samples = MakeSine(frequency_hz, 0.2f, frames);

    tune::impl::FiveBandEqualizer equalizer;
    tune::impl::EqualizerSettings settings{};
    settings.enabled = true;
    settings.gains_db[0] = 6;
    equalizer.SetSettings(settings);
    equalizer.Process(samples.data(), frames);
    return Rms(samples, frames / 2);
}

} // namespace

int main() {
    constexpr std::size_t frames = 4'096;

    auto bypass_input = MakeSine(1'000.0f, 0.7f, frames);
    auto bypass_output = bypass_input;
    tune::impl::FiveBandEqualizer bypass;
    bypass.Process(bypass_output.data(), frames);
    if (bypass_output != bypass_input) {
        std::fputs("disabled bypass changed PCM\n", stderr);
        return 1;
    }

    tune::impl::FiveBandEqualizer clamped;
    tune::impl::EqualizerSettings invalid{};
    invalid.enabled = true;
    invalid.gains_db = {127, -128, 30, -30, 100};
    clamped.SetSettings(invalid);
    const auto sanitized = clamped.GetSettings();
    for (const auto gain : sanitized.gains_db) {
        if (gain < tune::impl::EqualizerSettings::MinGainDb
            || gain > tune::impl::EqualizerSettings::MaxGainDb) {
            std::fputs("gain clamp failed\n", stderr);
            return 2;
        }
    }

    const double bass_rms = FilteredRms(30.0f);
    const double cutoff_rms = FilteredRms(100.0f);
    const double mid_rms = FilteredRms(1'000.0f);
    // A +6 dB shelving filter gives half its boost in dB at the cutoff.
    if (!(bass_rms > mid_rms * 1.8 && cutoff_rms > mid_rms * 1.35 && cutoff_rms < mid_rms * 1.5)) {
        std::fprintf(stderr, "unexpected bass shelf: bass=%f cutoff=%f mid=%f\n",
                     bass_rms, cutoff_rms, mid_rms);
        return 3;
    }

    auto loud = MakeSine(100.0f, 0.99f, frames);
    tune::impl::FiveBandEqualizer limiter_check;
    tune::impl::EqualizerSettings boosted{};
    boosted.enabled = true;
    boosted.gains_db = {12, 12, 12, 12, 12};
    limiter_check.SetSettings(boosted);
    limiter_check.Process(loud.data(), frames);
    const auto peak = *std::max_element(loud.begin(), loud.end());
    const auto trough = *std::min_element(loud.begin(), loud.end());
    if (peak > 32767 || trough < -32768) {
        std::fputs("s16 range check failed\n", stderr);
        return 4;
    }

    tune::impl::FiveBandEqualizer live;
    tune::impl::EqualizerSettings settings{};
    settings.gains_db[2] = -12;
    const auto dry = MakeSine(1'000.0f, 0.25f, frames);
    auto playback = dry;
    live.SetSettings(settings);
    live.Process(playback.data(), frames);
    if (playback != dry) {
        std::fputs("editing disabled gains changed PCM\n", stderr);
        return 5;
    }

    settings.enabled = true;
    live.SetSettings(settings);
    live.Process(playback.data(), frames);
    const double dry_rms = Rms(dry, frames / 2);
    if (Rms(playback, frames / 2) >= dry_rms * 0.30) {
        std::fputs("live enable did not apply the saved mid cut\n", stderr);
        return 6;
    }

    settings.gains_db[2] = -6;
    live.SetSettings(settings);
    playback = dry;
    live.Process(playback.data(), frames);
    const double updated_rms = Rms(playback, frames / 2);
    if (updated_rms <= dry_rms * 0.47 || updated_rms >= dry_rms * 0.54) {
        std::fputs("moving an enabled band did not update the running filter\n", stderr);
        return 7;
    }

    settings.enabled = false;
    live.SetSettings(settings);
    playback = dry;
    constexpr std::size_t firstBuffer = 256;
    live.Process(playback.data(), firstBuffer);
    settings.gains_db[2] = 12;
    live.SetSettings(settings);
    live.Process(playback.data() + firstBuffer * 2, frames - firstBuffer);
    constexpr std::size_t transitionSamples = tune::impl::FiveBandEqualizer::SampleRate / 50 * 2;
    if (!std::equal(playback.begin() + transitionSamples, playback.end(),
                    dry.begin() + transitionSamples)) {
        std::fputs("live disable did not reach bit-exact bypass after the fade\n", stderr);
        return 8;
    }

    constexpr std::array probes{30.0f, 300.0f, 1'000.0f, 3'000.0f, 18'000.0f};
    for (std::size_t band = 0; band < probes.size(); ++band) {
        tune::impl::EqualizerSettings cut{.enabled = true};
        cut.gains_db[band] = -6;
        live.SetSettings(cut);
        auto tone = MakeSine(probes[band], 0.2f, frames);
        const auto unfiltered = Rms(tone, frames / 2);
        live.Process(tone.data(), frames);
        const auto ratio = Rms(tone, frames / 2) / unfiltered;
        if (ratio < 0.43 || ratio > 0.58) {
            std::fprintf(stderr, "band %zu did not apply its live cut: %.3f\n", band + 1, ratio);
            return 9;
        }
    }

    std::printf("Equalizer tests passed (30 Hz %.6f, cutoff %.6f, 1 kHz %.6f, five live bands and bypass)\n",
                bass_rms, cutoff_rms, mid_rms);
    return 0;
}
