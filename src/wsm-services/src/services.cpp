#include "wsm/services.hpp"

#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

namespace wsm::services {

using Microsoft::WRL::ComPtr;

namespace {
std::string wide_to_utf8(const wchar_t* s) {
    if (!s || !*s) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}
} // namespace

// ============================================================================
// ClipboardBridge
// ============================================================================
// Windows' clipboard is open in one program at a time, and the program that just copied, Windows'
// clipboard history and clipboard managers all open it right after a change. One try lost the
// text in either direction ("can't copy-paste between Windows and WSM", issue #163): try for up
// to a second.
static bool open_clipboard_retry(HWND hwnd) {
    for (int i = 0; i < 40; ++i) {
        if (OpenClipboard(hwnd)) return true;
        Sleep(25);
    }
    return false;
}

struct ClipboardBridge::Impl {
    TextCallback on_change;
    std::atomic<bool> running{false};
    std::atomic<bool> suppress_next{false};
    HWND hwnd = nullptr;
    std::thread thread;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && msg == WM_CLIPBOARDUPDATE) {
            if (self->suppress_next.exchange(false)) return 0;
            if (self->on_change) {
                if (open_clipboard_retry(hwnd)) {
                    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
                    if (hData) {
                        auto* psz = static_cast<const wchar_t*>(GlobalLock(hData));
                        if (psz) {
                            std::string text = wide_to_utf8(psz);
                            GlobalUnlock(hData);
                            CloseClipboard();
                            self->on_change(text);
                            return 0;
                        }
                    }
                    CloseClipboard();
                }
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
};

ClipboardBridge::ClipboardBridge() : impl_(std::make_unique<Impl>()) {}
ClipboardBridge::~ClipboardBridge() { stop(); }

bool ClipboardBridge::start(TextCallback on_host_clipboard_change) {
    if (impl_->running.load()) return true;
    impl_->on_change = std::move(on_host_clipboard_change);
    std::atomic<bool> ready{false};

    impl_->thread = std::thread([this, &ready]() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = Impl::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WsmClipboardMonitorClass";
        RegisterClassExW(&wc);

        impl_->hwnd = CreateWindowExW(
            0, L"WsmClipboardMonitorClass", L"WsmClip", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr
        );
        SetWindowLongPtrW(impl_->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl_.get()));
        AddClipboardFormatListener(impl_->hwnd);
        impl_->running.store(true);
        ready.store(true);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (impl_->hwnd) {
            RemoveClipboardFormatListener(impl_->hwnd);
            DestroyWindow(impl_->hwnd);
            impl_->hwnd = nullptr;
        }
        impl_->running.store(false);
    });

    while (!ready.load()) Sleep(1);
    return true;
}

void ClipboardBridge::stop() {
    if (!impl_->running.load()) return;
    if (impl_->hwnd) PostMessageW(impl_->hwnd, WM_QUIT, 0, 0);
    if (impl_->thread.joinable()) impl_->thread.join();
}

bool ClipboardBridge::set_host_text(const std::string& utf8_text) {
    std::wstring w = utf8_to_wide(utf8_text);
    if (!open_clipboard_retry(impl_->hwnd)) return false;
    EmptyClipboard();
    size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) {
        CloseClipboard();
        return false;
    }
    void* dst = GlobalLock(hMem);
    std::memcpy(dst, w.c_str(), bytes);
    GlobalUnlock(hMem);
    impl_->suppress_next.store(true);
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        impl_->suppress_next.store(false);
        GlobalFree(hMem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

std::string ClipboardBridge::get_host_text() const {
    if (!open_clipboard_retry(nullptr)) return {};
    std::string res;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        auto* psz = static_cast<const wchar_t*>(GlobalLock(hData));
        if (psz) {
            res = wide_to_utf8(psz);
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    return res;
}

// ============================================================================
// WasapiAudioBridge & Host Endpoint Probing
// ============================================================================
namespace {

struct ScopedComInit {
    bool should_uninit = false;
    ScopedComInit() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        should_uninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() {
        if (should_uninit) CoUninitialize();
    }
};

std::string read_endpoint_friendly_name(IMMDevice* device) {
    if (!device) return {};
    ComPtr<IPropertyStore> props;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &props)) || !props) return {};
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::string name;
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        name = wide_to_utf8(pv.pwszVal);
    }
    PropVariantClear(&pv);
    return name;
}

