#include "wsm/pro_audio_engine.hpp"

#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")

namespace wsm::services {

using Microsoft::WRL::ComPtr;

namespace {

constexpr GUID kProSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
constexpr GUID kProSubtypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

std::string wide_to_utf8_pro(const wchar_t* s) {
    if (!s || !*s) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide_pro(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

uint64_t qpc_now_ns() noexcept {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (freq.QuadPart <= 0) return 0;
    const uint64_t sec = static_cast<uint64_t>(now.QuadPart / freq.QuadPart);
    const uint64_t rem = static_cast<uint64_t>(now.QuadPart % freq.QuadPart);
    return sec * 1000000000ULL + (rem * 1000000000ULL) / static_cast<uint64_t>(freq.QuadPart);
}

bool waveformat_is_f32(const WAVEFORMATEX* fmt) noexcept {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) return true;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return (IsEqualGUID(ext->SubFormat, kProSubtypeIeeeFloat) != 0) && fmt->wBitsPerSample == 32;
    }
    return false;
}

bool waveformat_is_s16(const WAVEFORMATEX* fmt) noexcept {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16) return true;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return (IsEqualGUID(ext->SubFormat, kProSubtypePcm) != 0) && fmt->wBitsPerSample == 16;
    }
    return false;
}

// Clamps requested DAW buffer size to the driver's supported [min_p, max_p] range, aligned to fundamental_p.
uint32_t choose_audioclient3_period(uint32_t requested,
                                    uint32_t fundamental,
                                    uint32_t min_p,
                                    uint32_t max_p) noexcept {
    if (min_p == 0 || max_p < min_p) return requested;
    uint32_t clamped = std::clamp(requested, min_p, max_p);
    if (fundamental > 1) {
        const uint32_t rem = clamped % fundamental;
        if (rem != 0) {
            const uint32_t up = clamped + (fundamental - rem);
            clamped = (up <= max_p) ? up : (clamped - rem);
            if (clamped < min_p) clamped = min_p;
        }
    }
    return clamped;
}

} // namespace

struct ProAudioEngine::Impl {
    ProAudioConfig cfg{};
    HANDLE file_handle = INVALID_HANDLE_VALUE;
    HANDLE map_handle = nullptr;
    void* shm_base = nullptr;
    HANDLE stop_event = nullptr;
    HANDLE render_event = nullptr;

    std::atomic<bool> running{false};
    std::atomic<bool> stream_active{false};
    std::atomic<bool> suspend_requested{false};
    std::atomic<bool> muted{false};
    std::atomic<float> volume{1.0f};

    std::thread worker;
    mutable std::mutex tel_mu;
    ProAudioTelemetry tel{};

    bool map_shm(const std::string& path, std::string& err) {
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::u8path(path);
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);

        const std::wstring wpath = utf8_to_wide_pro(path);
        file_handle = CreateFileW(
            wpath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (file_handle == INVALID_HANDLE_VALUE) {
            err = "Could not open WSM Pro Audio shared-memory file: " + path;
            return false;
        }

        LARGE_INTEGER size{};
        size.QuadPart = static_cast<LONGLONG>(wsm::proto::kProAudioShmSize);
        if (!SetFilePointerEx(file_handle, size, nullptr, FILE_BEGIN) || !SetEndOfFile(file_handle)) {
            err = "Could not size WSM Pro Audio shared-memory file to 2 MiB.";
            CloseHandle(file_handle);
            file_handle = INVALID_HANDLE_VALUE;
            return false;
        }

        map_handle = CreateFileMappingW(
            file_handle,
            nullptr,
            PAGE_READWRITE,
            0,
            wsm::proto::kProAudioShmSize,
            nullptr
        );
        if (!map_handle) {
            err = "CreateFileMappingW failed for WSM Pro Audio ring.";
            CloseHandle(file_handle);
            file_handle = INVALID_HANDLE_VALUE;
            return false;
        }

        shm_base = MapViewOfFile(map_handle, FILE_MAP_ALL_ACCESS, 0, 0, wsm::proto::kProAudioShmSize);
        if (!shm_base) {
            err = "MapViewOfFile failed for WSM Pro Audio ring.";
            CloseHandle(map_handle);
            map_handle = nullptr;
            CloseHandle(file_handle);
            file_handle = INVALID_HANDLE_VALUE;
            return false;
        }

        wsm::proto::ProAudioRingView ring(shm_base);
        ring.init_host(cfg.sample_rate, cfg.channels, cfg.period_frames);
        return true;
    }

