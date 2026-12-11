#include "wsm/child_processes.hpp"
#include "wsm/tray_icon.hpp"
#include "wsm/process_identity.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/compositor.hpp"
#include "wsm/services.hpp"
#include "wsm/pro_audio_engine.hpp"
#include "wsm/audio_config.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/protocol.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/webdav_server.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"
#include "wsm/app_installer.hpp"
#include "wsm/diagnostic_output.hpp"
#include "wsm/reims_registry.hpp"
#include "wsm/usb_bridge.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/runtime_idle.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/updater.hpp"
#include "wsm/version.hpp"
#include "wsm/vm_guest_detect.hpp"
#include "wsm/macos27.hpp"
#include "wsm/macos27_build_runner.hpp"
#include "wsm/setup_messages.hpp"
#include "wsm/graphics_fallback.hpp"
#include <shobjidl.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include <intrin.h>
#include <cstring>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <cctype>
#include <random>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")

namespace {

// Settings > macOS 27: whether this runtime is macOS 27 with macOS 26 still on its disk, and the
// removal of 26 (macos27.hpp). One job at a time; its last result is kept in
// runtime\config\macos27.json so Settings shows it after a restart of WSM too.
struct Macos27Job {
    std::mutex m;
    bool busy = false;
    std::string phase;   // "checking" or "removing" while busy
};
Macos27Job& macos27_job() { static Macos27Job j; return j; }
std::string json_escape_str(const std::string& s);

std::string macos27_report_json(bool is27, const std::string& version, const wsm::runtime::Remove26Report& r,
                                bool applied, bool recovery_file) {
    std::ostringstream o;
    o << "{\"checked\":true,\"macos27\":" << (is27 ? "true" : "false")
      << ",\"version\":\"" << json_escape_str(version) << "\""
      << ",\"has26\":" << (is27 && r.ok && !r.nothing && !applied ? "true" : "false")
      << ",\"frees_mb\":" << r.frees_mb
      << ",\"removed\":" << (applied && r.ok && !r.nothing ? "true" : "false")
      << ",\"recovery_kept\":" << (r.recovery_kept ? "true" : "false")
      << ",\"recovery_file\":" << (recovery_file ? "true" : "false")
      << ",\"error\":\"" << json_escape_str(r.error) << "\"}";
    return o.str();
}

std::string read_file_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string read_full_http_request(SOCKET client) {
    DWORD timeout_ms = 2000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    std::string req;
    char buf[4096];
    size_t header_end = std::string::npos;
    size_t content_length = 0;

    while (req.size() < 262144) {
        int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));

        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                // Case-insensitive search for Content-Length
                std::string lower = req.substr(0, header_end);
                for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                auto cl_pos = lower.find("content-length:");
                if (cl_pos != std::string::npos) {
                    size_t val_start = cl_pos + 15;
                    while (val_start < lower.size() && (lower[val_start] == ' ' || lower[val_start] == '\t')) ++val_start;
                    content_length = static_cast<size_t>(std::strtoull(lower.c_str() + val_start, nullptr, 10));
                }
            }
        }
        if (header_end != std::string::npos) {
            size_t body_have = req.size() - (header_end + 4);
            if (body_have >= content_length) break;
        }
    }
    return req;
}

std::string pick_macos_file_dialog() {
    std::string out;
    // Run GetOpenFileNameW on a dedicated STA thread so it never deadlocks wsmd's MTA thread
    std::thread sta_dlg([&]() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t file_buf[MAX_PATH * 4] = {};
        HWND owner = FindWindowW(L"WsmNativeManagerWindow", nullptr);
        if (owner) SetForegroundWindow(owner);
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = owner;
        ofn.lpstrFilter = L"macOS Apps & Installers (*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg)\0*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = MAX_PATH * 4;
        ofn.lpstrTitle = L"Select a macOS Application (.dmg, .pkg, .zip)";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            int len = WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, nullptr, 0, nullptr, nullptr);
            if (len > 1) {
                out.resize(static_cast<size_t>(len - 1));
                WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, out.data(), len, nullptr, nullptr);
            }
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    sta_dlg.join();
    return out;
}

std::string extract_http_body(const std::string& req) {
    auto pos = req.find("\r\n\r\n");
    if (pos == std::string::npos) return {};
    return req.substr(pos + 4);
}

std::string pick_storage_folder() {
    std::string result;
    std::thread dialog([&] {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* picker = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
            picker->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
            picker->SetTitle(L"Choose a drive or folder for the macOS runtime");
            if (SUCCEEDED(picker->Show(FindWindowW(L"WsmNativeManagerWindow", nullptr)))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(picker->GetResult(&item))) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                        const int count = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                        std::vector<char> utf8(count);
                        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8.data(), count, nullptr, nullptr);
                        result = utf8.data(); CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            picker->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    });
    dialog.join(); return result;
}

// Setup > "Use an installer I already have…" (#191): a macOS-*-offline-installer.img made by
// WSM or reims-ctl earlier, on this PC or another one.
std::string pick_installer_file() {
    std::string result;
    std::thread dialog([&] {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* picker = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
            const COMDLG_FILTERSPEC types[] = {{L"macOS offline installer (*-offline-installer.img)", L"*-offline-installer.img"},
                                               {L"Disk images (*.img)", L"*.img"}};
            picker->SetFileTypes(2, types);
            picker->SetOptions(FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_NOCHANGEDIR);
            picker->SetTitle(L"Choose a macOS offline installer");
            if (SUCCEEDED(picker->Show(FindWindowW(L"WsmNativeManagerWindow", nullptr)))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(picker->GetResult(&item))) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                        const int count = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                        std::vector<char> utf8(count);
                        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8.data(), count, nullptr, nullptr);
                        result = utf8.data(); CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            picker->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    });
    dialog.join(); return result;
}

std::atomic<bool> g_running{true};

BOOL WINAPI console_ctrl_handler(DWORD) {
    g_running.store(false);
    return TRUE;
}

// wsmd.exe started by itself from Explorer: an old taskbar pin of a Mac window (before those windows carried
// a relaunch command) or a double click. Its console window must not stay on screen (#202). When the service
// already runs, show WSM instead and end; otherwise hide the console and run as usual. Started from a
// terminal (more than one process on the console) or by WSM's launchers (no visible console), nothing changes.
bool started_alone_from_explorer() {
    HWND console = GetConsoleWindow();
    DWORD ids[4]{};
    return console && IsWindowVisible(console) && GetConsoleProcessList(ids, 4) == 1;
}

bool service_already_listening() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(17421);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    const bool up = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    closesocket(s);
    return up;
}

std::string http_response(int code, const std::string& status, const std::string& body,
                          const std::string& content_type = "application/json") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
        << "Access-Control-Allow-Headers: Content-Type\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    return oss.str();
}

std::string url_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) { out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16))); i += 2; }
        else if (s[i] == '+') out.push_back(' ');
        else out.push_back(s[i]);
    }
    return out;
}

// The app's icon as PNG: the PNG payload stored inside the .ico written at import time.
std::string icon_png_cached(const std::string& root, const wsm::runtime::AppBundleInfo& info) {
    std::string ico = root + "\\runtime\\apps\\icons\\" + info.id + ".ico";
    if (!std::filesystem::exists(ico) && !info.icon_path.empty())
        wsm::runtime::convert_icns_to_ico(info.icon_path, ico);
    std::ifstream f(ico, std::ios::binary);
    if (!f) return {};
    std::string d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto p = d.find("\x89PNG");
    return p == std::string::npos ? std::string{} : d.substr(p);
}

// Collects logs to the actual Desktop (which can be redirected to OneDrive), with fallbacks.
bool export_diagnostics(const std::string& root, std::string& out_path) {
    namespace fs = std::filesystem;
    char user[256] = {}; DWORD n = sizeof(user); GetUserNameA(user, &n);
    char prof[MAX_PATH] = {}; GetEnvironmentVariableA("USERPROFILE", prof, MAX_PATH);
    auto redact = [&](std::string s) {
        for (const std::string& needle : {std::string(prof), std::string(user)}) {
            if (needle.size() < 2) continue;
            for (size_t p; (p = s.find(needle)) != std::string::npos;) s.replace(p, needle.size(), "<redacted>");
        }
        return s;
    };
    auto tail = [](const fs::path& p, size_t max) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return std::string("(missing)\n");
        std::string d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return d.size() > max ? d.substr(d.size() - max) : d;
    };
    std::ostringstream r;
    r << "WSM diagnostic report\n\n";
    r << "Daemon build: " << wsm::kWsmVersion << " / desktop-recovery / paced-input / system-apps (" << __DATE__ << " " << __TIME__ << ")\n";
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
    r << "Host RAM: " << (ms.ullTotalPhys >> 20) << " MiB total, " << (ms.ullAvailPhys >> 20) << " MiB free\n";
    r << "Host commit: " << (ms.ullAvailPageFile >> 20) << " MiB available, " << (ms.ullTotalPageFile >> 20) << " MiB limit\n";
    {
        // CPU vendor/model: AMD hosts and older Intel CPUs boot macOS differently (issue #138
        // had no way to tell which one it was).
        int regs[4]{}; char vendor[13]{}; char brand[49]{};
        __cpuid(regs, 0);
        std::memcpy(vendor, &regs[1], 4); std::memcpy(vendor + 4, &regs[3], 4); std::memcpy(vendor + 8, &regs[2], 4);
        __cpuid(regs, 0x80000000);
        if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
            for (int i = 0; i < 3; ++i) { __cpuid(regs, 0x80000002 + i); std::memcpy(brand + i * 16, regs, 16); }
        SYSTEM_INFO si{}; GetNativeSystemInfo(&si);
        r << "Host CPU: " << vendor << " / " << brand << " / " << si.dwNumberOfProcessors << " logical processors\n";
        const std::string outer_vm = wsm::runtime::windows_vm_product();
        r << "Windows in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
        r << "Mouse: primary button " << (GetSystemMetrics(SM_SWAPBUTTON) ? "right (swapped)" : "left")
          << ", " << GetSystemMetrics(SM_CMOUSEBUTTONS) << " buttons\n";
        std::error_code qec;
        const fs::path qexe = fs::path(root) / "runtime" / "reims-ctl" / "qemu" / "current" / "bin" / "qemu-system-x86_64.exe";
        const auto qsize = fs::file_size(qexe, qec);
        r << "QEMU: " << (qec ? std::string("(missing)") : std::to_string(qsize) + " bytes") << "\n";
        const auto aep = wsm::services::probe_audio_endpoints();
        r << "Host audio output: " << (aep.has_output ? aep.output_device_name : "(none)");
        if (aep.output_sample_rate > 0) r << " (" << aep.output_sample_rate << " Hz, " << aep.output_channels << " ch)";
        r << "\nHost audio input: " << (aep.has_input ? aep.input_device_name : "(none)") << "\n";
    }
    fs::path vmdir = fs::path(root) / "runtime" / "reims-ctl" / "vms" / "wsm-default";
    r << "\n== vm.toml ==\n" << tail(vmdir / "vm.toml", 8192);
    r << "\n== audio.json ==\n" << tail(fs::path(root) / "runtime" / "config" / "audio.json", 1024);
    r << "\n== runtime log (tail) ==\n" << tail(vmdir / "logs" / "qemu.log", 64 * 1024);
    r << "\n== setup log (tail) ==\n" << tail(fs::path(root) / "logs" / "provision.log", 64 * 1024);
    r << "\n== daemon runtime log (tail) ==\n" << tail(fs::path(root) / "logs" / "wsm-default-qemu.log", 32 * 1024);
    r << "\n== serial (tail) ==\n" << tail(fs::path(root) / "logs" / "wsm-default-serial.log", 16 * 1024);
    r << "\n== apps.json ==\n" << tail(fs::path(root) / "runtime" / "config" / "apps.json", 32 * 1024);
    char stamp[32]; SYSTEMTIME st; GetLocalTime(&st);
    snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d-%03d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::vector<fs::path> locations;
    PWSTR desktop = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) && desktop) locations.emplace_back(desktop);
    CoTaskMemFree(desktop);
    std::error_code ec;
    const fs::path logs = fs::path(root) / "logs";
    fs::create_directories(logs, ec);
    locations.push_back(logs);
    wchar_t temp[MAX_PATH]{};
    DWORD temp_len = GetTempPathW(MAX_PATH, temp);
    if (temp_len > 0 && temp_len < MAX_PATH) locations.emplace_back(temp);
    const bool saved = wsm::runtime::write_diagnostic_report(locations, std::string("WSM-diagnostics-") + stamp + ".txt", redact(r.str()), out_path);
    if (saved) {
        for (const char* screen : {"installer-error-screen", "last-installer-screen", "last-account-screen", "last-signin-screen"}) {
            std::vector<uint8_t> bmp;
            if (!wsm::core::ppm_file_to_bmp_bytes((logs / (std::string(screen) + ".ppm")).string(), bmp)) continue;
            fs::path image(out_path); image.replace_extension(std::string(".") + screen + ".bmp");
            std::ofstream output(image, std::ios::binary);
            output.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
            if (output) std::ofstream(out_path, std::ios::app) << "\nSaved setup failure image: " << image.filename().string() << "\n";
        }
    }
    return saved;
}