// Well-known Windows audio GUIDs/PROPERTYKEYs defined inline to avoid INITGUID/ksguid.lib linkage issues on MSVC.
constexpr PROPERTYKEY kPkeyAudioEngineDeviceFormat = {
    {0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0
};
constexpr GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
constexpr GUID kSubtypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

void read_endpoint_device_format(IMMDevice* device, uint32_t& sample_rate, uint16_t& channels) {
    if (!device) return;
    ComPtr<IPropertyStore> props;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &props)) || !props) return;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(props->GetValue(kPkeyAudioEngineDeviceFormat, &pv)) &&
        pv.vt == VT_BLOB && pv.blob.cbSize >= sizeof(WAVEFORMATEX) && pv.blob.pBlobData) {
        WAVEFORMATEX wfx{};
        std::memcpy(&wfx, pv.blob.pBlobData, sizeof(wfx));
        sample_rate = wfx.nSamplesPerSec;
        channels = wfx.nChannels;
    }
    PropVariantClear(&pv);
}

bool is_float_waveformat(const WAVEFORMATEX* fmt) noexcept {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) return true;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return (IsEqualGUID(ext->SubFormat, kSubtypeIeeeFloat) != 0) && fmt->wBitsPerSample == 32;
    }
    return false;
}

bool is_s16_waveformat(const WAVEFORMATEX* fmt) noexcept {
    if (!fmt) return false;
    if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16) return true;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        return (IsEqualGUID(ext->SubFormat, kSubtypePcm) != 0) && fmt->wBitsPerSample == 16;
    }
    return false;
}

} // namespace

AudioEndpointInfo probe_audio_endpoints() {
    AudioEndpointInfo info{};
    ScopedComInit com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))) || !enumerator) {
        return info;
    }

    ComPtr<IMMDevice> render_dev;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &render_dev)) && render_dev) {
        info.has_output = true;
        info.output_device_name = read_endpoint_friendly_name(render_dev.Get());
        read_endpoint_device_format(render_dev.Get(), info.output_sample_rate, info.output_channels);
    }

    ComPtr<IMMDevice> capture_dev;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &capture_dev)) && capture_dev) {
        info.has_input = true;
        info.input_device_name = read_endpoint_friendly_name(capture_dev.Get());
    }
    return info;
}

struct WasapiAudioBridge::Impl {
    std::atomic<bool> initialized{false};
    std::atomic<bool> stream_active{false};
    std::atomic<bool> muted{false};
    std::atomic<float> volume{1.0f};

    bool com_inited = false;
    DWORD com_thread_id = 0;

    uint32_t requested_sample_rate = 48000;
    uint16_t requested_channels = 2;
    uint32_t buffer_ms = 20;

    uint32_t sample_rate = 48000;
    uint16_t channels = 2;
    uint32_t buffer_frames = 0;
    bool endpoint_is_float = true;
    bool endpoint_is_s16 = false;
    std::string device_name;

    AudioIdleTracker idle_tracker{500, true};
    uint64_t frames_written = 0;
    uint64_t frames_dropped = 0;
    uint64_t silent_frames_skipped = 0;
    uint64_t device_recoveries = 0;
    uint64_t idle_suspends = 0;

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> audio_client;
    ComPtr<IAudioRenderClient> render_client;
    std::mutex mutex;

    void stop_stream_locked() {
        if (audio_client && stream_active.load()) {
            audio_client->Stop();
            audio_client->Reset();
        }
        stream_active.store(false);
        idle_tracker.force_suspend();
    }

    void release_endpoint_locked() {
        stop_stream_locked();
        render_client.Reset();
        audio_client.Reset();
        device.Reset();
        buffer_frames = 0;
    }

    bool open_default_endpoint_locked() {
        release_endpoint_locked();

        if (!enumerator) {
            HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                          IID_PPV_ARGS(&enumerator));
            if (FAILED(hr)) return false;
        }

        HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr) || !device) return false;

        device_name = read_endpoint_friendly_name(device.Get());

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(audio_client.GetAddressOf()));
        if (FAILED(hr) || !audio_client) return false;

        const uint32_t clamped_ms = std::clamp<uint32_t>(buffer_ms, 10, 100);
        const REFERENCE_TIME duration = static_cast<REFERENCE_TIME>(clamped_ms) * 10000;

        // First try requesting IEEE Float32 at the caller's native sample rate and channel count
        // (48 kHz stereo matches macOS CoreAudio) with WASAPI AUTOCONVERTPCM so the Windows Audio
        // Engine handles any endpoint rate/channel difference without extra host buffers or copies.
        WAVEFORMATEXTENSIBLE desired{};
        desired.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        desired.Format.nChannels = requested_channels;
        desired.Format.nSamplesPerSec = requested_sample_rate;
        desired.Format.wBitsPerSample = 32;
        desired.Format.nBlockAlign = static_cast<WORD>(requested_channels * sizeof(float));
        desired.Format.nAvgBytesPerSec = requested_sample_rate * desired.Format.nBlockAlign;
        desired.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        desired.Samples.wValidBitsPerSample = 32;
        constexpr DWORD kSpeakerFrontLeft = 0x1u;
        constexpr DWORD kSpeakerFrontRight = 0x2u;
        constexpr DWORD kSpeakerFrontCenter = 0x4u;
        desired.dwChannelMask = (requested_channels == 1)
            ? kSpeakerFrontCenter
            : (kSpeakerFrontLeft | kSpeakerFrontRight);
        desired.SubFormat = kSubtypeIeeeFloat;

        const DWORD auto_flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        hr = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED, auto_flags, duration, 0,
                                      &desired.Format, nullptr);
        if (SUCCEEDED(hr)) {
            sample_rate = requested_sample_rate;
            channels = requested_channels;
            endpoint_is_float = true;
            endpoint_is_s16 = false;
        } else {
            // Fallback: re-activate a clean IAudioClient and use the endpoint's native mix format
            // with safe channel/sample conversion in write_float_pcm().
            audio_client.Reset();
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(audio_client.GetAddressOf()));
            if (FAILED(hr) || !audio_client) return false;

            WAVEFORMATEX* mix_fmt = nullptr;
            hr = audio_client->GetMixFormat(&mix_fmt);
            if (FAILED(hr) || !mix_fmt) return false;

            endpoint_is_float = is_float_waveformat(mix_fmt);
            endpoint_is_s16 = is_s16_waveformat(mix_fmt);
            sample_rate = mix_fmt->nSamplesPerSec;
            channels = mix_fmt->nChannels;

            hr = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, duration, 0, mix_fmt, nullptr);
            CoTaskMemFree(mix_fmt);
            if (FAILED(hr)) return false;
            if (!endpoint_is_float && !endpoint_is_s16) return false;
        }

        if (FAILED(audio_client->GetBufferSize(&buffer_frames)) || buffer_frames == 0) return false;
        hr = audio_client->GetService(IID_PPV_ARGS(&render_client));
        if (FAILED(hr) || !render_client) return false;

        // Lazy start: keep IAudioClient stopped until non-silent audio actually arrives so idle
        // overhead on Windows Audio Engine (audiodg.exe) is zero.
        stream_active.store(false);
        idle_tracker.force_suspend();
        return true;
    }
};

WasapiAudioBridge::WasapiAudioBridge() : impl_(std::make_unique<Impl>()) {}
WasapiAudioBridge::~WasapiAudioBridge() { shutdown(); }

bool WasapiAudioBridge::initialize(uint32_t sample_rate,
                                   uint16_t channels,
                                   uint32_t buffer_ms,
                                   uint32_t idle_suspend_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->initialized.load()) return true;

    impl_->requested_sample_rate = (sample_rate >= 8000 && sample_rate <= 192000) ? sample_rate : 48000;
    impl_->requested_channels = (channels >= 1 && channels <= 8) ? channels : 2;
    impl_->buffer_ms = std::clamp<uint32_t>(buffer_ms, 10, 100);
    impl_->idle_tracker.set_idle_suspend_ms(idle_suspend_ms);

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (com_hr == S_OK || com_hr == S_FALSE) {
        impl_->com_inited = true;
        impl_->com_thread_id = GetCurrentThreadId();
    }

    if (!impl_->open_default_endpoint_locked()) {
        impl_->release_endpoint_locked();
        impl_->enumerator.Reset();
        if (impl_->com_inited && impl_->com_thread_id == GetCurrentThreadId()) {
            CoUninitialize();
            impl_->com_inited = false;
            impl_->com_thread_id = 0;
        }
        return false;
    }

    impl_->initialized.store(true);
    return true;
}

