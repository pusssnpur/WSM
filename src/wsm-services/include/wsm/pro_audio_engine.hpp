#pragma once
// WSM Pro Audio Host Engine — Windows WASAPI IAudioClient3 ("Pro Audio" AVRT thread)
//
// Consumes lock-free PCM directly from the 2 MiB shared-memory ring (ProAudioShmHeader) mapped
// into the macOS guest (via ivshmem-plain or wsm-vmm WHvMapGpaRange) with zero VM exits on the
// audio hot path. Uses IAudioClient3::InitializeSharedAudioStream for 64–256 frame low-latency
// periods at 48 kHz / 96 kHz, elevated to MMCSS "Pro Audio" critical real-time priority.

#include "wsm/audio_dsp.hpp"
#include "wsm/pro_audio_shm.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace wsm::services {

struct ProAudioConfig {
    std::string shm_file_path;          // Shared 2 MiB backing file mapped by host & VMM
    uint32_t sample_rate = 48000;       // 48000 or 96000 Hz
    uint32_t channels = 2;              // 2..8 interleaved float32
    uint32_t period_frames = 128;       // Target DAW quantum: 64, 128, or 256 frames
    uint32_t idle_suspend_ms = 500;     // Auto-suspend WASAPI when guest I/O is inactive
    bool enable_avrt_pro_audio = true;  // Boost thread via AvSetMmThreadCharacteristicsW(L"Pro Audio")
};

struct ProAudioTelemetry {
    bool running = false;
    bool stream_active = false;
    bool using_audioclient3 = false;
    bool avrt_boosted = false;
    uint32_t sample_rate = 0;
    uint32_t channels = 0;
    uint32_t requested_period_frames = 0;
    uint32_t actual_period_frames = 0;
    uint32_t min_period_frames = 0;
    uint32_t max_period_frames = 0;
    uint64_t frames_rendered = 0;
    uint64_t underruns = 0;
    uint64_t device_recoveries = 0;
    uint64_t idle_suspends = 0;
    std::string device_name;
    std::string shm_file_path;
};

class ProAudioEngine {
public:
    ProAudioEngine();
    ~ProAudioEngine();

    ProAudioEngine(const ProAudioEngine&) = delete;
    ProAudioEngine& operator=(const ProAudioEngine&) = delete;

    // Creates/maps the 2 MiB shared-memory ring and starts the event-driven AVRT audio engine.
    bool start(const ProAudioConfig& cfg, std::string& err);
    void stop();

    // Immediately suspends WASAPI playback (e.g. when macOS pauses/sleeps) while keeping SHM mapped.
    void suspend();

    void set_muted(bool muted);
    bool is_muted() const noexcept;
    void set_volume(float volume);
    float volume() const noexcept;

    bool is_running() const noexcept;
    ProAudioTelemetry telemetry() const;
    std::string shm_file_path() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::services