// The macOS runtime must stay invisible: any top-level window owned by a QEMU process is hidden.
void hide_runtime_windows_once() {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
    if (snap == INVALID_HANDLE_VALUE) return;
    if (Process32FirstW(snap, &pe)) do {
        if (_wcsicmp(pe.szExeFile, L"qemu-system-x86_64.exe") == 0) pids.push_back(pe.th32ProcessID);
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    if (pids.empty()) return;
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto* v = reinterpret_cast<std::vector<DWORD>*>(l);
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
        // SW_HIDE would stall reims-vgpu's swapchain and freeze the guest's display, so the window
        // stays rendered but off-screen, out of the taskbar and Alt+Tab, and click-through.
        for (DWORD p : *v) if (p == pid) {
            wchar_t cls[64]{}; GetClassNameW(h, cls, 64);
            if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0) continue;
            RECT r{}; GetWindowRect(h, &r);
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) && r.left <= -30000) continue;  // already parked
            ex = (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW;
            SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
            SetWindowPos(h, HWND_BOTTOM, -32000, -32000, r.right - r.left, r.bottom - r.top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&pids));
}

std::string json_escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

struct ProvisionState {
    std::mutex mutex;
    bool running = false;
    std::string stage = "idle";
    int percent = 0;
    int exit_code = 0;
    HANDLE proc = nullptr;
    std::vector<std::string> logs;

    void append_log(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        logs.push_back(line);
        if (logs.size() > 250) logs.erase(logs.begin());

        // Infer real progress stage from reims-ctl / deploy-agent output
        if (line.find("download") != std::string::npos || line.find("Download") != std::string::npos || line.find("Fetching") != std::string::npos) {
            stage = "Downloading macOS installer from Apple...";
            if (percent < 35) percent = 35;
        } else if (line.find("OpenCore") != std::string::npos || line.find("opencore") != std::string::npos) {
            stage = "Configuring OpenCore & reims-vgpu Metal drivers...";
            if (percent < 65) percent = 65;
        } else if (line.find("disk") != std::string::npos || line.find("qcow2") != std::string::npos || line.find("Creating") != std::string::npos) {
            stage = "Allocating APFS virtual disk on " + wsm::core::resolve_wsm_root() + "...";
            if (percent < 80) percent = 80;
        } else if (line.find("Starting") != std::string::npos || line.find("QEMU") != std::string::npos) {
            stage = "Booting WHPX macOS environment...";
            if (percent < 92) percent = 92;
        } else if (line.find("Guest agent deployed") != std::string::npos) {
            stage = "WSM Guest Agent installed and running";
            percent = 100;
        }
    }

    bool start_command(const std::string& cmdline, const std::string& initial_stage) {
        std::lock_guard<std::mutex> lock(mutex);
        if (running) return false;
        logs.clear();
        running = true;
        stage = initial_stage;
        percent = 10;
        exit_code = 0;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            running = false;
            stage = "Failed to create output pipe";
            return false;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        SetEnvironmentVariableA("XDG_DATA_HOME", (wsm::core::resolve_wsm_root() + "\\runtime").c_str());
        SetEnvironmentVariableA("XDG_CACHE_HOME", (wsm::core::resolve_wsm_root() + "\\cache").c_str());

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
        PROCESS_INFORMATION pi{};

        std::string mutable_cmd = cmdline;
        BOOL ok = wsm::runtime::create_owned_process_a(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, (wsm::core::resolve_wsm_root() + "\\runtime").c_str(), &si, &pi);
        CloseHandle(hWrite);
        if (!ok) {
            CloseHandle(hRead);
            running = false;
            stage = "Failed to launch provisioning process";
            return false;
        }
        CloseHandle(pi.hThread);
        proc = pi.hProcess;

        std::thread([this, hRead, hProc = pi.hProcess]() {
            char buf[512];
            DWORD read = 0;
            std::string partial;
            while (ReadFile(hRead, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
                buf[read] = '\0';
                partial += buf;
                size_t pos = 0;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!line.empty()) append_log(line);
                    partial.erase(0, pos + 1);
                }
            }
            if (!partial.empty()) append_log(partial);
            CloseHandle(hRead);

            WaitForSingleObject(hProc, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(hProc, &code);
            CloseHandle(hProc);

            std::lock_guard<std::mutex> lk(mutex);
            proc = nullptr;
            exit_code = static_cast<int>(code);
            running = false;
            if (code == 0) {
                percent = 100;
                stage = "Completed successfully";
            } else {
                stage = "Exited with code " + std::to_string(code);
            }
        }).detach();
        return true;
    }

    void cancel() {
        std::lock_guard<std::mutex> lock(mutex);
        if (proc) {
            TerminateProcess(proc, 1);
        }
    }

    std::string to_json() {
        std::lock_guard<std::mutex> lock(mutex);
        std::ostringstream oss;
        oss << "{\"running\":" << (running ? "true" : "false")
            << ",\"stage\":\"" << json_escape_str(stage) << "\""
            << ",\"percent\":" << percent
            << ",\"exit_code\":" << exit_code
            << ",\"reims_ctl_ready\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\cache\\cargo\\bin\\reims-ctl.exe") ? "true" : "false")
            << ",\"qemu_ready\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe") ? "true" : "false")
            << ",\"vm_exists\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml") ? "true" : "false")
            << ",\"logs\":[";
        for (size_t i = 0; i < logs.size(); ++i) {
            oss << "\"" << json_escape_str(logs[i]) << "\"" << (i + 1 < logs.size() ? "," : "");
        }
        oss << "]}";
        return oss.str();
    }
};

std::string vm_state_to_string(wsm::core::VmState s) {
    switch (s) {
        case wsm::core::VmState::NotInstalled:    return "not_installed";
        case wsm::core::VmState::Stopped:         return "stopped";
        case wsm::core::VmState::Starting:        return "starting";
        case wsm::core::VmState::Booting:         return "booting";
        case wsm::core::VmState::WaitingForGuest: return "waiting_for_guest";
        case wsm::core::VmState::Ready:           return "ready";
        case wsm::core::VmState::Paused:          return "paused";
        case wsm::core::VmState::Stopping:        return "stopping";
        case wsm::core::VmState::Crashed:         return "crashed";
    }
    return "unknown";
}

} // namespace

// What kind of drive holds the runtime. macOS reads its disk constantly; on a spinning or USB
// disk everything (boot, app launch, even drawing) waits on it, so WSM says so.
struct StorageInfo { std::string bus; bool spinning = false; bool removable = false; };
StorageInfo probe_storage(const std::string& path) {
    StorageInfo out;
    if (path.size() < 2 || path[1] != ':') return out;
    std::string dev = std::string("\\\\.\\") + path.substr(0, 2);
    HANDLE h = CreateFileA(dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    DWORD got = 0;
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty; q.QueryType = PropertyStandardQuery;
    std::vector<uint8_t> buf(1024);
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
        auto* d = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf.data());
        out.removable = d->RemovableMedia != 0;
        switch (d->BusType) {
            case BusTypeUsb: out.bus = "usb"; break;
            case BusTypeNvme: out.bus = "nvme"; break;
            case BusTypeSata: case BusTypeAta: out.bus = "sata"; break;
            default: out.bus = "other"; break;
        }
    }
    q.PropertyId = StorageDeviceSeekPenaltyProperty;
    DEVICE_SEEK_PENALTY_DESCRIPTOR sp{};
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &sp, sizeof(sp), &got, nullptr))
        out.spinning = sp.IncursSeekPenalty != 0;
    CloseHandle(h);
    return out;
}

struct WindowStreamerHook { wsm::runtime::WindowStreamer* streamer; wsm::runtime::RuntimeHost* runtime; };
WindowStreamerHook* g_end_hook = nullptr;