void WasapiAudioBridge::shutdown() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->release_endpoint_locked();
    impl_->enumerator.Reset();
    if (impl_->com_inited && impl_->com_thread_id == GetCurrentThreadId()) {
        CoUninitialize();
        impl_->com_inited = false;
        impl_->com_thread_id = 0;
    }
    impl_->initialized.store(false);
}

void WasapiAudioBridge::suspend() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->stream_active.load()) {
        impl_->stop_stream_locked();
        ++impl_->idle_suspends;
    }
}

void WasapiAudioBridge::tick_idle() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized.load() || !impl_->stream_active.load()) return;
    if (impl_->idle_tracker.check_idle_timeout(GetTickCount64())) {
        impl_->stop_stream_locked();
        ++impl_->idle_suspends;
    }
}

void WasapiAudioBridge::set_muted(bool muted) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->muted.store(muted);
    if (muted && impl_->stream_active.load()) {
        impl_->stop_stream_locked();
        ++impl_->idle_suspends;
    }
}

bool WasapiAudioBridge::is_muted() const noexcept {
    return impl_->muted.load();
}

void WasapiAudioBridge::set_volume(float volume) {
    const float clamped = std::clamp(std::isfinite(volume) ? volume : 1.0f, 0.0f, 1.0f);
    impl_->volume.store(clamped);
}

float WasapiAudioBridge::volume() const noexcept {
    return impl_->volume.load();
}

bool WasapiAudioBridge::write_float_pcm(const float* interleaved_samples,
                                        uint32_t frame_count,
                                        uint16_t src_channels) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized.load() || !interleaved_samples || frame_count == 0) return false;

    const uint16_t in_ch = (src_channels > 0) ? src_channels : impl_->requested_channels;
    const bool muted = impl_->muted.load() || (impl_->volume.load() <= 0.0f);
    const bool silent = muted || is_pcm_silent(interleaved_samples, frame_count, in_ch);
    const auto action = impl_->idle_tracker.on_chunk(silent, GetTickCount64(), muted);

    if (action == AudioIdleTracker::Action::SkipSilent) {
        impl_->silent_frames_skipped += frame_count;
        return true;
    }
    if (action == AudioIdleTracker::Action::SuspendStream) {
        impl_->stop_stream_locked();
        ++impl_->idle_suspends;
        impl_->silent_frames_skipped += frame_count;
        return true;
    }

    auto try_submit = [&](bool start_first) -> HRESULT {
        if (!impl_->audio_client || !impl_->render_client) return AUDCLNT_E_DEVICE_INVALIDATED;
        if (start_first || !impl_->stream_active.load()) {
            HRESULT shr = impl_->audio_client->Start();
            if (FAILED(shr)) return shr;
            impl_->stream_active.store(true);
        }

        UINT32 padding = 0;
        HRESULT hr = impl_->audio_client->GetCurrentPadding(&padding);
        if (FAILED(hr)) return hr;
        if (padding >= impl_->buffer_frames) {
            impl_->frames_dropped += frame_count;
            return S_FALSE;
        }

        const UINT32 avail = impl_->buffer_frames - padding;
        const UINT32 to_write = (frame_count < avail) ? frame_count : avail;
        if (to_write < frame_count) {
            impl_->frames_dropped += (frame_count - to_write);
        }

        BYTE* dst = nullptr;
        hr = impl_->render_client->GetBuffer(to_write, &dst);
        if (FAILED(hr) || !dst) return hr;

        DWORD release_flags = 0;
        if (silent) {
            release_flags = AUDCLNT_BUFFERFLAGS_SILENT;
        } else if (impl_->endpoint_is_float) {
            convert_float_pcm_to_float(interleaved_samples, in_ch,
                                       reinterpret_cast<float*>(dst), impl_->channels,
                                       to_write, impl_->volume.load());
        } else if (impl_->endpoint_is_s16) {
            convert_float_pcm_to_s16(interleaved_samples, in_ch,
                                     reinterpret_cast<int16_t*>(dst), impl_->channels,
                                     to_write, impl_->volume.load());
        } else {
            release_flags = AUDCLNT_BUFFERFLAGS_SILENT;
        }

        hr = impl_->render_client->ReleaseBuffer(to_write, release_flags);
        if (SUCCEEDED(hr)) impl_->frames_written += to_write;
        return hr;
    };

    const bool need_start = (action == AudioIdleTracker::Action::StartStream);
    HRESULT hr = try_submit(need_start);
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
        // Hot-switched output device (headphones plugged in, Bluetooth/USB DAC changed):
        // re-acquire the new default endpoint seamlessly and retry once.
        if (impl_->open_default_endpoint_locked()) {
            ++impl_->device_recoveries;
            hr = try_submit(true);
        }
    }
    return SUCCEEDED(hr);
}

