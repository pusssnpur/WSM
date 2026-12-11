#pragma once
// WSM Pro Audio — Zero-VM-Exit Lock-Free Shared-Memory Ring Buffer ABI
//
// Shared between:
//   - macOS guest user-space CoreAudio AudioServerPlugIn (src/wsm-guest-audio/)
//   - Windows host WASAPI IAudioClient3 ("Pro Audio" AVRT thread) (src/wsm-services/src/pro_audio_engine.cpp)
//   - Rust WHP VMM shared memory mapping (src/wsm-vmm/src/shm_audio.rs)
//
// Design:
//   - 2 MiB flat shared memory block (fits one 2 MiB huge page / ivshmem-plain BAR 2 / WHvMapGpaRange).
//   - Strictly cache-line-isolated (64-byte aligned) SPSC atomic read/write cursors to prevent
//     cross-vCPU / host false sharing.
//   - Zero MMIO traps, zero virtqueue kicks, zero VM exits on the real-time audio hot path.
//   - Supports 48 kHz and 96 kHz (plus 44.1 kHz), 64–256 frame buffers, 2–8 channels IEEE float32,
//     full-duplex playback (macOS -> Windows) and capture (Windows -> macOS).

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wsm::proto {

inline constexpr uint64_t kProAudioShmMagic   = 0x57534D4155443031ULL; // "WSMAUD01"
inline constexpr uint32_t kProAudioShmVersion = 1u;
inline constexpr uint32_t kProAudioShmSize    = 2u * 1024u * 1024u;    // 2 MiB

// Power-of-two frame capacity per direction (16,384 frames = 341.3 ms @ 48 kHz / 170.7 ms @ 96 kHz).
inline constexpr uint32_t kProAudioRingFrames = 16384u;
inline constexpr uint32_t kProAudioRingMask   = kProAudioRingFrames - 1u;
inline constexpr uint32_t kProAudioMaxChannels = 8u;

// Page-aligned offsets inside the 2 MiB shared memory region.
inline constexpr uint32_t kProAudioPlaybackOffset = 4096u;
inline constexpr uint32_t kProAudioBufferBytes    = kProAudioRingFrames * kProAudioMaxChannels * sizeof(float); // 512 KiB
inline constexpr uint32_t kProAudioCaptureOffset  = kProAudioPlaybackOffset + kProAudioBufferBytes;             // 4 KiB + 512 KiB

static_assert((kProAudioRingFrames & (kProAudioRingFrames - 1u)) == 0u, "Ring capacity must be power of two");
static_assert(kProAudioCaptureOffset + kProAudioBufferBytes <= kProAudioShmSize, "Buffers must fit within 2 MiB");

enum ProAudioFlags : uint32_t {
    kProAudioFlagHostReady    = 1u << 0,
    kProAudioFlagGuestReady   = 1u << 1,
    kProAudioFlagHostRunning  = 1u << 2,
    kProAudioFlagGuestRunning = 1u << 3,
    kProAudioFlagMuted        = 1u << 4,
    kProAudioFlagCaptureOn    = 1u << 5,
};

// Cache line 0 (offset 0, 64 bytes): negotiated format & immutable geometry.
struct alignas(64) ProAudioConfigLine {
    uint64_t magic = 0;
    uint32_t version = 0;
    uint32_t sample_rate = 48000;      // 48000 or 96000 (44100 also supported)
    uint32_t channels = 2;             // 2..8 interleaved IEEE float32
    uint32_t period_frames = 128;      // Target DAW quantum: 64, 128, or 256 frames
    uint32_t ring_frames = kProAudioRingFrames;
    uint32_t playback_offset = kProAudioPlaybackOffset;
    uint32_t capture_offset = kProAudioCaptureOffset;
    std::atomic<uint32_t> flags{0};
    uint32_t reserved[6]{};
};
static_assert(sizeof(ProAudioConfigLine) == 64, "Config line must be exactly 64 bytes");

// Cache line 1 (offset 64, 64 bytes): guest playback producer (written ONLY by macOS AudioServerPlugIn).
struct alignas(64) ProAudioPlaybackProducerLine {
    std::atomic<uint64_t> write_frame{0};
    std::atomic<uint64_t> overruns{0};
    std::atomic<uint64_t> guest_io_cycles{0};
    std::atomic<uint32_t> guest_io_active{0};
    std::atomic<uint32_t> guest_requested_period{128};
    uint32_t reserved[8]{};
};
static_assert(sizeof(ProAudioPlaybackProducerLine) == 64, "Playback producer line must be exactly 64 bytes");

// Cache line 2 (offset 128, 64 bytes): host playback consumer & hardware clock (written ONLY by Windows AVRT thread).
struct alignas(64) ProAudioPlaybackConsumerLine {
    std::atomic<uint64_t> read_frame{0};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> host_sample_clock{0};
    std::atomic<uint64_t> host_time_ns{0};
    std::atomic<uint32_t> host_actual_period{128};
    std::atomic<uint32_t> host_stream_active{0};
    std::atomic<uint32_t> host_volume_q16{65536}; // Fixed-point 16.16 gain (65536 = 1.0)
    std::atomic<uint32_t> host_muted{0};
    uint32_t reserved[4]{};
};
static_assert(sizeof(ProAudioPlaybackConsumerLine) == 64, "Playback consumer line must be exactly 64 bytes");

// Cache line 3 (offset 192, 64 bytes): host capture producer (written ONLY by Windows capture thread).
struct alignas(64) ProAudioCaptureProducerLine {
    std::atomic<uint64_t> write_frame{0};
    std::atomic<uint64_t> overruns{0};
    std::atomic<uint32_t> capture_active{0};
    uint32_t reserved[11]{};
};
static_assert(sizeof(ProAudioCaptureProducerLine) == 64, "Capture producer line must be exactly 64 bytes");

// Cache line 4 (offset 256, 64 bytes): guest capture consumer (written ONLY by macOS AudioServerPlugIn).
struct alignas(64) ProAudioCaptureConsumerLine {
    std::atomic<uint64_t> read_frame{0};
    std::atomic<uint64_t> underruns{0};
    uint32_t reserved[12]{};
};
static_assert(sizeof(ProAudioCaptureConsumerLine) == 64, "Capture consumer line must be exactly 64 bytes");

// Complete shared-memory control header (occupies first 4 KiB page; audio rings start at byte 4096).
struct alignas(64) ProAudioShmHeader {
    ProAudioConfigLine config;
    ProAudioPlaybackProducerLine pb_prod;
    ProAudioPlaybackConsumerLine pb_cons;
    ProAudioCaptureProducerLine cap_prod;
    ProAudioCaptureConsumerLine cap_cons;
};

static_assert(offsetof(ProAudioShmHeader, config)   == 0,   "config offset mismatch");
static_assert(offsetof(ProAudioShmHeader, pb_prod)  == 64,  "pb_prod offset mismatch");
static_assert(offsetof(ProAudioShmHeader, pb_cons)  == 128, "pb_cons offset mismatch");
static_assert(offsetof(ProAudioShmHeader, cap_prod) == 192, "cap_prod offset mismatch");
static_assert(offsetof(ProAudioShmHeader, cap_cons) == 256, "cap_cons offset mismatch");
static_assert(sizeof(ProAudioShmHeader) <= kProAudioPlaybackOffset, "Header must fit before audio buffers");

inline uint32_t clamp_pro_audio_sample_rate(uint32_t rate) noexcept {
    if (rate == 44100u || rate == 48000u || rate == 96000u) return rate;
    return 48000u;
}

inline uint32_t clamp_pro_audio_period(uint32_t frames) noexcept {
    if (frames <= 64u) return 64u;
    if (frames <= 128u) return 128u;
    return 256u;
}

inline uint32_t clamp_pro_audio_channels(uint32_t ch) noexcept {
    return std::clamp<uint32_t>(ch, 2u, kProAudioMaxChannels);
}

// Lock-free, zero-allocation SPSC view over a mapped 2 MiB WSM Pro Audio shared memory block.
class ProAudioRingView {
public:
    explicit ProAudioRingView(void* base_ptr = nullptr) noexcept
        : base_(static_cast<uint8_t*>(base_ptr)) {}

    bool valid() const noexcept {
        if (!base_) return false;
        const auto* h = header();
        return h->config.magic == kProAudioShmMagic &&
               h->config.version == kProAudioShmVersion &&
               h->config.ring_frames == kProAudioRingFrames &&
               h->config.channels >= 1u && h->config.channels <= kProAudioMaxChannels;
    }

    ProAudioShmHeader* header() noexcept { return reinterpret_cast<ProAudioShmHeader*>(base_); }
    const ProAudioShmHeader* header() const noexcept { return reinterpret_cast<const ProAudioShmHeader*>(base_); }

    float* playback_samples() noexcept { return reinterpret_cast<float*>(base_ + kProAudioPlaybackOffset); }
    const float* playback_samples() const noexcept { return reinterpret_cast<const float*>(base_ + kProAudioPlaybackOffset); }

    float* capture_samples() noexcept { return reinterpret_cast<float*>(base_ + kProAudioCaptureOffset); }
    const float* capture_samples() const noexcept { return reinterpret_cast<const float*>(base_ + kProAudioCaptureOffset); }

    // Initializes the shared memory region from the Windows host side before starting the VM.
    void init_host(uint32_t sample_rate = 48000u,
                   uint32_t channels = 2u,
                   uint32_t period_frames = 128u) noexcept {
        if (!base_) return;
        std::memset(base_, 0, sizeof(ProAudioShmHeader));
        auto* h = header();
        h->config.version = kProAudioShmVersion;
        h->config.sample_rate = clamp_pro_audio_sample_rate(sample_rate);
        h->config.channels = clamp_pro_audio_channels(channels);
        h->config.period_frames = clamp_pro_audio_period(period_frames);
        h->config.ring_frames = kProAudioRingFrames;
        h->config.playback_offset = kProAudioPlaybackOffset;
        h->config.capture_offset = kProAudioCaptureOffset;
        h->pb_cons.host_actual_period.store(h->config.period_frames, std::memory_order_relaxed);
        h->pb_cons.host_volume_q16.store(65536u, std::memory_order_relaxed);
        h->pb_cons.host_muted.store(0u, std::memory_order_relaxed);
        h->config.flags.store(kProAudioFlagHostReady, std::memory_order_release);
        // Publish magic last with release barrier so guest observes initialized fields.
        std::atomic_thread_fence(std::memory_order_release);
        h->config.magic = kProAudioShmMagic;
    }

    // ---- Playback SPSC (Producer = macOS guest, Consumer = Windows host) ----

    uint32_t playback_available_frames() const noexcept {
        if (!valid()) return 0;
        const auto* h = header();
        const uint64_t w = h->pb_prod.write_frame.load(std::memory_order_acquire);
        const uint64_t r = h->pb_cons.read_frame.load(std::memory_order_acquire);
        if (w <= r) return 0;
        const uint64_t diff = w - r;
        return static_cast<uint32_t>(diff > kProAudioRingFrames ? kProAudioRingFrames : diff);
    }

    uint32_t playback_free_frames() const noexcept {
        return kProAudioRingFrames - playback_available_frames();
    }

    // Called on macOS CoreAudio real-time I/O thread: strictly lock-free, zero VM exits.
    uint32_t guest_write_playback(const float* interleaved_src, uint32_t frames) noexcept {
        if (!valid() || !interleaved_src || frames == 0) return 0;
        auto* h = header();
        const uint32_t ch = h->config.channels;
        const uint64_t w = h->pb_prod.write_frame.load(std::memory_order_relaxed);
        const uint64_t r = h->pb_cons.read_frame.load(std::memory_order_acquire);
        const uint64_t used = (w >= r) ? (w - r) : 0;
        const uint32_t avail = (used >= kProAudioRingFrames)
            ? 0u
            : static_cast<uint32_t>(kProAudioRingFrames - used);

        uint32_t to_write = frames;
        if (to_write > avail) {
            h->pb_prod.overruns.fetch_add(1u, std::memory_order_relaxed);
            to_write = avail;
        }
        if (to_write == 0) return 0;

        float* ring = playback_samples();
        const uint32_t start = static_cast<uint32_t>(w & kProAudioRingMask);
        const uint32_t first = std::min(to_write, kProAudioRingFrames - start);
        const uint32_t second = to_write - first;

        std::memcpy(ring + static_cast<size_t>(start) * ch,
                    interleaved_src,
                    static_cast<size_t>(first) * ch * sizeof(float));
        if (second > 0) {
            std::memcpy(ring,
                        interleaved_src + static_cast<size_t>(first) * ch,
                        static_cast<size_t>(second) * ch * sizeof(float));
        }

        h->pb_prod.write_frame.store(w + to_write, std::memory_order_release);
        h->pb_prod.guest_io_cycles.fetch_add(1u, std::memory_order_relaxed);
        return to_write;
    }

    // Called on Windows WASAPI IAudioClient3 AVRT "Pro Audio" thread: strictly lock-free, zero VM exits.
    // Returns number of frames read; if fewer than `frames` were available, zero-fills the remainder
    // and records an underrun when the guest stream is active.
    uint32_t host_read_playback(float* interleaved_dst, uint32_t frames) noexcept {
        if (!valid() || !interleaved_dst || frames == 0) return 0;
        auto* h = header();
        const uint32_t ch = h->config.channels;
        const uint64_t r = h->pb_cons.read_frame.load(std::memory_order_relaxed);
        const uint64_t w = h->pb_prod.write_frame.load(std::memory_order_acquire);
        const uint64_t avail64 = (w > r) ? (w - r) : 0;
        const uint32_t avail = static_cast<uint32_t>(avail64 > kProAudioRingFrames ? kProAudioRingFrames : avail64);

        const uint32_t to_read = std::min(frames, avail);
        const float* ring = playback_samples();
        if (to_read > 0) {
            const uint32_t start = static_cast<uint32_t>(r & kProAudioRingMask);
            const uint32_t first = std::min(to_read, kProAudioRingFrames - start);
            const uint32_t second = to_read - first;

            std::memcpy(interleaved_dst,
                        ring + static_cast<size_t>(start) * ch,
                        static_cast<size_t>(first) * ch * sizeof(float));
            if (second > 0) {
                std::memcpy(interleaved_dst + static_cast<size_t>(first) * ch,
                            ring,
                            static_cast<size_t>(second) * ch * sizeof(float));
            }
            h->pb_cons.read_frame.store(r + to_read, std::memory_order_release);
        }

        if (to_read < frames) {
            std::memset(interleaved_dst + static_cast<size_t>(to_read) * ch,
                        0,
                        static_cast<size_t>(frames - to_read) * ch * sizeof(float));
            if (h->pb_prod.guest_io_active.load(std::memory_order_relaxed) != 0u) {
                h->pb_cons.underruns.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        return to_read;
    }

    // ---- Capture SPSC (Producer = Windows host, Consumer = macOS guest) ----

    uint32_t capture_available_frames() const noexcept {
        if (!valid()) return 0;
        const auto* h = header();
        const uint64_t w = h->cap_prod.write_frame.load(std::memory_order_acquire);
        const uint64_t r = h->cap_cons.read_frame.load(std::memory_order_acquire);
        if (w <= r) return 0;
        const uint64_t diff = w - r;
        return static_cast<uint32_t>(diff > kProAudioRingFrames ? kProAudioRingFrames : diff);
    }

    uint32_t host_write_capture(const float* interleaved_src, uint32_t frames) noexcept {
        if (!valid() || !interleaved_src || frames == 0) return 0;
        auto* h = header();
        const uint32_t ch = h->config.channels;
        const uint64_t w = h->cap_prod.write_frame.load(std::memory_order_relaxed);
        const uint64_t r = h->cap_cons.read_frame.load(std::memory_order_acquire);
        const uint64_t used = (w >= r) ? (w - r) : 0;
        const uint32_t avail = (used >= kProAudioRingFrames)
            ? 0u
            : static_cast<uint32_t>(kProAudioRingFrames - used);

        uint32_t to_write = frames;
        if (to_write > avail) {
            h->cap_prod.overruns.fetch_add(1u, std::memory_order_relaxed);
            to_write = avail;
        }
        if (to_write == 0) return 0;

        float* ring = capture_samples();
        const uint32_t start = static_cast<uint32_t>(w & kProAudioRingMask);
        const uint32_t first = std::min(to_write, kProAudioRingFrames - start);
        const uint32_t second = to_write - first;

        std::memcpy(ring + static_cast<size_t>(start) * ch,
                    interleaved_src,
                    static_cast<size_t>(first) * ch * sizeof(float));
        if (second > 0) {
            std::memcpy(ring,
                        interleaved_src + static_cast<size_t>(first) * ch,
                        static_cast<size_t>(second) * ch * sizeof(float));
        }
        h->cap_prod.write_frame.store(w + to_write, std::memory_order_release);
        return to_write;
    }

    uint32_t guest_read_capture(float* interleaved_dst, uint32_t frames) noexcept {
        if (!valid() || !interleaved_dst || frames == 0) return 0;
        auto* h = header();
        const uint32_t ch = h->config.channels;
        const uint64_t r = h->cap_cons.read_frame.load(std::memory_order_relaxed);
        const uint64_t w = h->cap_prod.write_frame.load(std::memory_order_acquire);
        const uint64_t avail64 = (w > r) ? (w - r) : 0;
        const uint32_t avail = static_cast<uint32_t>(avail64 > kProAudioRingFrames ? kProAudioRingFrames : avail64);

        const uint32_t to_read = std::min(frames, avail);
        const float* ring = capture_samples();
        if (to_read > 0) {
            const uint32_t start = static_cast<uint32_t>(r & kProAudioRingMask);
            const uint32_t first = std::min(to_read, kProAudioRingFrames - start);
            const uint32_t second = to_read - first;

            std::memcpy(interleaved_dst,
                        ring + static_cast<size_t>(start) * ch,
                        static_cast<size_t>(first) * ch * sizeof(float));
            if (second > 0) {
                std::memcpy(interleaved_dst + static_cast<size_t>(first) * ch,
                            ring,
                            static_cast<size_t>(second) * ch * sizeof(float));
            }
            h->cap_cons.read_frame.store(r + to_read, std::memory_order_release);
        }
        if (to_read < frames) {
            std::memset(interleaved_dst + static_cast<size_t>(to_read) * ch,
                        0,
                        static_cast<size_t>(frames - to_read) * ch * sizeof(float));
            if (h->cap_prod.capture_active.load(std::memory_order_relaxed) != 0u) {
                h->cap_cons.underruns.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        return to_read;
    }

    // Publishes the Windows WASAPI hardware sample clock for CoreAudio GetZeroTimeStamp PLL sync.
    void host_publish_clock(uint64_t sample_frames, uint64_t host_ns, uint32_t actual_period) noexcept {
        if (!valid()) return;
        auto* h = header();
        h->pb_cons.host_sample_clock.store(sample_frames, std::memory_order_relaxed);
        h->pb_cons.host_actual_period.store(actual_period, std::memory_order_relaxed);
        h->pb_cons.host_time_ns.store(host_ns, std::memory_order_release);
    }

private:
    uint8_t* base_ = nullptr;
};

} // namespace wsm::proto
