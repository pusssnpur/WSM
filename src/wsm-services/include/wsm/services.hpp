#pragma once
#include "wsm/audio_dsp.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wsm::services {

// Bidirectional Windows Clipboard Bridge
class ClipboardBridge {
public:
    ClipboardBridge();
    ~ClipboardBridge();

    using TextCallback = std::function<void(const std::string& utf8_text)>;

    bool start(TextCallback on_host_clipboard_change);
    void stop();
    bool set_host_text(const std::string& utf8_text);
    std::string get_host_text() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Probes Windows default output and input audio endpoints without opening an active IAudioClient stream.
AudioEndpointInfo probe_audio_endpoints();

// Low-Latency WASAPI Audio Output Bridge (CoreAudio PCM -> Windows WASAPI)
// Uses lazy stream start, silence gating, idle auto-suspend, and automatic device-change recovery
// so idle audio overhead on the Windows Audio Engine is zero.
class WasapiAudioBridge {
public:
    WasapiAudioBridge();
    ~WasapiAudioBridge();

    bool initialize(uint32_t sample_rate = 48000,
                    uint16_t channels = 2,
                    uint32_t buffer_ms = 20,
                    uint32_t idle_suspend_ms = 500);
    void shutdown();
    bool write_float_pcm(const float* interleaved_samples,
                         uint32_t frame_count,
                         uint16_t src_channels = 0);
    void suspend();
    void tick_idle();

    void set_muted(bool muted);
    bool is_muted() const noexcept;
    void set_volume(float volume);
    float volume() const noexcept;

    std::string device_name() const;
    bool is_initialized() const noexcept;
    bool is_stream_active() const noexcept;
    AudioStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Shared Folder Security & Mapping Manager
struct SharedFolderMapping {
    std::string id;
    std::string host_path;
    std::string guest_mount; // e.g., /Volumes/WSM-Shared/<id>
    bool read_only = false;
};

class SharedFolderManager {
public:
    bool add_mapping(const SharedFolderMapping& mapping, std::string& err);
    bool remove_mapping(const std::string& id);
    std::vector<SharedFolderMapping> list() const;
    // Validates that a relative guest path stays strictly inside the mapped host folder
    bool resolve_safe_host_path(const std::string& mapping_id, const std::string& rel_path, std::string& out_path) const;

private:
    std::vector<SharedFolderMapping> mappings_;
};

} // namespace wsm::services