std::string WasapiAudioBridge::device_name() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->device_name;
}

bool WasapiAudioBridge::is_initialized() const noexcept {
    return impl_->initialized.load();
}

bool WasapiAudioBridge::is_stream_active() const noexcept {
    return impl_->stream_active.load();
}

AudioStats WasapiAudioBridge::stats() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    AudioStats s{};
    s.frames_written = impl_->frames_written;
    s.frames_dropped = impl_->frames_dropped;
    s.silent_frames_skipped = impl_->silent_frames_skipped;
    s.device_recoveries = impl_->device_recoveries;
    s.idle_suspends = impl_->idle_suspends;
    s.sample_rate = impl_->sample_rate;
    s.channels = impl_->channels;
    s.buffer_frames = impl_->buffer_frames;
    s.stream_active = impl_->stream_active.load();
    s.muted = impl_->muted.load();
    s.volume = impl_->volume.load();
    return s;
}

// ============================================================================
// SharedFolderManager
// ============================================================================
bool SharedFolderManager::add_mapping(const SharedFolderMapping& mapping, std::string& err) {
    if (mapping.id.empty() || mapping.host_path.empty()) {
        err = "Mapping id and host_path are required.";
        return false;
    }
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(mapping.host_path, ec);
    if (ec) {
        err = "Invalid host_path: " + ec.message();
        return false;
    }
    // Security rule: never allow mapping the entire system drive root
    std::string s = canon.string();
    if (s == "C:\\" || s == "c:\\") {
        err = "Mapping the entire C:\\ system drive is disallowed by WSM security policy.";
        return false;
    }
    for (const auto& m : mappings_) {
        if (m.id == mapping.id) {
            err = "Duplicate mapping id: " + mapping.id;
            return false;
        }
    }
    SharedFolderMapping clean = mapping;
    clean.host_path = s;
    mappings_.push_back(std::move(clean));
    return true;
}

bool SharedFolderManager::remove_mapping(const std::string& id) {
    for (auto it = mappings_.begin(); it != mappings_.end(); ++it) {
        if (it->id == id) {
            mappings_.erase(it);
            return true;
        }
    }
    return false;
}

std::vector<SharedFolderMapping> SharedFolderManager::list() const { return mappings_; }

bool SharedFolderManager::resolve_safe_host_path(const std::string& mapping_id,
                                                 const std::string& rel_path,
                                                 std::string& out_path) const {
    for (const auto& m : mappings_) {
        if (m.id != mapping_id) continue;
        std::error_code ec;
        auto base = std::filesystem::weakly_canonical(m.host_path, ec);
        if (ec) return false;
        auto combined = std::filesystem::weakly_canonical(base / rel_path, ec);
        if (ec) return false;
        std::string b = base.string();
        std::string c = combined.string();
        if (c.size() >= b.size() && c.compare(0, b.size(), b) == 0) {
            out_path = c;
            return true;
        }
        return false; // Path traversal blocked
    }
    return false;
}

} // namespace wsm::services
