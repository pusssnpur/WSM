// Headless tests for WSM audio configuration, QEMU low-overhead/zero-HDA argument generation,
// WSM Pro Audio lock-free shared-memory ring ABI, silence gating, PCM DSP, and idle auto-suspend.
#include "wsm/audio_config.hpp"
#include "wsm/audio_dsp.hpp"
#include "wsm/pro_audio_shm.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_toml_parsing() {
    using namespace wsm::core;

    CHECK(toml_audio_enabled("cpus = 4\nmemory_mib = 5120\n"));
    CHECK(toml_audio_backend("cpus = 4\n").empty());
    CHECK(infer_audio_mode_from_toml("cpus = 4\n") == AudioMode::Standard);

    // Pro Audio shared-memory path in [extra_env] -> ProAudio mode even when [audio] enabled = false.
    const std::string pro_toml =
        "[audio]\nenabled = false\n[extra_env]\nREIMS_AUDIO_SHM_PATH = \"C:/WSM/wsm-pro-audio.shm\"\n";
    CHECK(!toml_audio_enabled(pro_toml));
    CHECK(infer_audio_mode_from_toml(pro_toml) == AudioMode::ProAudio);

    const std::string off_toml = "[display]\nresolution = \"1920x1080\"\n[audio]\nenabled = false\n";
    CHECK(!toml_audio_enabled(off_toml));
    CHECK(infer_audio_mode_from_toml(off_toml) == AudioMode::Off);

    const std::string muted_toml = "[audio]\nenabled = true\nbackend = \"none\"\n[logs]\nenabled = true\n";
    CHECK(toml_audio_enabled(muted_toml));
    CHECK(toml_audio_backend(muted_toml) == "none");
    CHECK(infer_audio_mode_from_toml(muted_toml) == AudioMode::Muted);

    const std::string out_only_toml =
        "[audio]\r\nenabled = true\r\n[extra_env]\r\nREIMS_AUDIO_INPUT = \"0\"\r\nREIMS_AUDIO_LOW_OVERHEAD = \"1\"\r\n";
    CHECK(toml_audio_enabled(out_only_toml));
    CHECK(toml_env_var(out_only_toml, "REIMS_AUDIO_INPUT") == "0");
    CHECK(infer_audio_mode_from_toml(out_only_toml) == AudioMode::OutputOnly);

    const std::string unrelated = "[logs]\nenabled = false\n[audio]\nenabled = true\n";
    CHECK(toml_audio_enabled(unrelated));
}

void test_mode_and_json_roundtrip() {
    using namespace wsm::core;

    AudioMode parsed = AudioMode::Standard;
    CHECK(try_parse_audio_mode("pro-audio", parsed) && parsed == AudioMode::ProAudio);
    CHECK(try_parse_audio_mode("standard", parsed) && parsed == AudioMode::Standard);
    CHECK(try_parse_audio_mode(" output-only \n", parsed) && parsed == AudioMode::OutputOnly);
    CHECK(try_parse_audio_mode("MUTED", parsed) && parsed == AudioMode::Muted);
    CHECK(try_parse_audio_mode("off", parsed) && parsed == AudioMode::Off);
    CHECK(!try_parse_audio_mode("bogus", parsed));

    AudioConfig cfg{};
    cfg.mode = AudioMode::ProAudio;
    cfg.sample_rate = 96000;
    cfg.period_frames = 64;
    cfg.timer_period_us = 20000;
    cfg.idle_suspend_ms = 750;
    cfg.low_overhead = true;
    const std::string json = audio_config_to_json(cfg);
    const AudioConfig rt = parse_audio_config_json(json);
    CHECK(rt.mode == AudioMode::ProAudio);
    CHECK(rt.sample_rate == 96000);
    CHECK(rt.period_frames == 64);
    CHECK(rt.timer_period_us == 20000);
    CHECK(rt.idle_suspend_ms == 750);
    CHECK(rt.low_overhead == true);

    AudioConfig cfg2{};
    cfg2.mode = AudioMode::Muted;
    cfg2.low_overhead = false;
    const AudioConfig rt2 = parse_audio_config_json(audio_config_to_json(cfg2));
    CHECK(rt2.mode == AudioMode::Muted);
    CHECK(rt2.low_overhead == false);
}