    void unmap_shm() {
        if (shm_base) {
            wsm::proto::ProAudioRingView ring(shm_base);
            if (ring.valid()) {
                ring.header()->config.flags.fetch_and(
                    ~(wsm::proto::kProAudioFlagHostReady | wsm::proto::kProAudioFlagHostRunning),
                    std::memory_order_release);
                ring.header()->pb_cons.host_stream_active.store(0u, std::memory_order_release);
            }
            UnmapViewOfFile(shm_base);
            shm_base = nullptr;
        }
        if (map_handle) { CloseHandle(map_handle); map_handle = nullptr; }
        if (file_handle != INVALID_HANDLE_VALUE) { CloseHandle(file_handle); file_handle = INVALID_HANDLE_VALUE; }
    }

    void run_thread() {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool com_owned = (com_hr == S_OK || com_hr == S_FALSE);

        // Elevate audio render thread to Windows MMCSS "Pro Audio" real-time priority.
        DWORD avrt_task_index = 0;
        HANDLE avrt_handle = nullptr;
        if (cfg.enable_avrt_pro_audio) {
            avrt_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &avrt_task_index);
            if (avrt_handle) {
                AvSetMmThreadPriority(avrt_handle, AVRT_PRIORITY_CRITICAL);
            }
        }
        {
            std::lock_guard<std::mutex> lk(tel_mu);
            tel.avrt_boosted = (avrt_handle != nullptr);
        }

        wsm::proto::ProAudioRingView ring(shm_base);
        const uint32_t ring_ch = ring.valid() ? ring.header()->config.channels : 2u;

