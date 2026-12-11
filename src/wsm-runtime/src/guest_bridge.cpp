#include "wsm/guest_bridge.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cstring>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace wsm::runtime {

namespace {

bool recv_exact(SOCKET s, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    while (len > 0) {
        int n = recv(s, reinterpret_cast<char*>(p), static_cast<int>(len), 0);
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool send_exact(SOCKET s, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    while (len > 0) {
        int n = send(s, reinterpret_cast<const char*>(p), static_cast<int>(len), 0);
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

} // namespace

GuestBridge::GuestBridge(compositor::RootlessCompositor& compositor,
                         services::ClipboardBridge& clipboard,
                         services::WasapiAudioBridge& audio)
    : compositor_(compositor), clipboard_(clipboard), audio_(audio) {}

GuestBridge::~GuestBridge() {
    stop();
}

void GuestBridge::start(const std::string& host, uint16_t port) {
    if (running_.exchange(true)) return;
    host_ = host;
    port_ = port;
    thread_ = std::thread(&GuestBridge::io_loop, this);
}

void GuestBridge::stop() {
    if (!running_.exchange(false)) return;
    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (sock_ != INVALID_SOCKET) {
            closesocket(static_cast<SOCKET>(sock_));
            sock_ = INVALID_SOCKET;
        }
    }
    if (thread_.joinable()) thread_.join();
    connected_.store(false);
}

bool GuestBridge::send_frame(proto::Channel ch, proto::MsgType type, const void* payload, uint32_t size) {
    if (!connected_.load()) return false;
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (sock_ == INVALID_SOCKET) return false;

    proto::FrameHeader hdr{};
    hdr.channel = static_cast<uint16_t>(ch);
    hdr.type = static_cast<uint16_t>(type);
    hdr.seq = seq_.fetch_add(1);
    hdr.payload_size = size;

    SOCKET s = static_cast<SOCKET>(sock_);
    if (!send_exact(s, &hdr, sizeof(hdr))) return false;
    if (size > 0 && payload) {
        if (!send_exact(s, payload, size)) return false;
    }
    events_tx_.fetch_add(1);
    return true;
}

void GuestBridge::io_loop() {
    std::vector<uint8_t> payload;

    while (running_.load()) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            Sleep(500);
            continue;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_);
        inet_pton(AF_INET, host_.c_str(), &addr.sin_addr);

        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            Sleep(500);
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            sock_ = static_cast<uintptr_t>(s);
        }
        connected_.store(true);

        while (running_.load()) {
            proto::FrameHeader hdr{};
            if (!recv_exact(s, &hdr, sizeof(hdr))) break;
            if (!proto::validate_header(hdr)) break;

            payload.resize(hdr.payload_size);
            if (hdr.payload_size > 0 && !recv_exact(s, payload.data(), hdr.payload_size)) {
                break;
            }
            frames_rx_.fetch_add(1);

            auto msg_type = static_cast<proto::MsgType>(hdr.type);
            if (msg_type == proto::MsgType::WindowCreated || msg_type == proto::MsgType::WindowUpdated) {
                if (payload.size() >= sizeof(proto::WindowDescriptor)) {
                    proto::WindowDescriptor desc{};
                    std::memcpy(&desc, payload.data(), sizeof(desc));
                    size_t max_title = payload.size() - sizeof(desc);
                    size_t tlen = (desc.title_len < max_title) ? desc.title_len : max_title;
                    std::string title(reinterpret_cast<const char*>(payload.data() + sizeof(desc)), tlen);
                    compositor_.create_or_update_window(desc, title);
                }
            } else if (msg_type == proto::MsgType::WindowDestroyed) {
                if (payload.size() >= sizeof(uint64_t)) {
                    uint64_t wid = 0;
                    std::memcpy(&wid, payload.data(), sizeof(wid));
                    compositor_.destroy_window(wid);
                }
            } else if (msg_type == proto::MsgType::WindowFrame) {
                if (payload.size() > sizeof(proto::WindowFrameHeader)) {
                    proto::WindowFrameHeader fh{};
                    std::memcpy(&fh, payload.data(), sizeof(fh));
                    const uint8_t* pixels = payload.data() + sizeof(fh);
                    size_t avail = payload.size() - sizeof(fh);
                    size_t needed = static_cast<size_t>(fh.stride) * fh.height;
                    if (fh.pixel_format == 0 && needed > 0 && needed <= avail) {
                        compositor_.present_bgra_frame(fh.window_id, fh.width, fh.height, fh.stride, pixels,
                                                       fh.dirty_x, fh.dirty_y, fh.dirty_w, fh.dirty_h);
                    }
                }
            } else if (msg_type == proto::MsgType::ClipboardData) {
                if (!payload.empty()) {
                    std::string text(reinterpret_cast<const char*>(payload.data()), payload.size());
                    clipboard_.set_host_text(text);
                }
            } else if (msg_type == proto::MsgType::AudioPcmOut) {
                if (payload.size() > sizeof(proto::AudioPcmHeader)) {
                    proto::AudioPcmHeader ah{};
                    std::memcpy(&ah, payload.data(), sizeof(ah));
                    const float* samples = reinterpret_cast<const float*>(payload.data() + sizeof(ah));
                    size_t avail_bytes = payload.size() - sizeof(ah);
                    size_t needed_bytes = static_cast<size_t>(ah.frame_count) * ah.channels * sizeof(float);
                    if (ah.channels > 0 && needed_bytes > 0 && needed_bytes <= avail_bytes) {
                        if (!audio_.is_initialized()) {
                            audio_.initialize(ah.sample_rate ? ah.sample_rate : 48000, ah.channels);
                        }
                        audio_.write_float_pcm(samples, ah.frame_count, ah.channels);
                    }
                }
            }
        }

        connected_.store(false);
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            if (sock_ != INVALID_SOCKET) {
                closesocket(static_cast<SOCKET>(sock_));
                sock_ = INVALID_SOCKET;
            }
        }
    }
}

} // namespace wsm::runtime