void test_qemu_audio_args() {
    using namespace wsm::core;

    // ProAudio -> ZERO -audiodev, ZERO virtio-sound, ZERO ich9-intel-hda; only 2 MiB ivshmem-plain!
    {
        QemuAudioOptions o{};
        o.mode = AudioMode::ProAudio;
        o.shm_path = "C:\\WSM\\wsm-pro-audio.shm";
        const std::string a = build_qemu_audio_args(o);
        CHECK(a.find("-object memory-backend-file,id=wsmaudio,mem-path=\"C:/WSM/wsm-pro-audio.shm\",size=2M,share=on") != std::string::npos);
        CHECK(a.find("-device ivshmem-plain,id=proaudio,memdev=wsmaudio,addr=0x9") != std::string::npos);
        CHECK(a.find("-audiodev") == std::string::npos);
        CHECK(a.find("ich9-intel-hda") == std::string::npos);
        CHECK(a.find("virtio-sound") == std::string::npos);
    }

    // Off -> zero audio arguments.
    {
        QemuAudioOptions o{};
        o.mode = AudioMode::Off;
        CHECK(build_qemu_audio_args(o).empty());
    }

    // Standard low-overhead -> bypasses QEMU mixeng, 20 ms timer, no HDA.
    {
        QemuAudioOptions o{};
        o.mode = AudioMode::Standard;
        o.backend = "dsound";
        o.bypass_mixeng = true;
        const std::string a = build_qemu_audio_args(o);
        CHECK(a.find("-audiodev dsound,id=snd0,timer-period=20000,out.mixing-engine=off,out.fixed-settings=off,in.mixing-engine=off,in.fixed-settings=off") != std::string::npos);
        CHECK(a.find("virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1") != std::string::npos);
        CHECK(a.find("virtio-sound-pci,id=audioin,audiodev=snd0,addr=0x8,streams=1,input-streams=1") != std::string::npos);
        CHECK(a.find("ich9-intel-hda") == std::string::npos);
    }

    // OutputOnly -> disables capture voices and omits audioin PCI device.
    {
        QemuAudioOptions o{};
        o.mode = AudioMode::OutputOnly;
        const std::string a = build_qemu_audio_args(o);
        CHECK(a.find("in.voices=0") != std::string::npos);
        CHECK(a.find("virtio-sound-pci,id=audio,audiodev=snd0") != std::string::npos);
        CHECK(a.find("audioin") == std::string::npos);
    }

    // Muted -> uses `none` backend while keeping output virtio-sound-pci for Safari video compatibility.
    {
        QemuAudioOptions o{};
        o.mode = AudioMode::Muted;
        const std::string a = build_qemu_audio_args(o);
        CHECK(a.find("-audiodev none,id=snd0,timer-period=20000") != std::string::npos);
        CHECK(a.find("virtio-sound-pci,id=audio,audiodev=snd0") != std::string::npos);
        CHECK(a.find("dsound") == std::string::npos);
    }

    // Host without microphone -> routes audioin to `none` and disables host capture voices.
    {
        QemuAudioOptions o{};
        o.mode = AudioMode::Standard;
        o.host_has_output = true;
        o.host_has_input = false;
        const std::string a = build_qemu_audio_args(o);
        CHECK(a.find("in.voices=0") != std::string::npos);
        CHECK(a.find("-audiodev none,id=sndin") != std::string::npos);
        CHECK(a.find("id=audioin,audiodev=sndin") != std::string::npos);
    }

    // Mixeng fallback (bypass_mixeng=false) locks to 48 kHz f32 with zero HDA.
    {
        QemuAudioOptions o{};
        o.mode = AudioMode::Standard;
        o.bypass_mixeng = false;
        const std::string a = build_qemu_audio_args(o);
        CHECK(a.find("out.frequency=48000,out.channels=2,out.format=f32") != std::string::npos);
        CHECK(a.find("ich9-intel-hda") == std::string::npos);
    }
}