        ComPtr<IMMDeviceEnumerator> enumerator;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));

        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient3> client3;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render_client;

        uint32_t endpoint_channels = 2;
        uint32_t endpoint_rate = cfg.sample_rate;
        uint32_t buffer_frames = 0;
        uint32_t actual_period = cfg.period_frames;
        bool endpoint_is_f32 = true;
        bool endpoint_is_s16 = false;
        bool using_client3 = false;

        auto close_client = [&]() {
            if (client && stream_active.load()) {
                client->Stop();
                client->Reset();
            }
            stream_active.store(false);
            if (ring.valid()) {
                ring.header()->pb_cons.host_stream_active.store(0u, std::memory_order_release);
                ring.header()->config.flags.fetch_and(~wsm::proto::kProAudioFlagHostRunning, std::memory_order_release);
            }
            render_client.Reset();
            client3.Reset();
            client.Reset();
            device.Reset();
        };

        auto open_client = [&]() -> bool {
            close_client();
            if (!enumerator) return false;
            if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) || !device) {
                return false;
            }

            std::string dev_name;
            ComPtr<IPropertyStore> props;
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                    dev_name = wide_to_utf8_pro(pv.pwszVal);
                }
                PropVariantClear(&pv);
            }

            // Prefer IAudioClient3::InitializeSharedAudioStream for minimum shared-mode hardware period (64-256 frames).
            HRESULT hr = device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                                          reinterpret_cast<void**>(client3.GetAddressOf()));
            if (SUCCEEDED(hr) && client3) {
                client = client3;
            } else {
                hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(client.GetAddressOf()));
                if (FAILED(hr) || !client) return false;
            }

            WAVEFORMATEX* mix_fmt = nullptr;
            if (FAILED(client->GetMixFormat(&mix_fmt)) || !mix_fmt) return false;

            endpoint_is_f32 = waveformat_is_f32(mix_fmt);
            endpoint_is_s16 = waveformat_is_s16(mix_fmt);
            endpoint_channels = mix_fmt->nChannels;
            endpoint_rate = mix_fmt->nSamplesPerSec;

            uint32_t def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
            bool initialized = false;
            using_client3 = false;

            if (client3 && (endpoint_is_f32 || endpoint_is_s16)) {
                if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mix_fmt, &def_p, &fund_p, &min_p, &max_p))) {
                    const uint32_t chosen = choose_audioclient3_period(cfg.period_frames, fund_p, min_p, max_p);
                    hr = client3->InitializeSharedAudioStream(
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                        chosen,
                        mix_fmt,
                        nullptr
                    );
                    if (SUCCEEDED(hr)) {
                        actual_period = chosen;
                        using_client3 = true;
                        initialized = true;
                    }
                }
            }

            if (!initialized) {
                // Re-activate clean IAudioClient and fall back to event-driven AUTOCONVERTPCM shared mode.
                client3.Reset();
                client.Reset();
                if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                            reinterpret_cast<void**>(client.GetAddressOf()))) || !client) {
                    CoTaskMemFree(mix_fmt);
                    return false;
                }
                WAVEFORMATEXTENSIBLE desired{};
                desired.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
                desired.Format.nChannels = static_cast<WORD>(ring_ch);
                desired.Format.nSamplesPerSec = cfg.sample_rate;
                desired.Format.wBitsPerSample = 32;
                desired.Format.nBlockAlign = static_cast<WORD>(ring_ch * sizeof(float));
                desired.Format.nAvgBytesPerSec = cfg.sample_rate * desired.Format.nBlockAlign;
                desired.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
                desired.Samples.wValidBitsPerSample = 32;
                constexpr DWORD kSpeakerFrontLeft = 0x1u;
                constexpr DWORD kSpeakerFrontRight = 0x2u;
                desired.dwChannelMask = kSpeakerFrontLeft | kSpeakerFrontRight;
                desired.SubFormat = kProSubtypeIeeeFloat;

                const REFERENCE_TIME dur = static_cast<REFERENCE_TIME>(cfg.period_frames) * 10000000LL / cfg.sample_rate;
                const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, std::max<REFERENCE_TIME>(dur, 100000),
                                        0, &desired.Format, nullptr);
                if (SUCCEEDED(hr)) {
                    endpoint_channels = ring_ch;
                    endpoint_rate = cfg.sample_rate;
                    endpoint_is_f32 = true;
                    endpoint_is_s16 = false;
                    actual_period = cfg.period_frames;
                    initialized = true;
                } else {
                    // Final fallback: raw mix format.
                    client.Reset();
                    if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                   reinterpret_cast<void**>(client.GetAddressOf()))) && client) {
                        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                200000, 0, mix_fmt, nullptr);
                        if (SUCCEEDED(hr) && (endpoint_is_f32 || endpoint_is_s16)) {
                            actual_period = cfg.period_frames;
                            initialized = true;
                        }
                    }
                }
            }
            CoTaskMemFree(mix_fmt);

            if (!initialized || FAILED(client->GetBufferSize(&buffer_frames)) || buffer_frames == 0) {
                close_client();
                return false;
            }
            if (FAILED(client->SetEventHandle(render_event)) ||
                FAILED(client->GetService(IID_PPV_ARGS(&render_client))) || !render_client) {
                close_client();
                return false;
            }

            {
                std::lock_guard<std::mutex> lk(tel_mu);
                tel.device_name = dev_name;
                tel.using_audioclient3 = using_client3;
                tel.sample_rate = endpoint_rate;
                tel.channels = endpoint_channels;
                tel.requested_period_frames = cfg.period_frames;
                tel.actual_period_frames = actual_period;
                tel.min_period_frames = min_p;
                tel.max_period_frames = max_p;
            }
            return true;
        };

        std::vector<float> scratch(static_cast<size_t>(wsm::proto::kProAudioRingFrames) * ring_ch, 0.0f);
        uint64_t total_clock_frames = 0;
        uint64_t idle_since_ms = 0;
        HANDLE waits[2] = {stop_event, render_event};

        while (running.load(std::memory_order_acquire)) {
            const bool guest_active = ring.valid() &&
                (ring.header()->pb_prod.guest_io_active.load(std::memory_order_acquire) != 0u ||
                 ring.playback_available_frames() > 0u);

            if (suspend_requested.exchange(false) || !guest_active) {
                if (stream_active.load()) {
                    const uint64_t now = GetTickCount64();
                    if (idle_since_ms == 0) idle_since_ms = now;
                    if (now - idle_since_ms >= cfg.idle_suspend_ms) {
                        close_client();
                        std::lock_guard<std::mutex> lk(tel_mu);
                        tel.stream_active = false;
                        ++tel.idle_suspends;
                    }
                }
                if (!stream_active.load()) {
                    // Low-overhead standby: wait 50 ms on stop_event; 0% audiodg.exe CPU usage.
                    if (WaitForSingleObject(stop_event, 50) == WAIT_OBJECT_0) break;
                    continue;
                }
            } else {
                idle_since_ms = 0;
            }

            if (!client && !open_client()) {
                if (WaitForSingleObject(stop_event, 250) == WAIT_OBJECT_0) break;
                continue;
            }

            if (!stream_active.load()) {
                if (FAILED(client->Start())) {
                    close_client();
                    continue;
                }
                stream_active.store(true);
                if (ring.valid()) {
                    ring.header()->pb_cons.host_stream_active.store(1u, std::memory_order_release);
                    ring.header()->config.flags.fetch_or(wsm::proto::kProAudioFlagHostRunning, std::memory_order_release);
                }
                std::lock_guard<std::mutex> lk(tel_mu);
                tel.stream_active = true;
            }

            const DWORD wres = WaitForMultipleObjects(2, waits, FALSE, 100);
            if (wres == WAIT_OBJECT_0) break; // stop_event signaled

            UINT32 padding = 0;
            HRESULT hr = client->GetCurrentPadding(&padding);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                close_client();
                std::lock_guard<std::mutex> lk(tel_mu);
                ++tel.device_recoveries;
                continue;
            }
            if (FAILED(hr) || padding >= buffer_frames) continue;

            const UINT32 avail = buffer_frames - padding;
            if (avail == 0) continue;

            BYTE* dst = nullptr;
            hr = render_client->GetBuffer(avail, &dst);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                close_client();
                std::lock_guard<std::mutex> lk(tel_mu);
                ++tel.device_recoveries;
                continue;
            }
            if (FAILED(hr) || !dst) continue;

            const uint32_t needed = std::min<uint32_t>(avail, wsm::proto::kProAudioRingFrames);
            const uint32_t got = ring.host_read_playback(scratch.data(), needed);
            const float gain = muted.load(std::memory_order_relaxed) ? 0.0f : volume.load(std::memory_order_relaxed);
            const bool silent = (got == 0) || !(gain > 0.0f) || is_pcm_silent(scratch.data(), got, static_cast<uint16_t>(ring_ch));

            DWORD rel_flags = 0;
            if (silent) {
                rel_flags = AUDCLNT_BUFFERFLAGS_SILENT;
            } else if (endpoint_is_f32) {
                convert_float_pcm_to_float(scratch.data(), static_cast<uint16_t>(ring_ch),
                                           reinterpret_cast<float*>(dst), static_cast<uint16_t>(endpoint_channels),
                                           needed, gain);
            } else if (endpoint_is_s16) {
                convert_float_pcm_to_s16(scratch.data(), static_cast<uint16_t>(ring_ch),
                                         reinterpret_cast<int16_t*>(dst), static_cast<uint16_t>(endpoint_channels),
                                         needed, gain);
            } else {
                rel_flags = AUDCLNT_BUFFERFLAGS_SILENT;
            }

            hr = render_client->ReleaseBuffer(needed, rel_flags);
            if (SUCCEEDED(hr)) {
                total_clock_frames += needed;
                ring.host_publish_clock(total_clock_frames, qpc_now_ns(), actual_period);
                std::lock_guard<std::mutex> lk(tel_mu);
                tel.frames_rendered += needed;
                tel.underruns = ring.header()->pb_cons.underruns.load(std::memory_order_relaxed);
            }
        }

        close_client();
        if (avrt_handle) AvRevertMmThreadCharacteristics(avrt_handle);
        if (com_owned) CoUninitialize();
    }
};

