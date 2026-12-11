#pragma once
// Portable PCM audio DSP, format conversion, silence detection, and idle-suspend tracking.
// Kept platform-independent so audio hot paths and state transitions run in headless unit tests.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace wsm::services {

// Lightweight snapshot of host Windows audio endpoints without opening an active IAudioClient stream.
struct AudioEndpointInfo {
    bool has_output = false;
    bool has_input = false;
    std::string output_device_name;
    std::string input_device_name;
    uint32_t output_sample_rate = 0;
    uint16_t output_channels = 0;
};

// Runtime telemetry for WasapiAudioBridge.
struct AudioStats {
    uint64_t frames_written = 0;
    uint64_t frames_dropped = 0;
    uint64_t silent_frames_skipped = 0;
    uint64_t device_recoveries = 0;
    uint64_t idle_suspends = 0;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint32_t buffer_frames = 0;
    bool stream_active = false;
    bool muted = false;
    float volume = 1.0f;
};

// Returns true when the interleaved float32 buffer contains only silence (or non-finite values).
// Used to gate silent packets and let WASAPI suspend rather than mix zeroes every 10 ms.
inline bool is_pcm_silent(const float* interleaved,
                          uint32_t frame_count,
                          uint16_t channels,
                          float threshold = 1e-5f) noexcept {
    if (!interleaved || frame_count == 0 || channels == 0) return true;
    const size_t total = static_cast<size_t>(frame_count) * channels;
    for (size_t i = 0; i < total; ++i) {
        const float s = interleaved[i];
        if (std::isfinite(s) && std::fabs(s) > threshold) return false;
    }
    return true;
}

inline float sanitize_sample(float s) noexcept {
    return std::isfinite(s) ? s : 0.0f;
}

inline float clamp_unit(float s) noexcept {
    if (!std::isfinite(s)) return 0.0f;
    if (s > 1.0f) return 1.0f;
    if (s < -1.0f) return -1.0f;
    return s;
}

// Safely remaps channels and applies volume gain from interleaved float32 into interleaved float32.
// Prevents buffer overreads/corruption when guest channel count (e.g. stereo) differs from the host
// WASAPI endpoint mix format (e.g. mono, 5.1, or 7.1).
inline void convert_float_pcm_to_float(const float* src,
                                       uint16_t src_channels,
                                       float* dst,
                                       uint16_t dst_channels,
                                       uint32_t frame_count,
                                       float gain = 1.0f) noexcept {
    if (!dst || frame_count == 0 || dst_channels == 0) return;
    const size_t dst_samples = static_cast<size_t>(frame_count) * dst_channels;
    if (!src || src_channels == 0 || !(gain > 0.0f) || !std::isfinite(gain)) {
        std::memset(dst, 0, dst_samples * sizeof(float));
        return;
    }

    // Zero-overhead fast path when layout matches and unity gain is active.
    if (src_channels == dst_channels && std::fabs(gain - 1.0f) < 1e-6f) {
        std::memcpy(dst, src, dst_samples * sizeof(float));
        return;
    }

    if (src_channels == dst_channels) {
        for (size_t i = 0; i < dst_samples; ++i) {
            dst[i] = sanitize_sample(src[i]) * gain;
        }
        return;
    }

    for (uint32_t f = 0; f < frame_count; ++f) {
        const float* in = src + static_cast<size_t>(f) * src_channels;
        float* out = dst + static_cast<size_t>(f) * dst_channels;

        if (src_channels == 1) {
            const float mono = sanitize_sample(in[0]) * gain;
            out[0] = mono;
            if (dst_channels >= 2) out[1] = mono;
            for (uint16_t c = 2; c < dst_channels; ++c) out[c] = 0.0f;
        } else if (dst_channels == 1) {
            out[0] = 0.5f * (sanitize_sample(in[0]) + sanitize_sample(in[1])) * gain;
        } else {
            const uint16_t copy_n = std::min(src_channels, dst_channels);
            for (uint16_t c = 0; c < copy_n; ++c) {
                out[c] = sanitize_sample(in[c]) * gain;
            }
            for (uint16_t c = copy_n; c < dst_channels; ++c) {
                out[c] = 0.0f;
            }
        }
    }
}