void test_pro_audio_shm_ring() {
    using namespace wsm::proto;

    struct alignas(64) CacheBlock { uint8_t bytes[64]; };
    std::vector<CacheBlock> mem(kProAudioShmSize / 64, CacheBlock{});
    ProAudioRingView ring(mem.data());
    CHECK(!ring.valid());

    ring.init_host(96000, 2, 64);
    CHECK(ring.valid());
    CHECK(ring.header()->config.sample_rate == 96000);
    CHECK(ring.header()->config.channels == 2);
    CHECK(ring.header()->config.period_frames == 64);

    // Concurrent lock-free SPSC stress across wrap-around boundaries (500 x 64-frame periods).
    constexpr uint32_t kPeriods = 500;
    constexpr uint32_t kFrames = 64;
    bool integrity_ok = true;

    std::thread producer([&]() {
        std::vector<float> buf(kFrames * 2);
        for (uint32_t p = 0; p < kPeriods; ++p) {
            for (uint32_t i = 0; i < kFrames * 2; ++i) {
                buf[i] = static_cast<float>(p * 1000u + i);
            }
            uint32_t written = 0;
            while (written < kFrames) {
                const uint32_t avail = ring.playback_free_frames();
                if (avail == 0) {
                    std::this_thread::yield();
                    continue;
                }
                const uint32_t chunk = (kFrames - written < avail) ? (kFrames - written) : avail;
                written += ring.guest_write_playback(buf.data() + written * 2, chunk);
            }
        }
    });

    std::thread consumer([&]() {
        std::vector<float> buf(kFrames * 2);
        for (uint32_t p = 0; p < kPeriods; ++p) {
            uint32_t got = 0;
            while (got < kFrames) {
                got += ring.host_read_playback(buf.data() + got * 2, kFrames - got);
            }
            for (uint32_t i = 0; i < kFrames * 2; ++i) {
                if (std::fabs(buf[i] - static_cast<float>(p * 1000u + i)) > 1e-3f) {
                    integrity_ok = false;
                }
            }
        }
    });

    producer.join();
    consumer.join();
    CHECK(integrity_ok);
    CHECK(ring.playback_available_frames() == 0);
    CHECK(ring.header()->pb_prod.overruns.load() == 0);

    // Capture ring & host clock publishing
    std::vector<float> cap_in(128 * 2, 0.75f);
    std::vector<float> cap_out(128 * 2, 0.0f);
    CHECK(ring.host_write_capture(cap_in.data(), 128) == 128);
    CHECK(ring.guest_read_capture(cap_out.data(), 128) == 128);
    CHECK(std::fabs(cap_out[0] - 0.75f) < 1e-6f);
    ring.host_publish_clock(32000, 123456789ULL, 64);
    CHECK(ring.header()->pb_cons.host_sample_clock.load() == 32000);
    CHECK(ring.header()->pb_cons.host_time_ns.load() == 123456789ULL);
}

void test_osascript_volume_parsing() {
    using namespace wsm::core;

    int vol = -1;
    bool muted = true;
    CHECK(parse_osascript_volume_settings(
        "output volume:65, input volume:50, alert volume:100, output muted:false\n", vol, muted));
    CHECK(vol == 65);
    CHECK(!muted);

    CHECK(parse_osascript_volume_settings(
        "output volume:0, input volume:0, alert volume:100, output muted:true", vol, muted));
    CHECK(vol == 0);
    CHECK(muted);

    CHECK(!parse_osascript_volume_settings("unrelated error", vol, muted));
}