ProAudioEngine::ProAudioEngine() : impl_(std::make_unique<Impl>()) {}
ProAudioEngine::~ProAudioEngine() { stop(); }

bool ProAudioEngine::start(const ProAudioConfig& cfg, std::string& err) {
    if (impl_->running.load()) return true;
    impl_->cfg = cfg;
    impl_->cfg.sample_rate = wsm::proto::clamp_pro_audio_sample_rate(cfg.sample_rate);
    impl_->cfg.channels = wsm::proto::clamp_pro_audio_channels(cfg.channels);
    impl_->cfg.period_frames = wsm::proto::clamp_pro_audio_period(cfg.period_frames);

    if (impl_->cfg.shm_file_path.empty()) {
        err = "WSM Pro Audio shared-memory path is required.";
        return false;
    }
    if (!impl_->map_shm(impl_->cfg.shm_file_path, err)) return false;

    impl_->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl_->render_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!impl_->stop_event || !impl_->render_event) {
        err = "Failed to create WASAPI event handles.";
        stop();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(impl_->tel_mu);
        impl_->tel = {};
        impl_->tel.running = true;
        impl_->tel.shm_file_path = impl_->cfg.shm_file_path;
        impl_->tel.requested_period_frames = impl_->cfg.period_frames;
        impl_->tel.sample_rate = impl_->cfg.sample_rate;
        impl_->tel.channels = impl_->cfg.channels;
    }

    impl_->running.store(true, std::memory_order_release);
    impl_->worker = std::thread(&Impl::run_thread, impl_.get());
    return true;
}