// Safely remaps channels, clamps to [-1, 1], and converts interleaved float32 to signed 16-bit PCM.
inline void convert_float_pcm_to_s16(const float* src,
                                     uint16_t src_channels,
                                     int16_t* dst,
                                     uint16_t dst_channels,
                                     uint32_t frame_count,
                                     float gain = 1.0f) noexcept {
    if (!dst || frame_count == 0 || dst_channels == 0) return;
    const size_t dst_samples = static_cast<size_t>(frame_count) * dst_channels;
    if (!src || src_channels == 0 || !(gain > 0.0f) || !std::isfinite(gain)) {
        std::memset(dst, 0, dst_samples * sizeof(int16_t));
        return;
    }

    auto to_s16 = [](float v) noexcept -> int16_t {
        const float clamped = clamp_unit(v);
        return static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
    };

    for (uint32_t f = 0; f < frame_count; ++f) {
        const float* in = src + static_cast<size_t>(f) * src_channels;
        int16_t* out = dst + static_cast<size_t>(f) * dst_channels;

        if (src_channels == 1) {
            const int16_t mono = to_s16(sanitize_sample(in[0]) * gain);
            out[0] = mono;
            if (dst_channels >= 2) out[1] = mono;
            for (uint16_t c = 2; c < dst_channels; ++c) out[c] = 0;
        } else if (dst_channels == 1) {
            out[0] = to_s16(0.5f * (sanitize_sample(in[0]) + sanitize_sample(in[1])) * gain);
        } else {
            const uint16_t copy_n = std::min(src_channels, dst_channels);
            for (uint16_t c = 0; c < copy_n; ++c) {
                out[c] = to_s16(sanitize_sample(in[c]) * gain);
            }
            for (uint16_t c = copy_n; c < dst_channels; ++c) {
                out[c] = 0;
            }
        }
    }
}

// Tracks lazy stream activation and idle auto-suspension so WASAPI consumes 0% host audio engine
// CPU when no macOS audio is playing.
class AudioIdleTracker {
public:
    enum class Action {
        SkipSilent,     // Stream is inactive and input is silent/muted: do nothing.
        StartStream,    // Non-silent audio arrived while inactive: start IAudioClient and write.
        KeepActive,     // Stream is active: write audio (or brief tail silence before suspend).
        SuspendStream,  // Silence persisted past idle_suspend_ms: stop/reset IAudioClient.
    };

    explicit AudioIdleTracker(uint32_t idle_suspend_ms = 500, bool silence_gating = true) noexcept
        : idle_suspend_ms_(idle_suspend_ms), silence_gating_(silence_gating) {}

    Action on_chunk(bool is_silent, uint64_t now_ms, bool muted) noexcept {
        last_activity_ms_ = now_ms;
        const bool effectively_silent = muted || (silence_gating_ && is_silent);

        if (effectively_silent) {
            if (!active_) {
                return Action::SkipSilent;
            }
            if (muted) {
                // Muting immediately suspends the stream to save host audio overhead.
                active_ = false;
                silent_since_ms_ = 0;
                return Action::SuspendStream;
            }
            if (silent_since_ms_ == 0) {
                silent_since_ms_ = now_ms;
                return (idle_suspend_ms_ == 0) ? (active_ = false, Action::SuspendStream)
                                               : Action::KeepActive;
            }
            if (now_ms >= silent_since_ms_ && (now_ms - silent_since_ms_) >= idle_suspend_ms_) {
                active_ = false;
                silent_since_ms_ = 0;
                return Action::SuspendStream;
            }
            return Action::KeepActive;
        }

        silent_since_ms_ = 0;
        if (!active_) {
            active_ = true;
            return Action::StartStream;
        }
        return Action::KeepActive;
    }

    // Called periodically or on VM pause to stop a stream that stopped receiving packets altogether.
    bool check_idle_timeout(uint64_t now_ms) noexcept {
        if (!active_) return false;
        if (now_ms >= last_activity_ms_ && (now_ms - last_activity_ms_) >= idle_suspend_ms_) {
            active_ = false;
            silent_since_ms_ = 0;
            return true;
        }
        return false;
    }

    void force_suspend() noexcept {
        active_ = false;
        silent_since_ms_ = 0;
    }

    bool is_active() const noexcept { return active_; }
    uint32_t idle_suspend_ms() const noexcept { return idle_suspend_ms_; }
    void set_idle_suspend_ms(uint32_t ms) noexcept { idle_suspend_ms_ = ms; }
    void set_silence_gating(bool on) noexcept { silence_gating_ = on; }

private:
    uint32_t idle_suspend_ms_ = 500;
    bool silence_gating_ = true;
    bool active_ = false;
    uint64_t silent_since_ms_ = 0;
    uint64_t last_activity_ms_ = 0;
};

} // namespace wsm::services