void test_silence_gating_and_dsp() {
    using namespace wsm::services;

    // Silence detection
    std::vector<float> zeros(960, 0.0f);
    CHECK(is_pcm_silent(zeros.data(), 480, 2));
    zeros[100] = 1e-6f;
    CHECK(is_pcm_silent(zeros.data(), 480, 2));
    zeros[100] = std::numeric_limits<float>::quiet_NaN();
    CHECK(is_pcm_silent(zeros.data(), 480, 2));
    zeros[101] = 0.01f;
    CHECK(!is_pcm_silent(zeros.data(), 480, 2));

    // Stereo -> stereo unity fast path
    const float stereo_in[4] = {0.25f, -0.5f, 0.75f, -1.0f};
    float stereo_out[4] = {};
    convert_float_pcm_to_float(stereo_in, 2, stereo_out, 2, 2, 1.0f);
    CHECK(std::fabs(stereo_out[0] - 0.25f) < 1e-6f);
    CHECK(std::fabs(stereo_out[3] + 1.0f) < 1e-6f);

    // Stereo -> 5.1 (6 ch) safe upmix (no out-of-bounds reads, surround channels zeroed)
    float surround_out[12] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9};
    convert_float_pcm_to_float(stereo_in, 2, surround_out, 6, 2, 0.5f);
    CHECK(std::fabs(surround_out[0] - 0.125f) < 1e-6f);
    CHECK(std::fabs(surround_out[1] + 0.25f) < 1e-6f);
    CHECK(surround_out[2] == 0.0f && surround_out[5] == 0.0f);
    CHECK(std::fabs(surround_out[6] - 0.375f) < 1e-6f);
    CHECK(std::fabs(surround_out[7] + 0.5f) < 1e-6f);
    CHECK(surround_out[8] == 0.0f && surround_out[11] == 0.0f);

    // Stereo -> mono downmix
    float mono_out[2] = {};
    convert_float_pcm_to_float(stereo_in, 2, mono_out, 1, 2, 1.0f);
    CHECK(std::fabs(mono_out[0] - (-0.125f)) < 1e-6f);
    CHECK(std::fabs(mono_out[1] - (-0.125f)) < 1e-6f);

    // Mono -> stereo upmix
    const float mono_in[2] = {0.4f, -0.8f};
    convert_float_pcm_to_float(mono_in, 1, stereo_out, 2, 2, 1.0f);
    CHECK(std::fabs(stereo_out[0] - 0.4f) < 1e-6f && std::fabs(stereo_out[1] - 0.4f) < 1e-6f);
    CHECK(std::fabs(stereo_out[2] + 0.8f) < 1e-6f && std::fabs(stereo_out[3] + 0.8f) < 1e-6f);

    // Float32 -> S16 clamping + NaN sanitization
    const float clip_in[4] = {1.5f, -1.5f, std::numeric_limits<float>::quiet_NaN(), 0.5f};
    int16_t s16_out[4] = {};
    convert_float_pcm_to_s16(clip_in, 2, s16_out, 2, 2, 1.0f);
    CHECK(s16_out[0] == 32767);
    CHECK(s16_out[1] == -32767);
    CHECK(s16_out[2] == 0);
    CHECK(s16_out[3] >= 16383 && s16_out[3] <= 16384);
}

void test_idle_auto_suspend_tracker() {
    using namespace wsm::services;

    AudioIdleTracker tracker(500, true);
    CHECK(!tracker.is_active());

    // Initial silence must not start the stream.
    CHECK(tracker.on_chunk(true, 1000, false) == AudioIdleTracker::Action::SkipSilent);
    CHECK(!tracker.is_active());

    // Non-silent audio wakes the stream lazily.
    CHECK(tracker.on_chunk(false, 1020, false) == AudioIdleTracker::Action::StartStream);
    CHECK(tracker.is_active());

    // Subsequent active audio keeps it running.
    CHECK(tracker.on_chunk(false, 1040, false) == AudioIdleTracker::Action::KeepActive);

    // Brief silence stays active during tail window (< 500 ms).
    CHECK(tracker.on_chunk(true, 1060, false) == AudioIdleTracker::Action::KeepActive);
    CHECK(tracker.on_chunk(true, 1500, false) == AudioIdleTracker::Action::KeepActive);
    CHECK(tracker.is_active());

    // Sustained silence >= 500 ms suspends the stream.
    CHECK(tracker.on_chunk(true, 1560, false) == AudioIdleTracker::Action::SuspendStream);
    CHECK(!tracker.is_active());

    // Further silence stays skipped with zero overhead.
    CHECK(tracker.on_chunk(true, 1600, false) == AudioIdleTracker::Action::SkipSilent);

    // Muting an active stream immediately suspends it.
    CHECK(tracker.on_chunk(false, 2000, false) == AudioIdleTracker::Action::StartStream);
    CHECK(tracker.on_chunk(false, 2010, true) == AudioIdleTracker::Action::SuspendStream);
    CHECK(!tracker.is_active());

    // No-packet idle timeout suspends an active stream.
    CHECK(tracker.on_chunk(false, 3000, false) == AudioIdleTracker::Action::StartStream);
    CHECK(!tracker.check_idle_timeout(3400));
    CHECK(tracker.check_idle_timeout(3500));
    CHECK(!tracker.is_active());
}

} // namespace

int main() {
    test_toml_parsing();
    test_mode_and_json_roundtrip();
    test_qemu_audio_args();
    test_pro_audio_shm_ring();
    test_osascript_volume_parsing();
    test_silence_gating_and_dsp();
    test_idle_auto_suspend_tracker();
    if (g_failed == 0) {
        std::cout << "[test] ALL WSM AUDIO TESTS PASSED!\n";
        return 0;
    }
    std::cerr << g_failed << " audio test check(s) failed.\n";
    return 1;
}
