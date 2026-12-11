// Benchmark comparing WSM Pro Audio zero-VM-exit lock-free shared-memory ring handoff
// against legacy emulated audio (mutex + resampling 48 kHz f32 -> 44.1 kHz s16 -> 48 kHz f32).
#include "wsm/audio_dsp.hpp"
#include "wsm/pro_audio_shm.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

// Models the legacy QEMU mixeng double-conversion cost (48 kHz f32 -> 44.1 kHz s16 -> 48 kHz f32)
// under a BQL-style mutex.
void legacy_emulated_mixeng_cycle(std::mutex& bql,
                                  const float* src_48k_f32,
                                  uint32_t frames,
                                  std::vector<int16_t>& tmp_44k_s16,
                                  std::vector<float>& out_48k_f32) {
    std::lock_guard<std::mutex> lk(bql);
    const uint32_t frames_44k = static_cast<uint32_t>((static_cast<uint64_t>(frames) * 44100u) / 48000u);
    tmp_44k_s16.resize(static_cast<size_t>(frames_44k) * 2u);
    out_48k_f32.resize(static_cast<size_t>(frames) * 2u);

    // Downsample 48k f32 -> 44.1k s16 (linear interpolation)
    for (uint32_t i = 0; i < frames_44k; ++i) {
        const float pos = static_cast<float>(i) * (48000.0f / 44100.0f);
        const uint32_t i0 = std::min(static_cast<uint32_t>(pos), frames - 1u);
        const uint32_t i1 = std::min(i0 + 1u, frames - 1u);
        const float frac = pos - static_cast<float>(i0);
        for (uint32_t c = 0; c < 2; ++c) {
            const float s = src_48k_f32[i0 * 2 + c] * (1.0f - frac) + src_48k_f32[i1 * 2 + c] * frac;
            tmp_44k_s16[i * 2 + c] = static_cast<int16_t>(std::lrintf(wsm::services::clamp_unit(s) * 32767.0f));
        }
    }
    // Upsample 44.1k s16 -> 48k f32 (Windows audiodg mixer)
    for (uint32_t i = 0; i < frames; ++i) {
        const float pos = static_cast<float>(i) * (44100.0f / 48000.0f);
        const uint32_t i0 = std::min(static_cast<uint32_t>(pos), frames_44k - 1u);
        const uint32_t i1 = std::min(i0 + 1u, frames_44k - 1u);
        const float frac = pos - static_cast<float>(i0);
        for (uint32_t c = 0; c < 2; ++c) {
            const float a = static_cast<float>(tmp_44k_s16[i0 * 2 + c]) / 32767.0f;
            const float b = static_cast<float>(tmp_44k_s16[i1 * 2 + c]) / 32767.0f;
            out_48k_f32[i * 2 + c] = a * (1.0f - frac) + b * frac;
        }
    }
}

void bench_config(uint32_t sample_rate, uint32_t period_frames) {
    constexpr int kIters = 10000;
    struct alignas(64) CacheBlock { uint8_t bytes[64]; };
    std::vector<CacheBlock> mem(wsm::proto::kProAudioShmSize / 64, CacheBlock{});
    wsm::proto::ProAudioRingView ring(mem.data());
    ring.init_host(sample_rate, 2, period_frames);

    std::vector<float> src(static_cast<size_t>(period_frames) * 2u, 0.25f);
    std::vector<float> dst(static_cast<size_t>(period_frames) * 2u, 0.0f);

    std::vector<uint64_t> shm_ns;
    shm_ns.reserve(kIters);
    for (int i = 0; i < kIters; ++i) {
        const auto t0 = Clock::now();
        ring.guest_write_playback(src.data(), period_frames);
        ring.host_read_playback(dst.data(), period_frames);
        const auto t1 = Clock::now();
        shm_ns.push_back(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    }
    std::sort(shm_ns.begin(), shm_ns.end());

    std::mutex bql;
    std::vector<int16_t> tmp_s16;
    std::vector<float> out_f32;
    std::vector<uint64_t> legacy_ns;
    legacy_ns.reserve(kIters);
    for (int i = 0; i < kIters; ++i) {
        const auto t0 = Clock::now();
        legacy_emulated_mixeng_cycle(bql, src.data(), period_frames, tmp_s16, out_f32);
        const auto t1 = Clock::now();
        legacy_ns.push_back(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    }
    std::sort(legacy_ns.begin(), legacy_ns.end());

    const double quantum_ms = static_cast<double>(period_frames) * 1000.0 / static_cast<double>(sample_rate);
    const double shm_p50 = static_cast<double>(shm_ns[kIters / 2]);
    const double shm_p99 = static_cast<double>(shm_ns[(kIters * 99) / 100]);
    const double leg_p50 = static_cast<double>(legacy_ns[kIters / 2]);
    const double leg_p99 = static_cast<double>(legacy_ns[(kIters * 99) / 100]);
    const double speedup = (shm_p50 > 0.0) ? (leg_p50 / shm_p50) : 0.0;

    std::cout << std::fixed << std::setprecision(2)
              << "[bench] " << sample_rate << " Hz / " << std::setw(3) << period_frames
              << "f (quantum " << quantum_ms << " ms): "
              << "SHM p50=" << static_cast<uint64_t>(shm_p50) << " ns (p99=" << static_cast<uint64_t>(shm_p99) << " ns, 0 VM exits) | "
              << "Legacy mixeng p50=" << static_cast<uint64_t>(leg_p50) << " ns (p99=" << static_cast<uint64_t>(leg_p99) << " ns) | "
              << speedup << "x faster CPU path\n";
}

} // namespace

int main() {
    std::cout << "=== WSM Pro Audio (Zero-VM-Exit SHM) vs Legacy Mixeng Benchmark ===\n";
    bench_config(48000, 64);
    bench_config(48000, 128);
    bench_config(48000, 256);
    bench_config(96000, 64);
    bench_config(96000, 128);
    bench_config(96000, 256);
    return 0;
}