LRESULT CALLBACK end_session_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_QUERYENDSESSION) {
        ShutdownBlockReasonCreate(h, L"Closing your Mac apps safely");
        return TRUE;
    }
    if (msg == WM_ENDSESSION && wp && g_end_hook) {
        auto st = g_end_hook->runtime->status().state;
        if (st == wsm::runtime::RtState::Paused) { std::string e; g_end_hook->runtime->resume(e); Sleep(1500); }
        if (st == wsm::runtime::RtState::Running || st == wsm::runtime::RtState::Paused) {
            g_end_hook->streamer->quick("sync; sudo shutdown -h now", nullptr, 8000);
            for (int i = 0; i < 90 && g_end_hook->runtime->status().pid; ++i) Sleep(500);   // up to 45 s
        }
        ShutdownBlockReasonDestroy(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// cpus and memory (MB) of the runtime, as reims-ctl will start it.
std::pair<int, int> runtime_size() {
    int cpus = 4, mem = 4096;
    std::ifstream f(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("cpus = ", 0) == 0) cpus = std::atoi(line.c_str() + 7);
        else if (line.rfind("memory_mib = ", 0) == 0) mem = std::atoi(line.c_str() + 13);
    }
    return {cpus, mem};
}

int main() {
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    if (!wsm::runtime::initialize_child_processes()) return 1;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "[wsmd] WSAStartup failed\n";
        return 1;
    }
    if (started_alone_from_explorer()) {
        if (service_already_listening()) {
            wchar_t self[MAX_PATH]{};
            GetModuleFileNameW(nullptr, self, MAX_PATH);
            const auto manager = std::filesystem::path(self).parent_path() / L"WsmManager.exe";
            ShellExecuteW(nullptr, L"open", manager.c_str(), nullptr, manager.parent_path().c_str(), SW_SHOWNORMAL);
            return 0;
        }
        FreeConsole();
    }

    const std::string wsm_root = wsm::core::resolve_wsm_root();
    // A storage link whose folder is gone made every later filesystem call throw, and wsmd ended
    // at each start (#148). Repair it before anything else touches those folders.
    const std::string storage_notice = wsm::runtime::repair_runtime_storage(wsm_root);
    if (!storage_notice.empty()) {
        std::error_code lec;
        std::filesystem::create_directories(std::filesystem::path(wsm_root) / "logs", lec);
        std::ofstream(std::filesystem::path(wsm_root) / "logs" / "runtime.log", std::ios::app) << "[wsmd] " << storage_notice << "\n";
    }
    // Keep existing installations on their legacy registry; isolate new installations so
    // another copy's wsm-default cannot block creation or be accidentally controlled.
    if (!GetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", nullptr, 0) &&
        wsm::runtime::should_isolate_reims_registry(wsm_root)) {
        const auto registry_dir = std::filesystem::path(wsm_root) / "runtime" / "config" / "reims-ctl";
        std::error_code ec;
        std::filesystem::create_directories(registry_dir, ec);
        if (ec || !SetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", registry_dir.string().c_str())) {
            std::cerr << "[wsmd] Failed to configure the isolated runtime registry\n";
            return 1;
        }
    }
    const std::string ui_dir = std::filesystem::exists(wsm_root + "\\src\\wsm-manager\\index.html")
        ? (wsm_root + "\\src\\wsm-manager")
        : (wsm_root + "\\ui");

    wsm::core::VmManager vm;
    wsm::core::VmConfig vm_cfg;
    wsm::core::compute_recommended_guest_resources(vm_cfg.vcpus, vm_cfg.ram_mb);
    vm_cfg.shared_dir = wsm_root + "\\fs";
    ProvisionState provision;
    wsm::runtime::Provisioner provisioner(wsm_root);
    wsm::runtime::RuntimeHost runtime(wsm_root);
    wsm::compositor::RootlessCompositor compositor;
    wsm::services::ClipboardBridge clipboard;
    wsm::services::WasapiAudioBridge audio;
    wsm::services::ProAudioEngine pro_audio;
    wsm::services::SharedFolderManager shared_folders;
    wsm::runtime::AppRegistry apps(wsm_root + "\\runtime\\config\\apps.json");
    apps.load();

    wsm::runtime::GuestBridge guest_bridge(compositor, clipboard, audio);
    // Mac app windows on the Windows desktop (window list over SSH, pixels and input over QMP).
    wsm::runtime::WindowStreamer streamer(compositor, wsm_root);
    std::mutex apps_mu;  // the registry is shared by HTTP requests and the installer thread
    wsm::runtime::AppInstaller installer(wsm_root, runtime, streamer, apps, apps_mu);
    wsm::runtime::Updater updater(wsm_root);
    // Settings > macOS 27 > Build: hours of work inside macOS with restarts in between; nothing
    // else may pause, shut down or update the runtime meanwhile.
    wsm::runtime::Macos27Builder macos27_builder(wsm_root, runtime, streamer);
    wsm::runtime::UsbBridge usb_bridge(wsm_root);
    // Update checks: first a few minutes after start (never competing with a cold boot), then
    // the updater's own once-a-day rule; automatic installs only while macOS is stopped.
    std::thread([&] {
        Sleep(3 * 60 * 1000);
        for (;;) {
            const bool stopped = runtime.status().pid == 0 && !provisioner.busy() && !installer.busy() &&
                                 !macos27_builder.busy() &&
                                 !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running");
            updater.tick(stopped);
            Sleep(10 * 60 * 1000);
        }
    }).detach();

    wsm::compositor::InputCallbacks input_cbs{};
    input_cbs.on_key = [&](const wsm::proto::InputKeyEvent& ev) {
        if (streamer.on_key(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputKey, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_move = [&](const wsm::proto::InputMouseMoveEvent& ev) {
        if (streamer.on_mouse_move(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseMove, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_button = [&](const wsm::proto::InputMouseButtonEvent& ev) {
        if (streamer.on_mouse_button(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseButton, &ev, sizeof(ev));
    };
    input_cbs.on_scroll = [&](const wsm::proto::InputScrollEvent& ev) {
        if (streamer.on_scroll(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputScroll, &ev, sizeof(ev));
    };
    input_cbs.on_window_action = [&](const wsm::proto::WindowActionEvent& ev) {
        if (streamer.on_window_action(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::WindowAction, &ev, sizeof(ev));
    };

    input_cbs.hit_caption = [&](uint64_t id, int x, int y) { return streamer.hit_caption(id, x, y); };
    input_cbs.on_files_dropped = [&](uint64_t id, const std::vector<std::wstring>& paths) { streamer.open_dropped_files(id, paths); };
    input_cbs.on_focus_lost = [&](uint64_t) { streamer.on_focus_lost(); };
    input_cbs.on_resize = [&](uint64_t id, int phase, int edge, int x, int y, int w, int h) {
        streamer.on_resize_drag(id, phase, edge, x, y, w, h);
    };

    // Settings > "Mac app size": "auto" (default) follows Windows' display scaling of the
    // primary monitor (150 % -> 1.5x), else a fixed percentage. Mac apps used to show at 100 %
    // on 150 %/200 % displays, with text far too small to read.
    auto ui_scale_setting = [&]() {
        std::ifstream f(wsm_root + "\\runtime\\config\\ui-scale");
        std::string v; std::getline(f, v);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        return v.empty() ? std::string("auto") : v;
    };
    auto apply_ui_scale = [&]() {
        const std::string v = ui_scale_setting();
        float k = 0;
        if (v != "auto") k = static_cast<float>(std::atoi(v.c_str())) / 100.0f;
        if (k < 1.0f || k > 3.0f) {
            const UINT dpi = GetDpiForSystem();
            k = dpi > 96 ? std::round(dpi / 96.0f * 4.0f) / 4.0f : 1.0f;   // nearest 25 %
        }
        compositor.set_ui_scale(k);
    };

    std::string err;
    if (compositor.start(input_cbs, err)) {
        std::cout << "[wsmd] DirectComposition compositor ready on " << compositor.gpu_adapter_name() << "\n";
    } else {
        std::cerr << "[wsmd] Compositor warning: " << err << "\n";
    }
    // After start(): the compositor makes the process per-monitor DPI-aware, before which
    // GetDpiForSystem() always reports 96 (100 %).
    apply_ui_scale();

    // Shared clipboard: Windows <-> the Mac apps (text).
    clipboard.start([&](const std::string& text) { streamer.set_guest_clipboard(text); });
    streamer.set_on_guest_clipboard([&](const std::string& text) { clipboard.set_host_text(text); });

    // (The old in-guest agent bridge isn't started: windows, input and launching go through the
    // streamer, and nothing listens on the agent port, so it only spun reconnecting.)
    streamer.start();

    // The Windows drives in macOS (~/Windows/C, ~/Windows/D ...), like WSL's /mnt/c. A random
    // token, made once per PC, is the only way in; off when runtime\config\share-off exists.
    const std::string share_token_file = wsm_root + "\\runtime\\config\\share-token";
    std::string share_token;
    {
        std::ifstream in(share_token_file);
        std::getline(in, share_token);
        bool good = share_token.size() == 32;
        for (char c : share_token) good = good && std::isxdigit(static_cast<unsigned char>(c));
        if (!good) {
            std::random_device rd;
            static const char* hex = "0123456789abcdef";
            share_token.clear();
            for (int i = 0; i < 32; ++i) share_token.push_back(hex[rd() % 16]);
            std::filesystem::create_directories(wsm_root + "\\runtime\\config");
            std::ofstream(share_token_file, std::ios::trunc) << share_token << "\n";
        }
    }
    wsm::runtime::WebDavServer share(17422, share_token);
    const std::string share_off_file = wsm_root + "\\runtime\\config\\share-off";
    {
        std::string serr;
        bool on = !std::filesystem::exists(share_off_file);
        share.set_enabled(on);
        if (share.start(serr)) streamer.set_share(share.guest_url(), on);
        else std::fprintf(stderr, "[wsmd] Windows drives not shared: %s\n", serr.c_str());
    }

    const std::string auto_start_file = wsm_root + "\\runtime\\config\\auto-start";
    const auto configure_startup = [&](bool enabled) {
        wchar_t me[MAX_PATH]{}; GetModuleFileNameW(nullptr, me, MAX_PATH);
        const std::string launcher = std::filesystem::path(me).parent_path().string() + "\\wsmlaunch.exe";
        const std::string expected = "\"" + launcher + "\" --background";
        HKEY run{};
        if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                            KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &run, nullptr) != ERROR_SUCCESS) return false;
        LONG result = ERROR_SUCCESS;
        if (enabled) {
            result = RegSetValueExA(run, "WSM", 0, REG_SZ, reinterpret_cast<const BYTE*>(expected.c_str()),
                                    static_cast<DWORD>(expected.size() + 1));
        } else {
            char value[4096]{}; DWORD type = 0, size = sizeof(value);
            if (RegQueryValueExA(run, "WSM", nullptr, &type, reinterpret_cast<BYTE*>(value), &size) == ERROR_SUCCESS &&
                type == REG_SZ && size > 0 && size < sizeof(value) && _stricmp(value, expected.c_str()) == 0)
                result = RegDeleteValueA(run, "WSM");
        }
        RegCloseKey(run);
        return result == ERROR_SUCCESS;
    };
    // Register file associations; automatic startup is an explicit user preference.
    {
        wchar_t me[MAX_PATH]{};
        GetModuleFileNameW(nullptr, me, MAX_PATH);
        std::string bin = std::filesystem::path(me).parent_path().string();
        std::string launcher = bin + "\\wsmlaunch.exe";
        std::string assoc_err;
        wsm::runtime::register_windows_shell_associations(launcher, assoc_err);
        configure_startup(std::filesystem::exists(auto_start_file));
    }

    std::atomic<bool> app_scan_busy{false};
    std::atomic<uint64_t> foreground_requests{0};

    // Keeps the runtime warm, like a phone keeps apps in memory: boot it in the background once
    // (so the first app opens in seconds, not minutes), and pause it (vCPUs stopped, no CPU use)
    // after a few minutes with no app window open. Opening an app resumes it instantly.
    std::thread([&] {
        Sleep(3000);
        std::string e;
        // Only a runtime that finished setup; a half-set-up one belongs to setup.
        if (std::filesystem::exists(auto_start_file) && runtime.status().state != wsm::runtime::RtState::NotInstalled &&
            std::filesystem::exists(wsm_root + "\\runtime\\config\\runtime-ready.json"))
            runtime.ensure_running(e);
        macos27_builder.resume_if_interrupted();
        // iPhones and iPads connect to macOS by themselves while it runs (usb_bridge.hpp).
        std::thread([&usb_bridge] {
            while (g_running.load()) {
                usb_bridge.tick();
                Sleep(3000);
            }
        }).detach();
        int64_t idle_since = 0;
        int64_t idle_paused_at = 0;   // when the idle rule below paused the runtime
        for (;;) {
            Sleep(5000);
            auto st = runtime.status().state;
            // Settings > "Free memory when idle": a pause keeps macOS's memory reserved; on PCs
            // with little RAM the user can have WSM shut macOS down instead, 10 minutes after it
            // went idle (an app then opens with a cold start).
            if (st != wsm::runtime::RtState::Paused) idle_paused_at = 0;
            else if (idle_paused_at && std::filesystem::exists(wsm_root + "\\runtime\\config\\idle-shutdown")) {
                const int64_t tnow = static_cast<int64_t>(GetTickCount64());
                if (tnow - idle_paused_at > 7 * 60 * 1000 && !installer.busy() && !provisioner.busy() && !macos27_builder.busy() &&
                    !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running")) {
                    idle_paused_at = 0;
                    runtime.resume(e);
                    if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                    runtime.shutdown(e);
                    continue;
                }
            }
            {
                // The host GPU lost its Vulkan device (AMD integrated GPUs, some Radeon cards:
                // #147 #169 #184 #172). Every window stays black and nothing makes the device
                // again, so restart once on the GPU; a second loss within a day switches to
                // compatible graphics (VMware SVGA). macOS 27 stays on the GPU and Settings says so.
                static int64_t gpu_checked = 0;
                const int64_t tnow = static_cast<int64_t>(GetTickCount64());
                if (st == wsm::runtime::RtState::Running && tnow - gpu_checked > 15000 &&
                    !installer.busy() && !provisioner.busy() && !macos27_builder.busy() &&
                    !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running") &&
                    runtime.graphics() == "reims-vgpu") {
                    gpu_checked = tnow;
                    const auto fault = static_cast<wsm::runtime::GpuFault>(runtime.gpu_fault());
                    if (fault == wsm::runtime::GpuFault::DeviceLost) {
                        const std::string lostf = wsm_root + "\\runtime\\config\\gpu-lost";
                        long long losses = 0, last = 0;
                        { std::istringstream in(read_file_text(lostf)); in >> losses >> last; }
                        const long long now_s = static_cast<long long>(time(nullptr));
                        if (now_s - last > 24 * 3600) losses = 0;
                        ++losses;
                        std::ofstream(lostf, std::ios::trunc) << losses << " " << now_s << "\n";
                        const bool is27 = runtime.is_macos27();
                        const auto action = wsm::runtime::gpu_action(fault, static_cast<int>(losses), is27);
                        std::ofstream(wsm_root + "\\logs\\runtime.log", std::ios::app)
                            << "graphics: the GPU lost its device (" << losses << " in a day)\n";
                        if (action == wsm::runtime::GpuAction::RestartOnGpu) {
                            runtime.shutdown(e);
                            runtime.ensure_running(e);
                            continue;
                        }
                        if (action == wsm::runtime::GpuAction::UseCompatible && runtime.set_graphics("vmware-svga", e)) {
                            runtime.record_graphics_fallback("device-lost");
                            runtime.ensure_running(e);
                            continue;
                        }
                    }
                }
            }
            {
                // A runtime trying the virtio disk profile: keep it once macOS is up on it, or put
                // SATA back if it isn't up after 12 minutes (a hard disk boot can take 5).
                static int64_t trial_since = 0;
                int64_t tnow = static_cast<int64_t>(GetTickCount64());
                if (st == wsm::runtime::RtState::Running && runtime.profile_state() == "2-trial") {
                    if (trial_since == 0) trial_since = tnow;
                    if (streamer.watching()) { runtime.confirm_disk_profile(true); trial_since = 0; }
                    else if (tnow - trial_since > 12 * 60 * 1000) { runtime.confirm_disk_profile(false); trial_since = 0; }
                } else {
                    trial_since = 0;
                }
            }
            int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // Idle = no app window, no install or setup, nothing sent to the runtime for a while
            // (a launch or install step in flight counts as activity). A file switches it off.
            bool idle = wsm::runtime::runtime_idle_ready(st == wsm::runtime::RtState::Running,
                        streamer.desktop_ready(), streamer.window_count(),
                        installer.busy() || provisioner.busy() || macos27_builder.busy() || app_scan_busy.load() || streamer.launching(),
                        now - streamer.last_activity_ms()) &&
                        std::filesystem::exists(wsm_root + "\\runtime\\config\\runtime-ready.json") &&
                        !std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running") &&
                        !std::filesystem::exists(wsm_root + "\\runtime\\config\\no-autopause") &&
                        ![&] { std::lock_guard<std::mutex> l(provision.mutex); return provision.running; }();
            if (!idle) { idle_since = 0; continue; }
            if (idle_since == 0) idle_since = now;
            if (now - idle_since > 3 * 60 * 1000) {
                idle_since = 0;
                const std::string pending = wsm_root + "\\runtime\\config\\compact-pending";
                const bool requested = wsm::runtime::compact_requested(read_file_text(pending));
                static int compact_tries = 0;
                if (requested && ++compact_tries > 3) {
                    std::error_code rec;   // didn't work 3 times: stop trying, keep the runtime as is
                    std::filesystem::remove(pending, rec);
                }
                if (requested && std::filesystem::exists(pending)) {
                    const auto activity = foreground_requests.load();
                    // Explicit Settings request: give the disk's free space back. Zero the
                    // free space only when QEMU stores zero writes as nothing (else the image would
                    // grow to its full size), then shut down, rewrite the image, start again.
                    std::string qb;
                    bool zeroes = runtime.qmp("{\"execute\":\"query-block\"}", qb, 5000) &&
                                  (qb.find("\"detect_zeroes\": \"on\"") != std::string::npos ||
                                   qb.find("\"detect_zeroes\":\"on\"") != std::string::npos);
                    if (zeroes && streamer.copy_to_guest(wsm_root + "\\src\\wsm-guest\\agent\\wsm-shrink.sh",
                                                         "Library/Caches/WSM/wsm-shrink.sh"))
                        streamer.guest_exec("zsh ~/Library/Caches/WSM/wsm-shrink.sh", nullptr, 40 * 60 * 1000);
                    if (wsm::runtime::maintenance_can_shutdown(activity, foreground_requests.load(),
                            streamer.desktop_ready(), streamer.window_count(), installer.busy() || provisioner.busy() || streamer.launching())) {
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        runtime.shutdown(e);
                        uint64_t b0 = 0, b1 = 0;
                        if (zeroes && runtime.compact(e, &b0, &b1)) {
                            std::error_code rec;
                            std::filesystem::remove(pending, rec);
                            std::ofstream(wsm_root + "\\runtime\\config\\compact-last")
                                << (b0 >> 20) << " MB -> " << (b1 >> 20) << " MB\n";
                        }
                        runtime.ensure_running(e);   // also applies WSM's QEMU options first
                    }
                    continue;
                }
                if (runtime.pause(e)) {
                    audio.suspend();
                    pro_audio.suspend();
                    idle_paused_at = static_cast<int64_t>(GetTickCount64());
                }
            }
        }
    }).detach();

    // Apps that appear in macOS without WSM installing them (App Store downloads, an installer
    // run inside macOS) join the library, Start menu and Desktop by themselves. Apps the user
    // took off the library (hidden-apps.txt) stay off.
    std::thread([&] {
        const std::string hidden_file = wsm_root + "\\runtime\\config\\hidden-apps.txt";
        for (;;) {
            Sleep(20000);
            if (!streamer.watching() || streamer.setup_active() || installer.busy() ||
                !std::filesystem::exists(wsm_root + "\\runtime\\config\\runtime-ready.json"))
                continue;
            struct ScanActivity {
                std::atomic<bool>& busy;
                explicit ScanActivity(std::atomic<bool>& b) : busy(b) { busy.store(true); }
                ~ScanActivity() { busy.store(false); }
            } scan_activity(app_scan_busy);
            std::string out;
            if (streamer.quick("(setopt null_glob; for a in /Applications/*.app /Applications/*/*.app \"$HOME\"/Applications/*.app; do [ -L \"$a\" ] && continue; "
                               "i=$(defaults read \"$a/Contents/Info\" CFBundleIdentifier 2>/dev/null) && echo \"APP|$i|$a\"; "
                               "done) 2>/dev/null; true", &out, 30000, false) != 0)
                continue;
            std::set<std::string> hidden;
            {
                std::ifstream in(hidden_file);
                for (std::string l; std::getline(in, l);) if (!l.empty()) hidden.insert(l);
            }
            {
                // Hidden entries of apps no longer in macOS (removal finished) are dropped, so a
                // later App Store download of the same app shows up again. Apple's stay hidden.
                std::set<std::string> present, keep;
                std::istringstream ls(out);
                for (std::string l; std::getline(ls, l);) {
                    size_t bar = l.rfind("APP|", 0) == 0 ? l.find('|', 4) : std::string::npos;
                    if (bar != std::string::npos) present.insert(l.substr(4, bar - 4));
                }
                for (auto& h : hidden) if (h.rfind("com.apple.", 0) == 0 || present.count(h)) keep.insert(h);
                if (keep.size() != hidden.size()) {
                    std::ofstream o(hidden_file, std::ios::trunc);
                    for (auto& h : keep) o << h << "\n";
                    hidden.swap(keep);
                }
            }
            // Seed built-in apps and newly installed guest apps so every installed Mac app lands in the Windows Start Menu.
            out = "APP|com.apple.Safari|/Applications/Safari.app\n"
                  "APP|com.apple.AppStore|/System/Applications/App Store.app\n" + out;
            out += "APP|com.apple.finder|/System/Library/CoreServices/Finder.app\n"
                   "APP|com.apple.systempreferences|/System/Applications/System Settings.app\n"
                   "APP|com.apple.Console|/System/Applications/Utilities/Console.app\n"
                   "APP|com.apple.DiskUtility|/System/Applications/Utilities/Disk Utility.app\n";
            std::istringstream lines(out);
            for (std::string l; std::getline(lines, l);) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (l.rfind("APP|", 0) != 0) continue;
                size_t bar = l.find('|', 4);
                if (bar == std::string::npos) continue;
                std::string id = l.substr(4, bar - 4), path = l.substr(bar + 1);
                if (id.empty() || hidden.count(id)) continue;
                wsm::runtime::AppBundleInfo known;
                bool have;
                { std::lock_guard<std::mutex> lk(apps_mu); have = apps.find(id, known); }
                if (have) continue;
                if (installer.start_builtin(path, false)) {
                    // Wait for this app's icon & Start Menu shortcut to finish so all newly installed apps appear together.
                    for (int w = 0; w < 60 && installer.busy(); ++w) Sleep(500);
                }
            }
        }
    }).detach();

    // Keep the macOS runtime invisible: hide any window QEMU or the GPU library opens.
    // The moment a runtime window is created or shown (an event hook), so macOS's screen never
    // flashes up while it boots; the poll stays as a safety net.
    std::thread([] {
        auto proc = [](HWINEVENTHOOK, DWORD, HWND h, LONG obj, LONG, DWORD, DWORD) {
            if (obj != OBJID_WINDOW || !h || GetAncestor(h, GA_ROOT) != h) return;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!ph) return;
            wchar_t img[MAX_PATH] = {};
            DWORD n = MAX_PATH;
            bool qemu = QueryFullProcessImageNameW(ph, 0, img, &n) && n > 22 &&
                        _wcsicmp(img + n - 22, L"qemu-system-x86_64.exe") == 0;
            CloseHandle(ph);
            if (qemu) hide_runtime_windows_once();
        };
        SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, nullptr, proc, 0, 0,
                        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    }).detach();
    std::thread([] { for (;;) { hide_runtime_windows_once(); Sleep(400); } }).detach();

    // Windows shutting down or restarting: shut macOS down properly first. Killing it mid-flight
    // marks its disk dirty, and the next start then spends many minutes checking the disk.
    std::thread([&] {
        static WindowStreamerHook hook{&streamer, &runtime};
        g_end_hook = &hook;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = end_session_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WsmSessionWatcher";
        RegisterClassExW(&wc);
        // A hidden top-level window: only those receive WM_QUERYENDSESSION.
        HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"WSM", WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, wc.hInstance, nullptr);
        (void)h;
        SetProcessShutdownParameters(0x3FF, 0);   // be asked early, while the network is still up
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    }).detach();

    // Probe host Windows audio endpoints without opening an active WASAPI stream.
    // Holding a started IAudioClient idle forces audiodg.exe to mix silence every 10 ms;
    // WasapiAudioBridge now initializes lazily only if direct PCM streaming is actually used.
    std::mutex audio_ep_mu;
    wsm::services::AudioEndpointInfo cached_audio_ep = wsm::services::probe_audio_endpoints();
    int64_t cached_audio_ep_ms = static_cast<int64_t>(GetTickCount64());
    auto host_audio_endpoints = [&](bool force = false) {
        std::lock_guard<std::mutex> lk(audio_ep_mu);
        const int64_t now = static_cast<int64_t>(GetTickCount64());
        if (force || now - cached_audio_ep_ms > 5000) {
            cached_audio_ep = wsm::services::probe_audio_endpoints();
            cached_audio_ep_ms = now;
        }
        return cached_audio_ep;
    };
    if (cached_audio_ep.has_output) {
        std::cout << "[wsmd] Host audio output ready (idle, zero overhead): " << cached_audio_ep.output_device_name << "\n";
    }
    auto sync_pro_audio_engine = [&]() {
        if (runtime.audio_mode() == wsm::core::AudioMode::ProAudio) {
            if (!pro_audio.is_running()) {
                wsm::services::ProAudioConfig pcfg{};
                pcfg.shm_file_path = runtime.pro_audio_shm_path();
                const std::string saved_json = read_file_text(wsm_root + "\\runtime\\config\\audio.json");
                if (!saved_json.empty()) {
                    const auto acfg = wsm::core::parse_audio_config_json(saved_json);
                    pcfg.sample_rate = acfg.sample_rate;
                    pcfg.period_frames = acfg.period_frames;
                    pcfg.idle_suspend_ms = acfg.idle_suspend_ms;
                }
                std::string perr;
                if (pro_audio.start(pcfg, perr)) {
                    std::cout << "[wsmd] WSM Pro Audio shared-memory engine ready (" << pcfg.sample_rate
                              << " Hz, " << pcfg.period_frames << " frames, AVRT Pro Audio)\n";
                } else {
                    std::cerr << "[wsmd] WSM Pro Audio warning: " << perr << "\n";
                }
            }
        } else if (pro_audio.is_running()) {
            pro_audio.stop();
        }
    };
    sync_pro_audio_engine();

    {
        std::string sf_err;
        shared_folders.add_mapping({"default", wsm::core::resolve_wsm_root() + "\\runtime\\shared", "/Volumes/WSM-Shared", false}, sf_err);
    }

    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock == INVALID_SOCKET) {
        std::cerr << "[wsmd] Failed to create listen socket\n";
        return 1;
    }

    // Prevent child processes (QEMU, reims-ctl, 7z) from inheriting the HTTP listen socket!
    SetHandleInformation(reinterpret_cast<HANDLE>(listen_sock), HANDLE_FLAG_INHERIT, 0);
    int excl = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(17421);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listen_sock, 16) != 0) {
        std::cerr << "[wsmd] Failed to bind 127.0.0.1:17421\n";
        closesocket(listen_sock);
        return 1;
    }

    std::cout << "[wsmd] WSM Runtime Daemon listening on http://127.0.0.1:17421\n";

    std::atomic<int> tray_request{-1};
    wsm::runtime::TrayIcon tray;
    tray.start([&](wsm::runtime::TrayAction action) { tray_request.store(static_cast<int>(action)); });

    std::mutex api_mutex;
    while (g_running.load()) {
        const auto tray_action = tray_request.exchange(-1);
        if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Open)) {
            wchar_t executable[32768]{}; GetModuleFileNameW(nullptr, executable, 32768);
            const auto manager = std::filesystem::path(executable).parent_path() / "WsmManager.exe";
            ShellExecuteW(nullptr, L"open", manager.c_str(), nullptr, manager.parent_path().c_str(), SW_SHOWNORMAL);
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::StopRuntime)) {
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Quit)) {
            // Finish normal guest shutdown when possible. During setup stop only our
            // supervised children; the image, partial downloads and disk stay on disk.
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
            wsm::runtime::stop_child_processes();
            // A VM can predate this daemon (hot-swap). Its verified QMP endpoint is
            // installation-local; never terminate QEMU processes by their name.
            if (runtime.status().pid) {
                std::string reply;
                wsm::core::QmpUnixClient(runtime.qmp_socket()).execute("{\"execute\":\"quit\"}", reply, 3000);
            }
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            PROCESSENTRY32W entry{}; entry.dwSize = sizeof(entry);
            wchar_t self[32768]{}; GetModuleFileNameW(nullptr, self, 32768);
            const auto manager = std::filesystem::path(self).parent_path() / "WsmManager.exe";
            if (snapshot != INVALID_HANDLE_VALUE && Process32FirstW(snapshot, &entry)) do {
                if (_wcsicmp(entry.szExeFile, L"WsmManager.exe") != 0 ||
                    !wsm::runtime::process_runs_executable(entry.th32ProcessID, manager)) continue;
                HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, entry.th32ProcessID);
                if (!process) continue;
                EnumWindows([](HWND window, LPARAM pid) -> BOOL {
                    DWORD owner = 0; GetWindowThreadProcessId(window, &owner);
                    if (owner == static_cast<DWORD>(pid)) PostMessageW(window, WM_CLOSE, 0, 0);
                    return TRUE;
                }, entry.th32ProcessID);
                if (WaitForSingleObject(process, 3000) == WAIT_TIMEOUT &&
                    wsm::runtime::process_runs_executable(entry.th32ProcessID, manager)) TerminateProcess(process, 0);
                CloseHandle(process);
            } while (Process32NextW(snapshot, &entry));
            if (snapshot != INVALID_HANDLE_VALUE) CloseHandle(snapshot);
            tray.stop(); closesocket(listen_sock);
            // Setup workers may be unwinding after their child process exits. Exit as
            // one process rather than destroy objects still captured by those workers.
            ExitProcess(0);
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_sock, &fds);
        timeval tv{0, 250000};
        if (select(0, &fds, nullptr, nullptr, &tv) <= 0) continue;

        SOCKET client = accept(listen_sock, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;

        std::string req = read_full_http_request(client);
        if (req.empty()) {
            closesocket(client);
            continue;
        }
        std::istringstream iss(req);
        std::string method, path, query;
        iss >> method >> path;
        std::unique_lock<std::mutex> apps_lock(apps_mu);
        if (auto q = path.find('?'); q != std::string::npos) { query = path.substr(q + 1); path = path.substr(0, q); }

        std::string resp;
        std::lock_guard<std::mutex> lock(api_mutex);

        if (method == "OPTIONS") {
            resp = http_response(204, "No Content", "");
        } else if (method == "GET" && (path == "/" || path == "/index.html")) {
            std::string html = read_file_text(ui_dir + "\\index.html");
            resp = html.empty() ? http_response(404, "Not Found", "UI not found", "text/plain")
                                : http_response(200, "OK", html, "text/html; charset=utf-8");
        } else if (method == "GET" && (path == "/setup" || path == "/setup.html")) {
            std::string html = read_file_text(ui_dir + "\\setup.html");
            resp = html.empty() ? http_response(404, "Not Found", "Setup not found", "text/plain")
                                : http_response(200, "OK", html, "text/html; charset=utf-8");
        } else if ((method == "GET" && path == "/api/usb/devices") ||
                   (method == "POST" && (path == "/api/usb/attach" || path == "/api/usb/detach"))) {
            if (method == "GET") {
                const std::string list = usb_bridge.list_json();
                resp = list.empty() ? http_response(503, "Service Unavailable", "{\"ok\":false,\"error\":\"USB support is unavailable in this runtime.\"}")
                                    : http_response(200, "OK", list);
            } else {
                unsigned bus = 0, address = 0, product = 0, vendor = 0x05ac; std::string extra, error;
                std::istringstream body(extract_http_body(req));
                bool valid = bool(body >> bus >> address >> product) && bus <= 255 && address <= 255 && product <= 65535;
                if (valid && (body >> vendor)) valid = vendor <= 65535 && !(body >> extra);
                if (!valid) {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Device unavailable. Refresh the list and start macOS.\"}");
                } else if (usb_bridge.change(path == "/api/usb/attach", bus, address, product, vendor, error)) {
                    resp = http_response(200, "OK", "{\"ok\":true}");
                } else {
                    std::cerr << "[wsmd] USB change failed: " << error << "\n";
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
                }
            }
        } else if (method == "GET" && path == "/api/setup/plan") {
            auto p = provisioner.plan();
            const auto storage_utf8 = wsm::runtime::runtime_storage_path(wsm_root).u8string();
            std::ostringstream o;
            o << "{\"reuse_installer\":" << (p.reuse_installer ? "true" : "false")
              << ",\"whpx_ready\":" << (p.whpx_ready ? "true" : "false")
              << ",\"whpx_problem\":\"" << json_escape_str(p.whpx_problem) << "\""
              << ",\"emulated\":" << (p.emulated ? "true" : "false")
              << ",\"macos_name\":\"" << json_escape_str(p.macos_name) << "\""
              << ",\"download_bytes\":" << p.download_bytes
              << ",\"disk_needed_bytes\":" << p.disk_needed_bytes
              << ",\"free_bytes\":" << p.free_bytes
              << ",\"drive\":\"" << json_escape_str(p.drive) << "\""
              << ",\"drive_kind\":\"" << p.drive_kind << "\""
              << ",\"fast_drive\":\"" << json_escape_str(p.fast_drive) << "\""
              << ",\"fast_drive_kind\":\"" << p.fast_drive_kind << "\""
              << ",\"fast_drive_free\":" << p.fast_drive_free
              << ",\"storage_path\":\"" << json_escape_str(std::string(reinterpret_cast<const char*>(storage_utf8.data()), storage_utf8.size())) << "\""
              << ",\"storage_custom\":" << (std::filesystem::exists(std::filesystem::path(wsm_root) / "runtime" / "config" / "storage-path.txt") ? "true" : "false")
              << ",\"storage_notice\":\"" << json_escape_str(storage_notice) << "\""
              << ",\"minutes\":" << p.minutes << "}";
            resp = http_response(200, "OK", o.str());
        } else if (method == "POST" && path == "/api/setup/storage") {
            std::string error;
            if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running")) {
                error = "Stop setup before changing its storage location.";
            } else {
                const auto selected = pick_storage_folder();
                if (selected.empty()) {
                    resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                } else if (wsm::runtime::select_runtime_storage(wsm_root, std::filesystem::u8path(selected) / "WSM-Runtime", error)) {
                    resp = http_response(200, "OK", "{\"ok\":true}");
                }
            }
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/setup/installer") {
            std::string error;
            if (provisioner.busy() || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running")) {
                error = "Stop setup before choosing another installer.";
            } else {
                const auto selected = pick_installer_file();
                std::error_code ec;
                const auto file = std::filesystem::u8path(selected);
                if (selected.empty()) {
                    resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                } else if (!wsm::runtime::usable_installer_name([&] { const auto u = file.filename().u8string(); return std::string(u.begin(), u.end()); }())) {
                    error = "That isn't a macOS offline installer made by WSM (its name looks like macOS-Tahoe-26.7.3-25G342-offline-installer.img).";
                } else if (std::filesystem::file_size(file, ec) <= 10ull * 1000 * 1000 * 1000 || ec) {
                    error = "That installer is incomplete (a whole one is 13-20 GB).";
                } else {
                    std::ofstream(wsm_root + "\\runtime\\config\\installer-path.txt", std::ios::binary | std::ios::trunc) << selected << "\n";
                    resp = http_response(200, "OK", "{\"ok\":true}");
                }
            }
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/setup/storage/reset") {
            std::string error;
            if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running"))
                error = "Stop setup before changing its storage location.";
            else if (wsm::runtime::reset_runtime_storage(wsm_root, error))
                resp = http_response(200, "OK", "{\"ok\":true}");
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "GET" && path == "/api/setup/progress") {
            resp = http_response(200, "OK", provisioner.to_json());
        } else if (method == "POST" && path == "/api/setup/begin") {
            std::string body = extract_http_body(req);
            bool accepted = body.find("\"license_accepted\":true") != std::string::npos;
            std::string err;
            if (provisioner.begin(accepted, err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
        } else if (method == "POST" && path == "/api/setup/repair") {
            // Re-runs macOS's first-boot setup for WSM (account, key, auto-login, sudo) on an
            // installed runtime. Body: "<vm> <ssh port>" (default "wsm-default 2222"); another
            // VM is for testing the step on a copy. Progress: GET /api/setup/progress.
            std::string body = extract_http_body(req), vm_name = "wsm-default";
            int port = 2222;
            {
                std::istringstream in(body);
                std::string v; int p = 0;
                if (in >> v) vm_name = v;
                if (in >> p && p > 0 && p < 65536) port = p;
            }
            bool safe = !vm_name.empty() && vm_name.size() < 40;
            for (char c : vm_name) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) safe = false;
            std::string err = safe ? "" : "Bad runtime name.";
            if (safe && provisioner.repair_first_boot(vm_name, port, err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
        } else if (method == "GET" && path.rfind("/ui/", 0) == 0 &&
                   path.find("..") == std::string::npos && path.find('\\') == std::string::npos &&
                   std::filesystem::is_regular_file(ui_dir + "\\" + path.substr(4))) {
            // Any file of the UI folder (styles, scripts, images), typed by extension.
            std::string name = path.substr(4);
            std::ifstream f(ui_dir + "\\" + name, std::ios::binary);
            std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            auto ext = std::filesystem::path(name).extension().string();
            const char* ct = ext == ".css" ? "text/css; charset=utf-8"
                           : ext == ".js" ? "application/javascript; charset=utf-8"
                           : ext == ".png" ? "image/png"
                           : ext == ".svg" ? "image/svg+xml"
                           : ext == ".webp" ? "image/webp" : "application/octet-stream";
            resp = http_response(200, "OK", data, ct);
        } else if (method == "GET" && path == "/ui/setup.js") {
            resp = http_response(200, "OK", read_file_text(ui_dir + "\\setup.js"), "application/javascript; charset=utf-8");
        } else if (method == "GET" && path == "/api/apps/icon") {
            std::string id = query.rfind("id=", 0) == 0 ? url_decode(query.substr(3)) : "";
            wsm::runtime::AppBundleInfo info;
            std::string png;
            if (!id.empty() && apps.find(id, info)) png = icon_png_cached(wsm_root, info);
            // Apps that ship with macOS have icons before they are added (#141).
            bool safe_id = !id.empty() && id.size() < 200;
            for (char c : id) safe_id &= std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_';
            if (png.empty() && safe_id) png = read_file_text(wsm_root + "\\runtime\\apps\\icons\\system\\" + id + ".png");
            resp = png.empty() ? http_response(404, "Not Found", "", "text/plain")
                               : http_response(200, "OK", png, "image/png");
        } else if (method == "POST" && path == "/api/diagnostics/export") {
            std::string out;
            bool ok = export_diagnostics(wsm_root, out);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") +
                                 ",\"path\":\"" + json_escape_str(out) + "\"}");
        } else if (method == "GET" && path == "/ui/styles.css") {
            resp = http_response(200, "OK", read_file_text(ui_dir + "\\styles.css"), "text/css; charset=utf-8");
        } else if (method == "GET" && path == "/ui/app.js") {
            resp = http_response(200, "OK", read_file_text(ui_dir + "\\app.js"), "application/javascript; charset=utf-8");
        } else if (method == "GET" && path == "/api/health") {
            resp = http_response(200, "OK", "{\"status\":\"ok\",\"version\":\"0.1.0\",\"service\":\"wsmd\"}");
        } else if (method == "GET" && path == "/api/share") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (share.enabled() ? "true" : "false") +
                                 ",\"mac_path\":\"~/Windows\"}");
        } else if (method == "POST" && path == "/api/share") {
            // Body "on" / "off": the Windows drives in Mac apps.
            bool on = extract_http_body(req).find("on") != std::string::npos;
            std::error_code rec;
            if (on) std::filesystem::remove(share_off_file, rec);
            else std::ofstream(share_off_file) << "off\n";
            share.set_enabled(on);
            streamer.set_share(share.guest_url(), on);
            resp = http_response(200, "OK", std::string("{\"ok\":true,\"enabled\":") + (on ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/system/storage") {
            // Follow links: the runtime's disk may live on another drive than WSM itself.
            std::string where = wsm_root;
            HANDLE fh = CreateFileA((wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2").c_str(), 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (fh != INVALID_HANDLE_VALUE) {
                char fin[MAX_PATH * 2] = {};
                DWORD fl = GetFinalPathNameByHandleA(fh, fin, sizeof(fin), FILE_NAME_NORMALIZED);
                if (fl > 6 && fl < sizeof(fin)) where = std::string(fin).substr(std::string(fin).rfind("\\?\\", 0) == 0 ? 4 : 0);
                CloseHandle(fh);
            }
            auto st = probe_storage(where);
            bool slow = st.spinning;   // a USB SSD is fine; a spinning disk is what hurts
            resp = http_response(200, "OK", "{\"drive\":\"" + json_escape_str(where.substr(0, 2)) + "\",\"bus\":\"" + st.bus +
                                 "\",\"spinning\":" + (st.spinning ? "true" : "false") + ",\"slow\":" + (slow ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/system") {
            auto rep = wsm::core::probe_host_system(wsm_root);
            resp = http_response(200, "OK", wsm::core::host_report_to_json(rep));
        } else if (method == "GET" && path == "/api/vm/status") {
            auto st = vm.status(guest_bridge.is_connected());
            auto rt = runtime.status();
            std::ostringstream body;
            // Runtime state comes from the single runtime owner (reims-ctl); "ready" additionally
            // requires the in-guest helper to be connected.
            std::string state = wsm::runtime::rt_state_name(rt.state);
            if (rt.state == wsm::runtime::RtState::Running && !streamer.desktop_ready()) state = "waiting_for_guest";
            if (rt.state == wsm::runtime::RtState::Running && streamer.setup_active() && streamer.setup_needs_attention()) state = "setup_attention";
            body << "{\"state\":\"" << state << "\",\"working_set_mb\":" << rt.working_set_mb
                 << ",\"legacy_state\":\"" << vm_state_to_string(st.state)
                 << "\",\"pid\":" << rt.pid
                 << ",\"exit_code\":" << st.last_exit_code
                 << ",\"uptime_ms\":" << st.uptime_ms
                 << ",\"qmp_reachable\":" << (rt.qmp_reachable ? "true" : "false")
                 << ",\"guest_connected\":" << (streamer.watching() ? "true" : "false")
                 << ",\"open_windows\":" << streamer.window_count()
                 << ",\"last_error\":\"" << json_escape_str(st.last_error) << "\""
                 << ",\"qemu_log_tail\":\"" << json_escape_str(vm.read_qemu_log_tail(25)) << "\""
                 << ",\"vcpus\":" << runtime_size().first
                 << ",\"ram_mb\":" << runtime_size().second
                 << ",\"headless\":" << (vm_cfg.headless ? "true" : "false")
                 << ",\"reims_vgpu\":" << (vm_cfg.enable_reims_vgpu ? "true" : "false")
                 << ",\"compositor_gpu\":\"" << json_escape_str(compositor.gpu_adapter_name())
                 << "\",\"audio_device\":\"" << json_escape_str(audio.is_initialized() ? audio.device_name() : host_audio_endpoints().output_device_name)
                 << "\",\"audio_mode\":\"" << wsm::core::audio_mode_name(runtime.audio_mode())
                 << "\"}";
            resp = http_response(200, "OK", body.str());
        } else if (method == "GET" && path == "/api/vm/log") {
            resp = http_response(200, "OK", "{\"log\":\"" + json_escape_str(vm.read_qemu_log_tail(100)) + "\"}");
        } else if (method == "POST" && path == "/api/vm/start") {
            ++foreground_requests;
            std::string start_err;
            uint64_t ms = 0;
            if (runtime.ensure_running(start_err, &ms)) {
                resp = http_response(200, "OK", "{\"ok\":true,\"state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\",\"ms\":" + std::to_string(ms) + "}");
            } else {
                resp = http_response(500, "Internal Server Error",
                                     "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/vm/sleep") {
            // Pause: no CPU use, apps open again in seconds.
            std::string e; bool ok = runtime.pause(e);
            if (ok) { audio.suspend(); pro_audio.suspend(); }
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/vm/stop") {
            // A real OS shutdown first: macOS's normal "quit apps" shutdown waits forever on an
            // unsaved-document dialog nobody can see, and then the runtime gets powered off.
            if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
            std::string e; bool ok = runtime.shutdown(e);
            resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true,\"state\":\"stopped\"}" : "{\"ok\":false,\"error\":\"" + json_escape_str(e) + "\"}");
        } else if (method == "GET" && path == "/api/settings/auto-start") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (std::filesystem::exists(auto_start_file) ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/auto-start") {
            const std::string value = extract_http_body(req);
            if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
            else {
                const bool enabled = value == "on";
                std::error_code ec;
                if (enabled) { std::filesystem::create_directories(std::filesystem::path(auto_start_file).parent_path(), ec); }
                bool ok = !ec && configure_startup(enabled);
                if (ok && enabled) { std::ofstream f(auto_start_file); ok = static_cast<bool>(f); }
                else if (ok) { std::filesystem::remove(auto_start_file, ec); ok = !ec; }
                if (!ok && enabled) configure_startup(false);
                resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true}" : "{\"ok\":false}");
            }
        } else if (method == "GET" && path == "/api/settings/ui-scale") {
            resp = http_response(200, "OK", "{\"setting\":\"" + ui_scale_setting() + "\",\"scale\":" +
                                 std::to_string(static_cast<int>(std::lround(compositor.ui_scale() * 100))) +
                                 ",\"windows\":" + std::to_string(static_cast<int>(std::lround(GetDpiForSystem() * 100.0 / 96))) + "}");
        } else if (method == "POST" && path == "/api/settings/ui-scale") {
            std::string value = extract_http_body(req);
            const int pct = std::atoi(value.c_str());
            if (value == "auto" || (pct >= 100 && pct <= 300 && pct % 25 == 0)) {
                std::error_code uec;
                std::filesystem::create_directories(wsm_root + "\\runtime\\config", uec);
                std::ofstream(wsm_root + "\\runtime\\config\\ui-scale") << (value == "auto" ? "auto" : std::to_string(pct)) << "\n";
                apply_ui_scale();
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false}");
            }
        } else if (method == "GET" && path == "/api/settings/idle-shutdown") {
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                 (std::filesystem::exists(wsm_root + "\\runtime\\config\\idle-shutdown") ? "true" : "false") +
                                 ",\"host_mib\":" + std::to_string(ms.ullTotalPhys >> 20) + "}");
        } else if (method == "POST" && path == "/api/settings/idle-shutdown") {
            const std::string value = extract_http_body(req);
            std::error_code iec;
            const std::string marker = wsm_root + "\\runtime\\config\\idle-shutdown";
            if (value == "on") { std::filesystem::create_directories(wsm_root + "\\runtime\\config", iec); std::ofstream(marker) << "on\n"; }
            else if (value == "off") std::filesystem::remove(marker, iec);
            resp = value == "on" || value == "off" ? http_response(200, "OK", "{\"ok\":true}") : http_response(400, "Bad Request", "{\"ok\":false}");
        } else if (method == "GET" && path == "/api/settings/start-menu-folder") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                 (wsm::runtime::start_menu_folder_enabled() ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/start-menu-folder") {
            // Mac apps at the Start menu's top level (default) or in a "WSM Apps" folder (#183):
            // every app's shortcut moves now (as `wsm relink-shortcuts` does).
            const std::string value = extract_http_body(req);
            std::error_code sec;
            const std::string marker = wsm_root + "\\runtime\\config\\start-menu-folder";
            if (value == "on") { std::filesystem::create_directories(wsm_root + "\\runtime\\config", sec); std::ofstream(marker) << "on\n"; }
            else if (value == "off") std::filesystem::remove(marker, sec);
            if (value == "on" || value == "off") {
                std::vector<wsm::runtime::AppBundleInfo> list;
                { std::lock_guard<std::mutex> lk(apps_mu); list = apps.list(); }
                std::thread([list, wsm_root] {
                    for (const auto& a : list) {
                        wsm::runtime::remove_app_shortcuts(a.name, a.id);
                        const std::string ico = wsm_root + "\\runtime\\apps\\icons\\" + a.id + ".ico";
                        std::string lnk;
                        wsm::runtime::create_app_start_menu_shortcut(a.name, a.id, std::filesystem::exists(ico) ? ico : std::string(), lnk);
                    }
                }).detach();
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else resp = http_response(400, "Bad Request", "{\"ok\":false}");
        } else if (method == "GET" && path == "/api/settings/resources") {
            int cpus = 4; uint64_t mib = 5120;
            runtime.resources(cpus, mib);
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            const uint64_t host_mib = ms.ullTotalPhys >> 20;
            const int host_cpus = static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
            // Leave Windows at least 4 GB (or a third of a small PC's memory); macOS needs 4 GB.
            const uint64_t max_mib = std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)) / 1024 * 1024;
            const int max_cpus = std::max(2, std::min(host_cpus, 16));
            resp = http_response(200, "OK", "{\"cpus\":" + std::to_string(cpus) + ",\"memory_mib\":" + std::to_string(mib) +
                                 ",\"host_cpus\":" + std::to_string(host_cpus) + ",\"host_mib\":" + std::to_string(host_mib) +
                                 ",\"max_cpus\":" + std::to_string(max_cpus) + ",\"max_mib\":" + std::to_string(max_mib) +
                                 ",\"running\":" + (runtime.status().pid ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/resources") {
            // Body: "<cpus> <memory MiB>". Checked against this PC; applied at the next start.
            std::istringstream in(extract_http_body(req));
            long long cpus = 0, mib = 0;
            in >> cpus >> mib;
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            const uint64_t host_mib = ms.ullTotalPhys >> 20;
            const long long host_cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
            const long long max_mib = static_cast<long long>(std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)));
            std::string res_err;
            if (cpus < 2 || cpus > std::min<long long>(16, std::max<long long>(2, host_cpus))) res_err = "Choose between 2 and " + std::to_string(std::min<long long>(16, std::max<long long>(2, host_cpus))) + " CPU cores.";
            else if (mib < 4096 || mib > max_mib) res_err = "Choose between 4 GB and " + std::to_string(max_mib / 1024) + " GB of memory.";
            if (res_err.empty() && runtime.set_resources(static_cast<int>(cpus), static_cast<uint64_t>(mib / 256 * 256), res_err)) {
                const bool running = runtime.status().pid != 0;
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"restart_needed\":") + (running ? "true" : "false") + "}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(res_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/settings/display") {
            // The Mac screen's size (#165). Mac windows can be at most this big, and macOS draws
            // a sharp HiDPI desktop on its own from 3840 pixels wide.
            DEVMODEW dm{}; dm.dmSize = sizeof(dm);
            EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm);
            resp = http_response(200, "OK", "{\"resolution\":\"" + runtime.display_resolution() + "\",\"host_width\":" +
                                 std::to_string(dm.dmPelsWidth) + ",\"host_height\":" + std::to_string(dm.dmPelsHeight) + "}");
        } else if (method == "POST" && path == "/api/settings/display") {
            static const char* kSizes[] = {"1920x1080", "2560x1440", "3200x1800", "3840x2160"};
            const std::string want = extract_http_body(req);
            std::string disp_err;
            if (std::find(std::begin(kSizes), std::end(kSizes), want) == std::end(kSizes)) disp_err = "Choose one of the listed screen sizes.";
            if (disp_err.empty() && runtime.set_display_resolution(want, disp_err)) {
                const bool running = runtime.status().pid != 0;
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"restart_needed\":") + (running ? "true" : "false") + "}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(disp_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/settings/graphics") {
            // GPU acceleration or compatible graphics (graphics_fallback.hpp), why WSM switched,
            // and what helps a GPU that keeps losing its device.
            static const wsm::core::GpuAdapterInfo gpu = wsm::core::probe_primary_gpu();
            std::string fallback = read_file_text(wsm_root + "\\runtime\\config\\graphics-fallback.json");
            while (!fallback.empty() && (fallback.back() == '\n' || fallback.back() == '\r')) fallback.pop_back();
            long long losses = 0;
            { std::istringstream in(read_file_text(wsm_root + "\\runtime\\config\\gpu-lost")); in >> losses; }
            const bool installed = std::filesystem::exists(runtime.vm_dir() + "\\vm.toml");
            resp = http_response(200, "OK",
                "{\"installed\":" + std::string(installed ? "true" : "false") +
                ",\"mode\":\"" + json_escape_str(installed ? runtime.graphics() : std::string("reims-vgpu")) + "\"" +
                ",\"macos27\":" + (installed && runtime.is_macos27() ? "true" : "false") +
                ",\"fallback\":" + (fallback.empty() ? "null" : fallback) +
                ",\"gpu_lost\":" + std::to_string(losses) +
                ",\"gpu\":\"" + json_escape_str(gpu.name) + "\"" +
                ",\"vram_mb\":" + std::to_string(gpu.dedicated_vram_bytes >> 20) +
                ",\"hint\":\"" + json_escape_str(wsm::runtime::gpu_memory_hint(gpu.vendor_id, gpu.dedicated_vram_bytes)) + "\"}");
        } else if (method == "POST" && path == "/api/settings/graphics") {
            const std::string body = extract_http_body(req);
            const std::string want = body.find("vmware-svga") != std::string::npos ? "vmware-svga"
                                   : body.find("reims-vgpu") != std::string::npos ? "reims-vgpu" : "";
            std::string gfx_err;
            if (want.empty()) gfx_err = "Choose GPU acceleration or compatible graphics.";
            const bool was_running = runtime.status().pid != 0;
            if (gfx_err.empty() && runtime.set_graphics(want, gfx_err)) {
                if (want == "reims-vgpu") {
                    std::error_code rec;
                    std::filesystem::remove(wsm_root + "\\runtime\\config\\gpu-lost", rec);
                }
                if (was_running) std::thread([&runtime] { std::string e; runtime.ensure_running(e); }).detach();
                resp = http_response(200, "OK", "{\"ok\":true,\"mode\":\"" + want + "\"}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(gfx_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/settings/audio") {
            const bool installed = std::filesystem::exists(runtime.vm_dir() + "\\vm.toml");
            const auto ep = host_audio_endpoints(true);
            const auto mode = installed ? runtime.audio_mode() : wsm::core::AudioMode::Standard;
            const bool running = runtime.status().pid != 0;
            const bool guest_up = streamer.watching();
            int guest_volume = -1;
            bool guest_muted = audio.is_muted();
            if (guest_up && mode != wsm::core::AudioMode::Off) {
                std::string vol_out;
                if (streamer.quick("osascript -e 'get volume settings' 2>/dev/null", &vol_out, 2000, false) == 0) {
                    wsm::core::parse_osascript_volume_settings(vol_out, guest_volume, guest_muted);
                }
            }
            const auto ptel = pro_audio.telemetry();
            std::ostringstream o;
            o << "{\"installed\":" << (installed ? "true" : "false")
              << ",\"mode\":\"" << wsm::core::audio_mode_name(mode) << "\""
              << ",\"enabled\":" << (installed ? (runtime.audio_enabled() ? "true" : "false") : "true")
              << ",\"backend\":\"" << json_escape_str(installed ? runtime.audio_backend() : std::string("auto")) << "\""
              << ",\"low_overhead\":true"
              << ",\"host_output\":" << (ep.has_output ? "true" : "false")
              << ",\"host_input\":" << (ep.has_input ? "true" : "false")
              << ",\"host_output_device\":\"" << json_escape_str(ep.output_device_name) << "\""
              << ",\"host_input_device\":\"" << json_escape_str(ep.input_device_name) << "\""
              << ",\"host_sample_rate\":" << ep.output_sample_rate
              << ",\"host_channels\":" << ep.output_channels
              << ",\"running\":" << (running ? "true" : "false")
              << ",\"guest_connected\":" << (guest_up ? "true" : "false")
              << ",\"guest_volume\":" << guest_volume
              << ",\"guest_muted\":" << (guest_muted ? "true" : "false")
              << ",\"pro_audio\":{\"running\":" << (ptel.running ? "true" : "false")
              << ",\"stream_active\":" << (ptel.stream_active ? "true" : "false")
              << ",\"using_audioclient3\":" << (ptel.using_audioclient3 ? "true" : "false")
              << ",\"avrt_boosted\":" << (ptel.avrt_boosted ? "true" : "false")
              << ",\"sample_rate\":" << ptel.sample_rate
              << ",\"actual_period_frames\":" << ptel.actual_period_frames
              << ",\"frames_rendered\":" << ptel.frames_rendered
              << ",\"underruns\":" << ptel.underruns
              << "}}";
            resp = http_response(200, "OK", o.str());
        } else if (method == "POST" && path == "/api/settings/audio") {
            std::string body = extract_http_body(req);
            // Accept either raw mode ("pro-audio", "standard", "output-only", "muted", "off") or JSON {"mode":"..."}.
            std::string raw_mode = body;
            if (const auto mp = body.find("\"mode\""); mp != std::string::npos) {
                const auto colon = body.find(':', mp + 6);
                const auto a = (colon != std::string::npos) ? body.find('"', colon + 1) : std::string::npos;
                const auto b = (a != std::string::npos) ? body.find('"', a + 1) : std::string::npos;
                if (a != std::string::npos && b != std::string::npos) raw_mode = body.substr(a + 1, b - a - 1);
            }
            wsm::core::AudioMode want = wsm::core::AudioMode::Standard;
            std::string aud_err;
            if (!wsm::core::try_parse_audio_mode(raw_mode, want)) {
                aud_err = "Choose one of the listed audio modes.";
            }
            if (aud_err.empty() && runtime.set_audio_mode(want, aud_err)) {
                const bool mute_host = (want == wsm::core::AudioMode::Muted || want == wsm::core::AudioMode::Off);
                audio.set_muted(mute_host);
                pro_audio.set_muted(mute_host);
                sync_pro_audio_engine();
                const bool running = runtime.status().pid != 0;
                resp = http_response(200, "OK",
                    std::string("{\"ok\":true,\"mode\":\"") + wsm::core::audio_mode_name(want) +
                    "\",\"restart_needed\":" + (running ? "true" : "false") + "}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(aud_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/audio/mute") {
            const std::string val = extract_http_body(req);
            const bool is_on = (val == "on" || val == "true" || val == "1");
            const bool is_off = (val == "off" || val == "false" || val == "0");
            if (!is_on && !is_off) {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Send on or off.\"}");
            } else {
                audio.set_muted(is_on);
                pro_audio.set_muted(is_on);
                bool guest_applied = false;
                if (streamer.watching()) {
                    const std::string cmd = is_on
                        ? "osascript -e 'set volume output muted true' 2>/dev/null"
                        : "osascript -e 'set volume output muted false' 2>/dev/null";
                    guest_applied = (streamer.quick(cmd, nullptr, 3000, false) == 0);
                }
                resp = http_response(200, "OK",
                    std::string("{\"ok\":true,\"muted\":") + (is_on ? "true" : "false") +
                    ",\"guest_applied\":" + (guest_applied ? "true" : "false") + "}");
            }
        } else if (method == "POST" && path == "/api/audio/volume") {
            const std::string val = extract_http_body(req);
            char* endptr = nullptr;
            const long pct = std::strtol(val.c_str(), &endptr, 10);
            if (endptr == val.c_str() || pct < 0 || pct > 100) {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Volume must be 0 to 100.\"}");
            } else {
                const float gain = static_cast<float>(pct) / 100.0f;
                audio.set_volume(gain);
                pro_audio.set_volume(gain);
                bool guest_applied = false;
                if (streamer.watching()) {
                    guest_applied = (streamer.quick(
                        "osascript -e 'set volume output volume " + std::to_string(pct) + "' 2>/dev/null",
                        nullptr, 3000, false) == 0);
                }
                resp = http_response(200, "OK",
                    "{\"ok\":true,\"volume\":" + std::to_string(pct) +
                    ",\"guest_applied\":" + (guest_applied ? "true" : "false") + "}");
            }
        } else if (method == "GET" && path == "/api/update/status") {
            resp = http_response(200, "OK", updater.state_json());
        } else if (method == "POST" && path == "/api/update/check") {
            updater.check_async();
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "POST" && path == "/api/update/auto") {
            const std::string value = extract_http_body(req);
            if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
            else { updater.set_automatic(value == "on"); resp = http_response(200, "OK", "{\"ok\":true}"); }
        } else if (method == "POST" && path == "/api/update/install") {
            // The installer replaces WSM's programs only while macOS is stopped: shut it down
            // the same way Settings > Shut down does, then hand over to the installer.
            std::string upd_err;
            if (provisioner.busy() || installer.busy()) upd_err = "Wait until setup or the app installation has finished.";
            else if (macos27_builder.busy()) upd_err = "Wait until macOS 27 is built.";
            if (upd_err.empty() && runtime.status().pid) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                if (!runtime.shutdown(upd_err) && upd_err.empty()) upd_err = "macOS didn't shut down.";
            }
            if (upd_err.empty() && updater.install(upd_err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(upd_err) + "\"}");
        } else if (method == "GET" && path == "/api/macos27/status") {
            std::string saved = read_file_text(wsm_root + "\\runtime\\config\\macos27.json");
            while (!saved.empty() && (saved.back() == '\n' || saved.back() == '\r')) saved.pop_back();
            std::lock_guard<std::mutex> l(macos27_job().m);
            resp = http_response(200, "OK", "{\"busy\":" + std::string(macos27_job().busy ? "true" : "false") +
                                 ",\"phase\":\"" + macos27_job().phase + "\",\"last\":" + (saved.empty() ? "null" : saved) + "}");
        } else if (method == "POST" && (path == "/api/macos27/check" || path == "/api/macos27/remove-26")) {
            // check: a dry run inside macOS (lists 26's volumes). remove-26: deletes them, keeps
            // 26's Recovery, then schedules the disk compaction that gives the space to Windows.
            const bool apply = path == "/api/macos27/remove-26";
            const std::string vm_dir = wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default";
            std::string error;
            if (!streamer.watching()) error = "Start macOS first.";
            else if (apply && extract_http_body(req).find("\"confirm\":true") == std::string::npos) error = "Confirm the removal first.";
            else if (apply && !std::filesystem::exists(vm_dir + "\\" + wsm::runtime::kRecoveryOpenCore))
                // Without 26's OpenCore configuration WSM couldn't start Recovery any more, and
                // Recovery is how it repairs a runtime it can't sign in to.
                error = "This runtime has no Recovery start-up file (" + std::string(wsm::runtime::kRecoveryOpenCore) + "), so macOS 26 stays.";
            if (error.empty()) {
                std::lock_guard<std::mutex> l(macos27_job().m);
                if (macos27_job().busy) error = "macOS 27 is already being checked or changed.";
                else { macos27_job().busy = true; macos27_job().phase = apply ? "removing" : "checking"; }
            }
            if (!error.empty()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else {
                std::thread([&streamer, wsm_root, vm_dir, apply] {
                    std::string version, out;
                    wsm::runtime::Remove26Report r;
                    streamer.guest_exec("sw_vers -productVersion", &version, 30000);
                    while (!version.empty() && (version.back() == '\n' || version.back() == '\r' || version.back() == ' ')) version.pop_back();
                    const bool is27 = wsm::runtime::is_macos27_or_later(version);
                    if (!is27) {
                        r.nothing = true; r.ok = true;
                    } else if (!streamer.copy_to_guest(wsm_root + "\\src\\wsm-guest\\macos27\\" + wsm::runtime::kRemove26Script,
                                                       std::string("Library/Caches/WSM/") + wsm::runtime::kRemove26Script)) {
                        r.error = "WSM couldn't copy its removal script into macOS.";
                    } else {
                        // Deleting 60 GB of volumes takes ~4 minutes on a settled system, ~20 while
                        // macOS is still starting.
                        streamer.guest_exec(std::string("sudo -n bash ~/Library/Caches/WSM/") + wsm::runtime::kRemove26Script +
                                            (apply ? " --apply" : ""), &out, (apply ? 60 : 5) * 60 * 1000);
                        r = wsm::runtime::parse_remove26_output(out);
                        if (apply && r.ok && !r.nothing)
                            std::ofstream(wsm_root + "\\runtime\\config\\compact-pending") << "after removing macOS 26\n";
                    }
                    std::ofstream(wsm_root + "\\runtime\\config\\macos27.json", std::ios::trunc)
                        << macos27_report_json(is27, version, r, apply,
                                               std::filesystem::exists(vm_dir + "\\" + wsm::runtime::kRecoveryOpenCore)) << "\n";
                    std::lock_guard<std::mutex> l(macos27_job().m);
                    macos27_job().busy = false; macos27_job().phase.clear();
                }).detach();
                resp = http_response(202, "Accepted", "{\"ok\":true}");
            }
        } else if (method == "POST" && path == "/api/macos27/license") {
            // A fixed address, nothing from the request: Liberator's license on its official page.
            ShellExecuteW(nullptr, L"open", L"https://github.com/nullmoth/liberator/blob/main/LICENSE", nullptr, nullptr, SW_SHOWNORMAL);
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/macos27/build") {
            resp = http_response(200, "OK", macos27_builder.status_json());
        } else if (method == "POST" && path == "/api/macos27/build") {
            // Asked in Settings, after the user read what it does and accepted Liberator's
            // license (PolyForm Noncommercial; WSM downloads it from its official release).
            const std::string body = extract_http_body(req);
            std::string error;
            if (body.find("\"confirm\":true") == std::string::npos || body.find("\"license\":true") == std::string::npos)
                error = "Confirm the build and accept Liberator's license first.";
            else if (provisioner.busy() || installer.busy() || std::filesystem::exists(wsm_root + "\\runtime\\config\\setup-running"))
                error = "Wait until setup or the app installation has finished.";
            else if (macos27_job().busy)
                error = "Wait until the macOS 27 check has finished.";
            if (error.empty() && macos27_builder.start(error))
                resp = http_response(202, "Accepted", "{\"ok\":true}");
            else
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/vm/compact") {
            // Settings > Free up space: done the next time no Mac app is open for a few minutes.
            std::ofstream(wsm_root + "\\runtime\\config\\compact-pending") << "asked\n";
            resp = http_response(200, "OK", "{\"ok\":true,\"scheduled\":true}");
        } else if (method == "GET" && path == "/api/vm/cmdline") {
            std::string cmd = vm.build_qemu_command(vm_cfg);
            std::string escaped;
            for (char c : cmd) {
                if (c == '\\') escaped += "\\\\";
                else if (c == '"') escaped += "\\\"";
                else escaped.push_back(c);
            }
            resp = http_response(200, "OK", "{\"cmdline\":\"" + escaped + "\"}");
        } else if (method == "POST" && path == "/api/compositor/test-window") {
            wsm::proto::WindowDescriptor desc{};
            desc.window_id = 9001;
            desc.pid = GetCurrentProcessId();
            desc.bounds = {160, 140, 560, 340};
            desc.visible = 1;
            compositor.create_or_update_window(desc, "WSM Hardware Surface (RTX 3060 Ti)");
            Sleep(120);
            std::vector<uint8_t> px(560u * 340u * 4u, 255);
            for (uint32_t y = 0; y < 340; ++y) {
                for (uint32_t x = 0; x < 560; ++x) {
                    size_t i = (y * 560u + x) * 4u;
                    px[i + 0] = static_cast<uint8_t>(40 + (x * 160) / 560);
                    px[i + 1] = static_cast<uint8_t>(32 + (y * 140) / 340);
                    px[i + 2] = 28;
                    px[i + 3] = 255;
                }
            }
            bool ok = compositor.present_bgra_frame(9001, 560, 340, 560 * 4, px.data());
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/compositor/close-test") {
            compositor.destroy_window(9001);
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/provision/status") {
            resp = http_response(200, "OK", provision.to_json());
        } else if (method == "POST" && path == "/api/provision/start") {
            // Retired: it made a runtime without WSM's setup (no account, no auto-login, no SSH).
            // Setup is POST /api/setup/begin (the wizard), repairs POST /api/setup/repair.
            resp = http_response(410, "Gone", "{\"ok\":false,\"error\":\"Use /api/setup/begin.\"}");
        } else if (method == "POST" && path == "/api/provision/delete") {
            std::string cmd =
                "powershell.exe -NoProfile -Command \""
                "$env:XDG_DATA_HOME='" + wsm_root + "\\runtime'; $env:XDG_CACHE_HOME='" + wsm_root + "\\cache'; "
                "Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue; "
                "Start-Sleep -Milliseconds 400; "
                "& '" + wsm_root + "\\cache\\cargo\\bin\\reims-ctl.exe' delete wsm-default --yes 2>&1; "
                "$vmDir='" + wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default'; "
                "if (Test-Path $vmDir) { Remove-Item -Recurse -Force $vmDir }; "
                "Write-Host 'Deleted wsm-default cleanly (cached installers preserved).'\"";
            bool ok = provision.start_command(cmd, "Stopping QEMU and removing wsm-default via reims-ctl delete...");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/setup/frame") {
            wsm::core::QmpUnixClient qmp;
            std::string ppm_path = wsm::core::resolve_wsm_root() + "\\cache\\tmp\\wsm_setup_frame.ppm";
            std::string qerr;
            std::vector<uint8_t> bmp;
            if (qmp.capture_screendump_ppm(ppm_path, qerr) && wsm::core::ppm_file_to_bmp_bytes(ppm_path, bmp)) {
                std::string body(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                resp = http_response(200, "OK", body, "image/bmp");
            } else {
                resp = http_response(503, "Service Unavailable", "{\"error\":\"" + json_escape_str(qerr) + "\"}");
            }
        } else if (method == "POST" && path == "/api/setup/click") {
            std::string body = extract_http_body(req);
            int x = 0, y = 0;
            auto comma = body.find(',');
            if (comma != std::string::npos) {
                x = std::atoi(body.substr(0, comma).c_str());
                y = std::atoi(body.substr(comma + 1).c_str());
            }
            wsm::core::QmpUnixClient qmp;
            bool ok = qmp.send_mouse_click(x, y, "left");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/setup/key") {
            std::string qcode = extract_http_body(req);
            wsm::core::QmpUnixClient qmp;
            bool ok = !qcode.empty() && qmp.send_key_qcode(qcode);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/setup/telemetry") {
            uint64_t disk_bytes = 0;
            std::error_code ec;
            auto disk_p = std::filesystem::path(wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2");
            if (std::filesystem::exists(disk_p, ec)) disk_bytes = std::filesystem::file_size(disk_p, ec);
            bool has_template = std::filesystem::exists(wsm::core::resolve_wsm_root() + "\\runtime\\templates\\macos-base.qcow2", ec);
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
            std::ostringstream oss;
            oss << "{\"disk_mb\":" << (disk_bytes / (1024ULL * 1024ULL))
                << ",\"host_free_ram_mb\":" << (ms.ullAvailPhys / (1024ULL * 1024ULL))
                << ",\"has_template\":" << (has_template ? "true" : "false") << "}";
            resp = http_response(200, "OK", oss.str());
        } else if (method == "POST" && path == "/api/template/save") {
            std::filesystem::create_directories(wsm::core::resolve_wsm_root() + "\\runtime\\templates");
            std::string cmd = "powershell.exe -NoProfile -Command \"Copy-Item '" + wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2' '" + wsm::core::resolve_wsm_root() + "\\runtime\\templates\\macos-base.qcow2' -Force; Copy-Item '" + wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\OVMF_VARS.fd' '" + wsm::core::resolve_wsm_root() + "\\runtime\\templates\\OVMF_VARS.fd' -Force; Write-Host 'Reusable runtime template saved to " + wsm::core::resolve_wsm_root() + "\\runtime\\templates'\"";
            bool ok = provision.start_command(cmd, "Saving reusable macOS runtime template to " + wsm::core::resolve_wsm_root() + "\\runtime\\templates...");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/provision/stop") {
            provision.cancel();
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "POST" && path == "/api/provision/deploy-agent") {
            std::string user = extract_http_body(req);
            if (user.empty()) user = "user";
            std::string cmd = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + wsm::core::resolve_wsm_root() + "\\scripts\\provision-guest.ps1\" -DeployAgent -GuestUser \"" + user + "\"";
            bool ok = provision.start_command(cmd, "Deploying WSM Guest Agent over SSH...");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/fs/open") {
            // Finder at the Windows drives inside macOS (~/Windows/C, ~/Windows/D ...).
            std::string start_err;
            if (!share.enabled()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Turn on Windows drives in macOS first.\"}");
            } else if (!runtime.ensure_running(start_err)) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
            } else {
                std::thread([&streamer] {
                    for (int i = 0; i < 60 && !streamer.watching(); ++i) Sleep(1000);
                    if (streamer.watching()) streamer.reveal_windows_drives();
                }).detach();
                resp = http_response(200, "OK", "{\"ok\":true}");
            }
        } else if (method == "POST" && path == "/api/dialog/pick-app") {
            std::string picked = pick_macos_file_dialog();
            if (picked.empty()) {
                resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
            } else {
                resp = http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(picked) + "\"}");
            }
        } else if (method == "GET" && path == "/api/apps") {
            resp = http_response(200, "OK", apps.to_json());
        } else if (method == "POST" && path == "/api/apps/import") {
            std::string app_path = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            std::string imp_err;
            if (apps.register_app(app_path, info, imp_err)) {
                std::string ico_out = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
                if (!info.icon_path.empty()) wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
                std::string lnk;
                wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk);
                resp = http_response(200, "OK", "{\"ok\":true,\"id\":\"" + json_escape_str(info.id) + "\",\"name\":\"" + json_escape_str(info.name) + "\"}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(imp_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/launch") {
            ++foreground_requests;
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(app_id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else {
                std::string start_err;
                // Opens the app inside the runtime; its windows then appear on the Windows desktop.
                // A paused runtime resumes instantly; a cold one boots, and the open is retried
                // in the background so this request returns at once.
                auto t0 = GetTickCount64();
                const bool was_running = runtime.status().state == wsm::runtime::RtState::Running;
                runtime.ensure_running(start_err);
                // Reconnect the window watcher only after a resume/boot. Doing it on every launch
                // dropped and re-created every open window (flicker) and slowed the launch.
                if (!was_running || !streamer.watching()) streamer.kick();
                std::string launch_err;
                bool sent = streamer.launch_app(info.id, launch_err);
                if (!sent) {
                    std::string id = info.id;
                    std::thread([&streamer, id] {
                        std::string e;
                        for (int i = 0; i < 60 && !streamer.launch_app(id, e); ++i) Sleep(3000);
                    }).detach();
                }
                // Xcode with the default 5 GB: macOS runs out of memory while it indexes or builds
                // and Xcode quits. Point at Settings > Resources.
                std::string hint;
                if (info.id == "com.apple.dt.Xcode") {
                    int cpus = 4; uint64_t mib = 5120;
                    runtime.resources(cpus, mib);
                    if (mib < 8192) hint = ",\"hint\":\"Xcode works best with at least 8 GB of memory for macOS. You can change this in Settings > Resources.\"";
                }
                resp = http_response(200, "OK",
                                     std::string("{\"ok\":true") + hint + ",\"dispatched\":" + (sent ? "true" : "false") +
                                     ",\"ms\":" + std::to_string(GetTickCount64() - t0) +
                                     ",\"runtime_state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/check") {
            // The app was opened but no window came (#155): why, in words the user can act on.
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(app_id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else {
                const std::string r = streamer.check_app(info.bundle_path);
                const std::string reason = r.substr(0, r.find(' '));
                const std::string detail = r.find(' ') == std::string::npos ? "" : r.substr(r.find(' ') + 1);
                std::string msg;
                if (reason == "running") msg = detail == "menu-bar" ? info.name + " is running in the macOS menu bar (it has no window)." : "";
                else if (reason == "arm64") msg = info.name + " is built only for Apple silicon Macs and can't run in WSM's macOS.";
                else if (reason == "needs-macos") msg = info.name + " needs a newer macOS (" + detail.substr(0, detail.find(' ')) + ") than WSM's runtime has.";
                else if (reason == "crashed") msg = info.name + " quit while starting (" + detail + "). It may need hardware or a macOS feature WSM's runtime doesn't have.";
                else if (reason == "damaged") msg = info.name + " looks damaged (" + detail + "). Try adding it again from a fresh download.";
                else if (reason == "missing") msg = info.name + " is no longer installed in macOS. Add it again.";
                else if (reason == "unknown") msg = info.name + " didn't open a window. It may still be starting; try opening it again.";
                resp = http_response(200, "OK", "{\"ok\":true,\"reason\":\"" + json_escape_str(reason) + "\",\"message\":\"" + json_escape_str(msg) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/remove") {
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo gone;
            if (apps.find(app_id, gone)) {
                wsm::runtime::remove_app_shortcuts(gone.name, gone.id);
                // Remove the app from the runtime too (only bundles WSM installed in /Applications).
                // Apps that ship with macOS (Safari, …) are only taken off the library.
                if (gone.id.rfind("com.apple.", 0) != 0 &&
                    gone.bundle_path.rfind("/Applications/", 0) == 0 && gone.bundle_path.find("..") == std::string::npos &&
                    gone.bundle_path.size() > 18 && gone.bundle_path.find('\'') == std::string::npos) {
                    std::string b = gone.bundle_path;
                    std::thread([&streamer, b] {
                        streamer.quick("pkill -f '" + b + "/Contents/MacOS/'; sudo rm -rf '" + b + "'", nullptr, 60000);
                    }).detach();
                }
                std::error_code rec;
                std::filesystem::remove(wsm_root + "\\runtime\\apps\\icons\\" + gone.id + ".ico", rec);
                std::filesystem::remove(wsm_root + "\\runtime\\apps\\icons\\" + gone.id + ".png", rec);
            }
            bool removed = apps.remove_app(app_id);
            // Taken off on purpose: the app sync mustn't bring it back (Apple's apps stay in macOS;
            // others until their removal there has finished).
            if (removed) std::ofstream(wsm_root + "\\runtime\\config\\hidden-apps.txt", std::ios::app) << app_id << "\n";
            resp = http_response(200, "OK", std::string("{\"ok\":") + (removed ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/apps/install") {
            std::string file = extract_http_body(req);
            uint64_t job = installer.start(file, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"Another app is being installed. Try again when it finishes.\"}"));
        } else if (method == "POST" && path == "/api/apps/add-builtin") {
            // Body: path of an app that ships with macOS, e.g. /Applications/Safari.app.
            std::string app = extract_http_body(req);
            while (!app.empty() && (app.back() == '\r' || app.back() == '\n' || app.back() == ' ')) app.pop_back();
            uint64_t job = installer.start_builtin(app, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"WSM is busy adding another app. Try again when it finishes.\"}"));
        } else if (method == "GET" && path == "/api/apps/install/status") {
            resp = http_response(200, "OK", installer.status_json());
        } else if (method == "POST" && path == "/api/apps/relink") {
            std::vector<wsm::runtime::AppBundleInfo> all_apps;
            {
                std::lock_guard<std::mutex> lk(apps_mu);
                all_apps = apps.list();
            }
            size_t count = 0;
            for (const auto& a : all_apps) {
                wsm::runtime::remove_app_shortcuts(a.name, a.id);
                const std::string ico = wsm_root + "\\runtime\\apps\\icons\\" + a.id + ".ico";
                std::string lnk;
                if (wsm::runtime::create_app_start_menu_shortcut(a.name, a.id, std::filesystem::exists(ico) ? ico : std::string(), lnk)) {
                    ++count;
                }
            }
            resp = http_response(200, "OK", "{\"ok\":true,\"count\":" + std::to_string(count) + "}");
        } else if (method == "GET" && path == "/api/settings/password") {
            std::string pw, pw_read_err;
            if (wsm::runtime::read_runtime_password(wsm_root, pw, pw_read_err)) {
                resp = http_response(200, "OK", "{\"ok\":true,\"password\":\"" + json_escape_str(pw) + "\"}");
            } else {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"" + json_escape_str(pw_read_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/settings/password") {
            std::string next_pw = extract_http_body(req);
            std::string start_err, pw_err;
            runtime.ensure_running(start_err);
            if (wsm::runtime::change_runtime_password(wsm_root, next_pw, pw_err)) {
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(pw_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/stream/status") {
            resp = http_response(200, "OK", std::string("{\"watching\":") + (streamer.watching() ? "true" : "false") +
                                 ",\"launching\":" + (streamer.launching() ? "true" : "false") +
                                 ",\"setup_active\":" + (streamer.setup_active() ? "true" : "false") +
                                 ",\"setup_needs_attention\":" + (streamer.setup_needs_attention() ? "true" : "false") +
                                 ",\"windows\":" + std::to_string(streamer.window_count()) +
                                 ",\"frames\":" + std::to_string(streamer.frames_presented()) +
                                 ",\"transport\":\"" + (streamer.vnc_live() ? "vnc" : "screendump") + "\"}");
        } else if (method == "GET" && path == "/api/stream/latency") {
            resp = http_response(200, "OK", streamer.latency_json());
        } else if (method == "POST" && path == "/api/stream/key") {
            // Diagnostics: body = QEMU qcode ("a", "ret"); pressed through the same path as a real key.
            streamer.debug_key(extract_http_body(req));
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/stream/windows") {
            resp = http_response(200, "OK", streamer.debug_json());
        } else if (method == "POST" && path == "/api/stream/dump") {
            // Body: runtime window id. Saves the frame last presented for it (diagnostics).
            std::string body = extract_http_body(req);
            std::string out = wsm_root + "\\cache\\tmp\\frame-" + std::to_string(std::strtoul(body.c_str(), nullptr, 10)) + ".bmp";
            bool ok = streamer.debug_dump_frame(static_cast<uint32_t>(std::strtoul(body.c_str(), nullptr, 10)), out);
            resp = http_response(ok ? 200 : 404, ok ? "OK" : "Not Found", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/windows") {
            auto wins = compositor.list_windows();
            std::ostringstream body;
            body << "[";
            for (size_t i = 0; i < wins.size(); ++i) {
                body << "{\"id\":" << wins[i].window_id
                     << ",\"pid\":" << wins[i].pid
                     << ",\"title\":\"" << wins[i].title << "\""
                     << ",\"width\":" << wins[i].width
                     << ",\"height\":" << wins[i].height
                     << ",\"frames\":" << wins[i].frames_presented << "}"
                     << (i + 1 < wins.size() ? "," : "");
            }
            body << "]";
            resp = http_response(200, "OK", body.str());
        } else {
            resp = http_response(404, "Not Found", "{\"error\":\"not_found\"}");
        }

        send(client, resp.c_str(), static_cast<int>(resp.size()), 0);
        closesocket(client);
    }

    closesocket(listen_sock);
    guest_bridge.stop();
    pro_audio.stop();
    audio.shutdown();
    clipboard.stop();
    compositor.stop();
    WSACleanup();
    return 0;
}
