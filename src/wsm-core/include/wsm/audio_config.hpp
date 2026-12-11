#pragma once
// Audio configuration, vm.toml audio parsing, and low-overhead QEMU audio argument generation.
//
// Design goals:
//   1. Eliminate double resampling (macOS CoreAudio outputs 48 kHz stereo float32; Windows WASAPI
//      natively mixes at 48 kHz float32, whereas QEMU's default dsound audiodev uses mixeng at
//      44.1 kHz s16, causing 48k f32 -> 44.1k s16 -> 48k f32 resampling on every packet).
//   2. Reduce QEMU main-loop audio timer wakeups (20 ms safety-net timer instead of 10 ms, since
//      virtio-snd pushes TX periods immediately via audio_be_kick).
//   3. Allow output-only (no mic capture buffer/polling), muted (virtio-sound on QEMU's `none`
//      backend so Safari/Media Source video playback still works with zero host audio overhead),
//      and off (no virtual sound PCI devices at all).

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>

namespace wsm::core {

enum class AudioMode {
    ProAudio,    // Zero-VM-exit 2 MiB shared-memory ring (WSM Pro Audio AudioServerPlugIn <-> WASAPI IAudioClient3 AVRT)
    Standard,    // VirtIO output + microphone (low-overhead 48 kHz path, no HDA)
    OutputOnly,  // VirtIO output only, microphone disabled (no capture overhead or mic access)
    Muted,       // Virtual sound device on QEMU `none` backend (keeps Safari video working, 0 host overhead)
    Off,         // Audio hardware disabled completely (`--audio false`)
};

inline const char* audio_mode_name(AudioMode mode) noexcept {
    switch (mode) {
        case AudioMode::ProAudio:   return "pro-audio";
        case AudioMode::Standard:   return "standard";
        case AudioMode::OutputOnly: return "output-only";
        case AudioMode::Muted:      return "muted";
        case AudioMode::Off:        return "off";
    }
    return "standard";
}

inline bool try_parse_audio_mode(const std::string& raw, AudioMode& out) noexcept {
    std::string s;
    for (unsigned char c : raw) {
        if (!std::isspace(c)) s.push_back(static_cast<char>(std::tolower(c)));
    }
    if (s == "pro-audio" || s == "pro_audio" || s == "pro" || s == "shm") { out = AudioMode::ProAudio; return true; }
    if (s == "standard" || s == "on" || s == "full") { out = AudioMode::Standard; return true; }
    if (s == "output-only" || s == "output_only" || s == "playback") { out = AudioMode::OutputOnly; return true; }
    if (s == "muted" || s == "silent" || s == "none") { out = AudioMode::Muted; return true; }
    if (s == "off" || s == "disabled") { out = AudioMode::Off; return true; }
    return false;
}

inline AudioMode parse_audio_mode(const std::string& raw) noexcept {
    AudioMode mode = AudioMode::Standard;
    try_parse_audio_mode(raw, mode);
    return mode;
}

struct AudioConfig {
    AudioMode mode = AudioMode::Standard;
    uint32_t sample_rate = 48000;     // 48000 or 96000 Hz
    uint32_t period_frames = 128;     // 64, 128, or 256 frames (ProAudio)
    uint32_t timer_period_us = 20000; // 50 Hz safety net for legacy virtio-snd fallback
    uint32_t idle_suspend_ms = 500;
    bool low_overhead = true;         // Always omit HDA and bypass QEMU mixeng
};

struct QemuAudioOptions {
    AudioMode mode = AudioMode::ProAudio;
    std::string backend = "dsound";
    std::string shm_path;             // 2 MiB backing file for ivshmem-plain in ProAudio mode
    uint32_t sample_rate = 48000;
    uint32_t timer_period_us = 20000;
    bool bypass_mixeng = true;
    bool host_has_output = true;
    bool host_has_input = true;
};

// Reads `[audio] enabled = true|false` from reims-ctl's vm.toml; defaults to true when absent.
inline bool toml_audio_enabled(const std::string& toml) {
    bool in_audio = false;
    size_t pos = 0;
    while (pos < toml.size()) {
        size_t end = toml.find('\n', pos);
        if (end == std::string::npos) end = toml.size();
        std::string line = toml.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        if (line[first] == '[') {
            in_audio = (line.compare(first, 7, "[audio]") == 0);
            continue;
        }
        if (!in_audio) continue;
        if (line.compare(first, 7, "enabled") != 0) continue;
        const auto eq = line.find('=', first + 7);
        if (eq == std::string::npos || line.find_first_not_of(" \t", first + 7) != eq) continue;
        if (line.find("false", eq + 1) != std::string::npos) return false;
        if (line.find("true", eq + 1) != std::string::npos) return true;
    }
    return true;
}

// Reads `[audio] backend = "..."` from vm.toml; empty string means auto/host default.
inline std::string toml_audio_backend(const std::string& toml) {
    bool in_audio = false;
    size_t pos = 0;
    while (pos < toml.size()) {
        size_t end = toml.find('\n', pos);
        if (end == std::string::npos) end = toml.size();
        std::string line = toml.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        if (line[first] == '[') {
            in_audio = (line.compare(first, 7, "[audio]") == 0);
            continue;
        }
        if (!in_audio) continue;
        if (line.compare(first, 7, "backend") != 0) continue;
        const auto eq = line.find('=', first + 7);
        if (eq == std::string::npos || line.find_first_not_of(" \t", first + 7) != eq) continue;
        const auto a = line.find('"', eq + 1);
        const auto b = line.rfind('"');
        if (a != std::string::npos && b > a) return line.substr(a + 1, b - a - 1);
    }
    return {};
}

// Reads a string value for `key = "..."` under `[extra_env]` or `[env]` in vm.toml.
inline std::string toml_env_var(const std::string& toml, const std::string& key) {
    bool in_env = false;
    size_t pos = 0;
    while (pos < toml.size()) {
        size_t end = toml.find('\n', pos);
        if (end == std::string::npos) end = toml.size();
        std::string line = toml.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#') continue;
        if (line[first] == '[') {
            in_env = (line.compare(first, 11, "[extra_env]") == 0 ||
                      line.compare(first, 5, "[env]") == 0);
            continue;
        }
        if (!in_env) continue;
        if (line.compare(first, key.size(), key) != 0) continue;
        const auto eq = line.find('=', first + key.size());
        if (eq == std::string::npos || line.find_first_not_of(" \t", first + key.size()) != eq) continue;
        const auto a = line.find('"', eq + 1);
        const auto b = line.rfind('"');
        if (a != std::string::npos && b > a) return line.substr(a + 1, b - a - 1);
    }
    return {};
}

// Derives the effective WSM AudioMode from vm.toml when no explicit config file override exists.
inline AudioMode infer_audio_mode_from_toml(const std::string& toml) {
    if (!toml_env_var(toml, "REIMS_AUDIO_SHM_PATH").empty()) return AudioMode::ProAudio;
    if (!toml_audio_enabled(toml)) return AudioMode::Off;
    if (toml_audio_backend(toml) == "none") return AudioMode::Muted;
    if (toml_env_var(toml, "REIMS_AUDIO_INPUT") == "0") return AudioMode::OutputOnly;
    return AudioMode::Standard;
}

// Builds zero-HDA / low-overhead QEMU audio CLI arguments for VmManager and diagnostics.
// Emulated `ich9-intel-hda` / `hda-output` are completely eliminated to prevent VM-exit storms.
// - ProAudio: ZERO `-audiodev` and ZERO `virtio-sound-pci`; maps a 2 MiB lock-free shared-memory
//   ring via `ivshmem-plain` at PCI slot 0x9 (zero VM exits per audio period).
// - Off: no audio devices at all.
// - Muted (or no host output): virtio-sound-pci on `none` backend.
// - OutputOnly / Standard: low-overhead virtio-sound-pci (48 kHz f32, mixeng bypassed, 20 ms timer).
inline std::string build_qemu_audio_args(const QemuAudioOptions& opts) {
    if (opts.mode == AudioMode::Off) return {};

    if (opts.mode == AudioMode::ProAudio) {
        std::string mem_path = opts.shm_path.empty() ? "wsm-pro-audio.shm" : opts.shm_path;
        for (char& c : mem_path) if (c == '\\') c = '/';
        std::string escaped;
        escaped.reserve(mem_path.size());
        for (char c : mem_path) {
            escaped.push_back(c);
            if (c == ',') escaped.push_back(',');
        }
        std::ostringstream cmd;
        cmd << "-object memory-backend-file,id=wsmaudio,mem-path=\"" << escaped << "\",size=2M,share=on "
            << "-device ivshmem-plain,id=proaudio,memdev=wsmaudio,addr=0x9";
        return cmd.str();
    }

    const uint32_t rate = (opts.sample_rate >= 8000 && opts.sample_rate <= 192000) ? opts.sample_rate : 48000;
    const uint32_t timer_us = std::clamp<uint32_t>(opts.timer_period_us, 5000, 100000);
    const bool silent_host = (opts.mode == AudioMode::Muted) || !opts.host_has_output || opts.backend == "none";
    const bool want_input = (opts.mode == AudioMode::Standard);

    std::ostringstream cmd;
    if (silent_host) {
        cmd << "-audiodev none,id=snd0,timer-period=" << timer_us << " "
            << "-device virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1";
        if (want_input) {
            cmd << " -device virtio-sound-pci,id=audioin,audiodev=snd0,addr=0x8,streams=1,input-streams=1";
        }
        return cmd.str();
    }

    const std::string backend = opts.backend.empty() ? "dsound" : opts.backend;
    const bool capture_on_host = want_input && opts.host_has_input;

    cmd << "-audiodev " << backend << ",id=snd0,timer-period=" << timer_us;
    if (opts.bypass_mixeng) {
        cmd << ",out.mixing-engine=off,out.fixed-settings=off";
        if (capture_on_host) {
            cmd << ",in.mixing-engine=off,in.fixed-settings=off";
        } else {
            cmd << ",in.voices=0";
        }
    } else {
        cmd << ",out.frequency=" << rate << ",out.channels=2,out.format=f32";
        if (capture_on_host) {
            cmd << ",in.frequency=" << rate << ",in.channels=2,in.format=s16";
        } else {
            cmd << ",in.voices=0";
        }
    }

    if (want_input && !opts.host_has_input) {
        cmd << " -audiodev none,id=sndin,timer-period=" << timer_us;
    }

    cmd << " -device virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1";
    if (want_input) {
        cmd << " -device virtio-sound-pci,id=audioin,audiodev="
            << (opts.host_has_input ? "snd0" : "sndin")
            << ",addr=0x8,streams=1,input-streams=1";
    }
    return cmd.str();
}

// Serializes AudioConfig to compact JSON for runtime\config\audio.json.
inline std::string audio_config_to_json(const AudioConfig& cfg) {
    std::ostringstream o;
    o << "{\"mode\":\"" << audio_mode_name(cfg.mode) << "\""
      << ",\"sample_rate\":" << cfg.sample_rate
      << ",\"period_frames\":" << cfg.period_frames
      << ",\"timer_period_us\":" << cfg.timer_period_us
      << ",\"idle_suspend_ms\":" << cfg.idle_suspend_ms
      << ",\"low_overhead\":" << (cfg.low_overhead ? "true" : "false")
      << "}";
    return o.str();
}

// Parses runtime\config\audio.json (tolerant of whitespace and missing optional fields).
inline AudioConfig parse_audio_config_json(const std::string& json) {
    AudioConfig cfg;
    auto find_key = [&](const std::string& key) -> size_t {
        const auto pos = json.find("\"" + key + "\"");
        if (pos == std::string::npos) return std::string::npos;
        const auto colon = json.find(':', pos + key.size() + 2);
        return colon == std::string::npos ? std::string::npos : colon + 1;
    };
    if (const auto p = find_key("mode"); p != std::string::npos) {
        const auto a = json.find('"', p);
        const auto b = (a != std::string::npos) ? json.find('"', a + 1) : std::string::npos;
        if (a != std::string::npos && b != std::string::npos) {
            cfg.mode = parse_audio_mode(json.substr(a + 1, b - a - 1));
        }
    }
    if (const auto p = find_key("sample_rate"); p != std::string::npos) {
        const unsigned long v = std::strtoul(json.c_str() + p, nullptr, 10);
        if (v == 44100 || v == 48000 || v == 96000) cfg.sample_rate = static_cast<uint32_t>(v);
    }
    if (const auto p = find_key("period_frames"); p != std::string::npos) {
        const unsigned long v = std::strtoul(json.c_str() + p, nullptr, 10);
        if (v >= 64 && v <= 256) cfg.period_frames = static_cast<uint32_t>(v);
    }
    if (const auto p = find_key("timer_period_us"); p != std::string::npos) {
        const unsigned long v = std::strtoul(json.c_str() + p, nullptr, 10);
        if (v >= 5000 && v <= 100000) cfg.timer_period_us = static_cast<uint32_t>(v);
    }
    if (const auto p = find_key("idle_suspend_ms"); p != std::string::npos) {
        const unsigned long v = std::strtoul(json.c_str() + p, nullptr, 10);
        if (v <= 60000) cfg.idle_suspend_ms = static_cast<uint32_t>(v);
    }
    if (const auto p = find_key("low_overhead"); p != std::string::npos) {
        const auto next = json.find_first_not_of(" \t\r\n", p);
        if (next != std::string::npos) {
            if (json.compare(next, 5, "false") == 0) cfg.low_overhead = false;
            else if (json.compare(next, 4, "true") == 0) cfg.low_overhead = true;
        }
    }
    return cfg;
}

// Parses macOS `osascript -e "get volume settings"` output, e.g.:
//   "output volume:65, input volume:50, alert volume:100, output muted:false"
inline bool parse_osascript_volume_settings(const std::string& output,
                                            int& out_volume,
                                            bool& out_muted) noexcept {
    const auto vpos = output.find("output volume:");
    const auto mpos = output.find("output muted:");
    if (vpos == std::string::npos && mpos == std::string::npos) return false;
    if (vpos != std::string::npos) {
        const char* p = output.c_str() + vpos + 14;
        while (*p == ' ' || *p == '\t') ++p;
        if (std::isdigit(static_cast<unsigned char>(*p))) {
            out_volume = std::clamp(std::atoi(p), 0, 100);
        }
    }
    if (mpos != std::string::npos) {
        const char* p = output.c_str() + mpos + 13;
        while (*p == ' ' || *p == '\t') ++p;
        out_muted = (std::strncmp(p, "true", 4) == 0);
    }
    return true;
}

} // namespace wsm::core