void ProAudioEngine::stop() {
    if (impl_->running.exchange(false)) {
        if (impl_->stop_event) SetEvent(impl_->stop_event);
        if (impl_->worker.joinable()) impl_->worker.join();
    }
    if (impl_->render_event) { CloseHandle(impl_->render_event); impl_->render_event = nullptr; }
    if (impl_->stop_event) { CloseHandle(impl_->stop_event); impl_->stop_event = nullptr; }
    impl_->unmap_shm();
    std::lock_guard<std::mutex> lk(impl_->tel_mu);
    impl_->tel.running = false;
    impl_->tel.stream_active = false;
}

void ProAudioEngine::suspend() {
    impl_->suspend_requested.store(true, std::memory_order_release);
}

void ProAudioEngine::set_muted(bool muted) {
    impl_->muted.store(muted, std::memory_order_relaxed);
    if (impl_->shm_base) {
        wsm::proto::ProAudioRingView ring(impl_->shm_base);
        if (ring.valid()) {
            ring.header()->pb_cons.host_muted.store(muted ? 1u : 0u, std::memory_order_relaxed);
        }
    }
}

bool ProAudioEngine::is_muted() const noexcept { return impl_->muted.load(std::memory_order_relaxed); }

void ProAudioEngine::set_volume(float volume) {
    const float clamped = std::clamp(std::isfinite(volume) ? volume : 1.0f, 0.0f, 1.0f);
    impl_->volume.store(clamped, std::memory_order_relaxed);
    if (impl_->shm_base) {
        wsm::proto::ProAudioRingView ring(impl_->shm_base);
        if (ring.valid()) {
            ring.header()->pb_cons.host_volume_q16.store(
                static_cast<uint32_t>(std::lrintf(clamped * 65536.0f)),
                std::memory_order_relaxed);
        }
    }
}

float ProAudioEngine::volume() const noexcept { return impl_->volume.load(std::memory_order_relaxed); }
bool ProAudioEngine::is_running() const noexcept { return impl_->running.load(std::memory_order_acquire); }

ProAudioTelemetry ProAudioEngine::telemetry() const {
    std::lock_guard<std::mutex> lk(impl_->tel_mu);
    return impl_->tel;
}

std::string ProAudioEngine::shm_file_path() const {
    return impl_->cfg.shm_file_path;
}

} // namespace wsm::services
