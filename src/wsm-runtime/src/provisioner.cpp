#include "wsm/child_processes.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/setup_assistant.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/setup_memory.hpp"
#include "wsm/qemu_extra_args.hpp"
#include "wsm/guest_app_path.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/recovery_script.hpp"
#include "wsm/setup_resume.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/vm_health.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/drive_kind.hpp"
#include "wsm/vm_guest_detect.hpp"
#include "wsm/macos27.hpp"
#include "wsm/setup_messages.hpp"
#include "wsm/graphics_fallback.hpp"

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <random>
#include <sstream>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o.push_back('\\'); o.push_back(c); }
        else if (c == '\n') o += "\\n";
        else if (static_cast<unsigned char>(c) >= 0x20) o.push_back(c);
    }
    return o;
}

// Colour-coded result channel. Recovery has no network and no shared disk, so a command's
// outcome is reported by painting Terminal's window green (success) or red (failure), which
// the host reads from a QMP screendump. Robust across fonts, languages and resolutions.
// Typed before every Recovery command (Terminal may have been reopened), so kept short: each
// character is a keystroke through the virtual USB keyboard.
constexpr const char* kColourFns =
    "F(){ printf \"\\033[$1m\\033[2J\\033[3J\\033[H\";i=0;while [ $i -lt 40 ];do printf '%130s\\n' '';i=$((i+1));done;printf '\\033[0m';};"
    "G(){ F 42;};R(){ F 41;};";

// Garbled (magenta): the typed command never ran because keystrokes were lost and Bash
// couldn't parse what arrived (#170); it is typed again, slower.
enum class Verdict { None, Green, Red, Garbled };
std::string read_all(const std::string& path);

} // namespace

const char* prov_state_name(ProvState s) {
    switch (s) {
        case ProvState::Idle: return "idle";
        case ProvState::Preparing: return "preparing";
        case ProvState::Downloading: return "downloading";
        case ProvState::CreatingRuntime: return "creating";
        case ProvState::BootingRecovery: return "booting";
        case ProvState::PreparingDisk: return "disk";
        case ProvState::CopyingInstaller: return "copying";
        case ProvState::Installing: return "installing";
        case ProvState::FirstBoot: return "first_boot";
        case ProvState::Finishing: return "finishing";
        case ProvState::Ready: return "ready";
        case ProvState::Failed: return "failed";
    }
    return "unknown";
}

Provisioner::Provisioner(std::string root) : root_(std::move(root)) {
    vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\wsm-default";
    reims_ctl_ = root_ + "\\cache\\cargo\\bin\\reims-ctl.exe";
    qemu_img_ = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
    share_dir_ = root_ + "\\fs";
    if (fs::exists(root_ + "\\runtime\\config\\runtime-ready.json")) {
        snap_.state = ProvState::Ready; snap_.percent = 100; snap_.title = "macOS is ready";
    }
}

Provisioner::~Provisioner() { if (worker_.joinable()) worker_.detach(); }

void Provisioner::log(const std::string& line) const {
    fs::create_directories(root_ + "\\logs");
    std::ofstream f(root_ + "\\logs\\provision.log", std::ios::app);
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[32]; snprintf(ts, sizeof(ts), "%02d:%02d:%02d ", st.wHour, st.wMinute, st.wSecond);
    f << ts << line << "\n";
}

void Provisioner::set(ProvState s, double pct, const std::string& title, const std::string& detail) {
    std::lock_guard<std::mutex> l(mu_);
    snap_.state = s; snap_.percent = pct; snap_.title = title; snap_.detail = detail;
    log(std::string("[") + prov_state_name(s) + "] " + title + (detail.empty() ? "" : " — " + detail));
}

void Provisioner::fail(const std::string& why) {
    {
        std::lock_guard<std::mutex> l(mu_);
        snap_.state = ProvState::Failed; snap_.error = why;
    }
    log("[failed] " + why);
}

ProvSnapshot Provisioner::snapshot() const { std::lock_guard<std::mutex> l(mu_); return snap_; }

std::string Provisioner::to_json() const {
    auto s = snapshot();
    std::ostringstream o;
    o << "{\"state\":\"" << prov_state_name(s.state) << "\",\"percent\":" << s.percent
      << ",\"title\":\"" << esc(s.title) << "\",\"detail\":\"" << esc(s.detail)
      << "\",\"error\":\"" << esc(s.error) << "\",\"busy\":" << (running_ ? "true" : "false") << "}";
    return o.str();
}

// ---------------------------------------------------------------- discovery

ProvPlan Provisioner::plan() const {
    ProvPlan p;
    const auto whpx = wsm::core::probe_whpx(true);
    // An arm64 PC's hypervisor runs no x86-64 guest: macOS runs emulated there, without WHPX.
    p.emulated = wsm::core::runtime_emulated();
    p.whpx_ready = p.emulated || (whpx.hypervisor_present && whpx.partition_create_verified);
    p.whpx_problem = p.whpx_ready ? "" : wsm::core::whpx_unavailable_message(whpx);
    std::error_code ec;
    fs::path inst = fs::path(root_) / "runtime" / "reims-ctl" / "installers";
    for (auto& e : fs::directory_iterator(inst, ec)) {
        auto n = e.path().filename().string();
        // A complete offline installer image is 13-20 GB; a partial download ends in .part.
        if (n.find("-offline-installer.img") != std::string::npos && n.find(".part") == std::string::npos &&
            e.file_size(ec) > 10ull * 1000 * 1000 * 1000) {
            p.reuse_installer = true; p.installer_path = e.path().string();
            if (n.rfind("macOS-", 0) == 0) {
                auto rest = n.substr(6);
                auto dash = rest.find('-');
                p.macos_name = "macOS " + rest.substr(0, dash) + " " + rest.substr(dash + 1, rest.find('-', dash + 1) - dash - 1);
            }
        }
    }
    if (!p.reuse_installer) {
        std::ifstream cfg(root_ + "\\runtime\\config\\installer-path.txt", std::ios::binary);
        std::string line;
        std::getline(cfg, line);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) {
            const fs::path external = fs::u8path(line);
            const auto name = external.filename().string();
            if (name.find("-offline-installer.img") != std::string::npos && fs::is_regular_file(external, ec) &&
                fs::file_size(external, ec) > 10ull * 1000 * 1000 * 1000) {
                p.reuse_installer = true;
                p.installer_path = external.string();
                if (name.rfind("macOS-", 0) == 0) {
                    auto rest = name.substr(6);
                    auto dash = rest.find('-');
                    p.macos_name = "macOS " + rest.substr(0, dash) + " " + rest.substr(dash + 1, rest.find('-', dash + 1) - dash - 1);
                }
            }
        }
    }
    p.download_bytes = p.reuse_installer ? 0 : 19700000000ull;
    p.disk_needed_bytes = (p.reuse_installer ? 0 : 19700000000ull) + 40000000000ull;
    const auto storage = runtime_storage_path(root_);
    p.drive = storage.root_name().string();
    ULARGE_INTEGER freeb{};
    if (GetDiskFreeSpaceExW(storage.c_str(), &freeb, nullptr, nullptr)) p.free_bytes = freeb.QuadPart;
    p.minutes = p.reuse_installer ? 45 : 75;
    p.drive_kind = drive_kind(p.drive);
    if (p.drive_kind == "hdd" || p.drive_kind == "usb") {
        p.minutes = p.reuse_installer ? 100 : 130;   // measured: 80 min for the 92 % step alone on USB
        p.fast_drive = faster_drive_with_space(p.drive, p.disk_needed_bytes + 5000000000ull, &p.fast_drive_kind, &p.fast_drive_free);
    }
    if (p.emulated) p.minutes *= 4;
    return p;
}

// ---------------------------------------------------------------- process helpers

// What QEMU said when it exited at start, as something the user can act on. Without this every
// start failure read "didn't start" and people waited or retried forever (no Vulkan driver:
// the 42 % report; WHPX refusing the virtual CPU: issue #138).
static std::string start_failure_text(const std::string& out, const std::string& fallback);
static std::string start_failure(const std::string& out, const std::string& fallback) {
    return start_failure_text(out, fallback) + wsm::runtime::nested_vm_note();
}
static std::string start_failure_text(const std::string& out, const std::string& fallback) {
    if (out.find("Unable to find a Vulkan driver") != std::string::npos || out.find("rt-refused-vulkan") != std::string::npos ||
        out.find("vkCreateInstance failed") != std::string::npos) {
        // WSM's runtime is an x64 program there, which loads x64 Vulkan drivers only: Microsoft's
        // compatibility pack brings one over Direct3D 12.
        if (wsm::core::host_is_arm64())
            return "WSM's macOS graphics need Vulkan, which this ARM PC doesn't offer to x64 programs yet. Install "
                   "\"OpenCL, OpenGL, and Vulkan Compatibility Pack\" from the Microsoft Store and the latest graphics "
                   "driver for this PC, restart Windows and try again.";
        return "This PC's graphics driver has no Vulkan support, which WSM's macOS graphics need. Install the latest "
               "driver for your graphics card from Intel, AMD or NVIDIA (not \"Microsoft Basic Display Adapter\"), "
               "restart Windows and try again.";
    }
    if (out.find("Failed to create a virtual processor") != std::string::npos ||
        out.find("Failed to enable nested virtualization") != std::string::npos)
        return "Windows refused to create the virtual CPU. Turn on virtualization (Intel VT-x / AMD SVM) in the BIOS, "
               "make sure Windows Hypervisor Platform is on and Windows is up to date, then restart and try again.";
    if (out.find("not enough memory") != std::string::npos || out.find("Cannot allocate memory") != std::string::npos ||
        out.find("failed to allocate") != std::string::npos)
        return "Windows didn't have enough free memory to start macOS. Close other programs or lower the memory in "
               "Settings > Resources, then try again.";
    return fallback;
}

int Provisioner::reims(const std::string& args, std::string* out) const {
    // Before any start: another program on the SSH port would make QEMU's forward fail (setup
    // then waited 20 minutes at 96% for a sign-in that could never connect).
    if (args.rfind("start ", 0) == 0 && !vm_running()) {
        const int current = runtime_ssh_port(root_, vm_);
        if (!tcp_port_free(current)) {
            const int next = pick_free_ssh_port(current);
            if (next > 0 && next != current && reims("set " + vm_ + " --ssh-port " + std::to_string(next)) == 0)
                log("SSH port " + std::to_string(current) + " is used by another program; using " + std::to_string(next));
        }
    }
    std::string cmd = "\"" + reims_ctl_ + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    // An empty input: with wsmd's own (a background service has none worth reading) the macOS
    // download in `reims-ctl create` waited on it forever and setup stuck at 2 %.
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    // reims-ctl keeps its VMs and downloads under XDG_DATA_HOME; QEMU must never open a visible window.
    std::string env_data = root_ + "\\runtime", env_cache = root_ + "\\cache";
    SetEnvironmentVariableA("XDG_DATA_HOME", env_data.c_str());
    SetEnvironmentVariableA("XDG_CACHE_HOME", env_cache.c_str());
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL started = wsm::runtime::create_owned_process_a(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, root_.c_str(), &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(rd); CloseHandle(wr);
        log("could not start reims-ctl: " + std::to_string(GetLastError()));
        return -1;
    }
    CloseHandle(wr);
    std::string acc; char chunk[4096]; DWORD n = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &n, nullptr) && n) {
        acc.append(chunk, n);
        // Surface download progress lines ("... 41% ...") to the wizard.
        auto pct = acc.rfind('%');
        if (pct != std::string::npos && pct >= 2) {
            size_t b = pct; while (b > 0 && (isdigit(static_cast<unsigned char>(acc[b - 1])) || acc[b - 1] == '.')) --b;
            if (b < pct) {
                double v = atof(acc.substr(b, pct - b).c_str());
                std::lock_guard<std::mutex> l(mu_);
                // reims-ctl reports percentages for individual download/verification steps,
                // not the total installer. They can legitimately return to zero.
                if (snap_.state == ProvState::Downloading && v >= 0 && v <= 100) {
                    snap_.detail = "Current download step: " + acc.substr(b, pct - b) +
                        "% (the download has several steps)";
                }
            }
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    log("reims-ctl " + args + " -> " + std::to_string(code) + "\n" + acc.substr(acc.size() > 4000 ? acc.size() - 4000 : 0));
    if (code != 0 && args.rfind("start ", 0) == 0) {
        // A GPU below reims-vgpu's floor (Intel Iris Xe lacks shaderInt64, #193) makes QEMU exit
        // at once, which stopped setup at 42 %. VMware SVGA draws on every PC: set up on it, and
        // Settings > Graphics says why (graphics_fallback.hpp). Never for macOS 27.
        std::string tail;
        {
            std::ifstream f(vm_dir_ + "\\logs\\qemu.log", std::ios::binary);
            tail.assign(std::istreambuf_iterator<char>(f), {});
            if (tail.size() > 65536) tail.erase(0, tail.size() - 65536);
        }
        std::string toml;
        {
            std::ifstream f(vm_dir_ + "\\vm.toml", std::ios::binary);
            toml.assign(std::istreambuf_iterator<char>(f), {});
        }
        const auto fault = wsm::runtime::gpu_fault_in_log(acc + tail);
        if (fault == wsm::runtime::GpuFault::BelowFloor && wsm::runtime::toml_graphics(toml) == "reims-vgpu" &&
            !fs::exists(vm_dir_ + "\\" + wsm::runtime::kRecoveryOpenCore) &&
            reims("set " + vm_ + " --graphics vmware-svga") == 0) {
            log("this GPU is below WSM's GPU acceleration floor; setting up with compatible graphics (VMware SVGA)");
            std::ofstream(root_ + "\\runtime\\config\\graphics-fallback.json", std::ios::trunc)
                << "{\"reason\":\"below-floor\",\"time\":" << static_cast<long long>(time(nullptr)) << "}\n";
            return reims(args, out);
        }
    }
    if (out) *out = acc;
    return static_cast<int>(code);
}

bool Provisioner::vm_running() const {
    std::string resp;
    return wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").execute("{\"execute\":\"query-status\"}", resp, 1500);
}

bool Provisioner::recover_paused_setup_vm() {
    std::string response;
    if (!wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").execute("{\"execute\":\"query-status\"}", response, 1500)) return false;
    const auto state = qmp_status_name(response);
    if (!unexpected_setup_stop(state)) return false;
    if (state == "io-error") {
        // Nearly always a full drive on Windows: say so, with numbers.
        if (out_of_space(4ull * 1000 * 1000 * 1000)) return true;
        fail("The macOS disk reported an I/O error. Check free space and save a diagnostic report before retrying.");
        return true;
    }
    if (++setup_crash_restarts_ > 6) {
        fail("The macOS runtime repeatedly stopped during setup. Your installer and disk are preserved; save a diagnostic report.");
        return true;
    }
    log("setup runtime stopped (" + state + "); restarting the existing disk, attempt " + std::to_string(setup_crash_restarts_));
    if (reims("stop " + vm_ + " --force") != 0 || reims("start " + vm_) != 0)
        fail("WSM couldn't restart the stopped macOS runtime. Your installer and disk are preserved.");
    return true;
}

// Free bytes where the runtime's disk lives (a junction may point at another drive).
uint64_t Provisioner::runtime_free_bytes() const {
    ULARGE_INTEGER freeb{};
    std::wstring dir = fs::path(vm_dir_).wstring();
    std::error_code ec;
    if (!fs::exists(vm_dir_, ec)) dir = runtime_storage_path(root_).wstring();
    if (GetDiskFreeSpaceExW(dir.c_str(), &freeb, nullptr, nullptr)) return freeb.QuadPart;
    return UINT64_MAX;
}

// Issue #117: setup carried on with a nearly full drive; QEMU then paused the disk (ENOSPC) and
// the wizard sat at the same percentage with no explanation. Stop with a clear message instead.
bool Provisioner::out_of_space(uint64_t reserve_bytes) {
    const uint64_t free_now = runtime_free_bytes();
    if (free_now == UINT64_MAX || free_now >= reserve_bytes) return false;
    const auto drive = runtime_storage_path(root_).root_name().string();
    char gb[32]; snprintf(gb, sizeof(gb), "%.1f", static_cast<double>(free_now) / 1e9);
    char need[32]; snprintf(need, sizeof(need), "%.0f", static_cast<double>(reserve_bytes) / 1e9);
    fail("The drive " + drive + " is almost full (" + gb + " GB free). Free at least " + need +
         " GB, then open WSM to continue setup. Everything downloaded so far is kept.");
    return true;
}

uint64_t Provisioner::disk_bytes() const {
    std::error_code ec; auto s = fs::file_size(vm_dir_ + "\\disk.qcow2", ec); return ec ? 0 : s;
}

bool Provisioner::screen_dump(std::vector<uint8_t>& rgb, int& w, int& h) const {
    std::string ppm = root_ + "\\cache\\tmp\\prov_screen.ppm", err;
    fs::create_directories(root_ + "\\cache\\tmp");
    if (!wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").capture_screendump_ppm(ppm, err)) return false;
    std::ifstream f(ppm, std::ios::binary);
    std::string magic; int maxv = 0;
    f >> magic >> w >> h >> maxv; f.get();
    if (magic != "P6" || w <= 0 || h <= 0) return false;
    rgb.resize(static_cast<size_t>(w) * h * 3);
    f.read(reinterpret_cast<char*>(rgb.data()), rgb.size());
    return static_cast<size_t>(f.gcount()) == rgb.size();
}

double Provisioner::screen_fraction_nonblack() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return -1;
    size_t lit = 0, total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; i += 7) if (px[i * 3] + px[i * 3 + 1] + px[i * 3 + 2] > 60) ++lit;
    return static_cast<double>(lit) / (total / 7.0);
}

static Verdict read_verdict(const std::vector<uint8_t>& px, int w, int h) {
    size_t green = 0, red = 0, magenta = 0, total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; i += 3) {
        int r = px[i * 3], g = px[i * 3 + 1], b = px[i * 3 + 2];
        // Relative, so any Terminal theme works (Tahoe's Recovery paints a muted 108,170,113).
        if (g > 120 && g > r + 40 && g > b + 40) ++green;
        else if (r > 140 && r > g + 50 && r > b + 50) ++red;
        else if (r > 110 && b > 110 && r > g + 40 && b > g + 40) ++magenta;
    }
    double gf = green / (total / 3.0), rf = red / (total / 3.0), mf = magenta / (total / 3.0);
    if (gf > 0.04 && gf > rf && gf > mf) return Verdict::Green;
    if (rf > 0.04 && rf > mf) return Verdict::Red;
    if (mf > 0.04) return Verdict::Garbled;
    return Verdict::None;
}

bool Provisioner::guest_shell(const std::string& cmd, const std::string& failure_log) {
    wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
    // Paint neutral first so a stale green from a previous command can't be misread.
    const std::string failure = failure_log.empty() ? "R" :
        "{ R; printf '\\033[H'; tail -n 20 '" + failure_log + "'; }";
    // Bash parses the whole line, subshell included, before it runs any of it, so WSM_RAN is set only
    // when every keystroke arrived well enough to parse. The check typed after it paints
    // magenta when it wasn't: setup retypes the command slower instead of waiting out the
    // timeout for a verdict that never comes (#170). The check waits in the terminal's input
    // until the command ends, so the command reads /dev/null rather than the terminal.
    std::string line = std::string(kColourFns) + " printf '\\033[0m'; printf '\\033[2J\\033[3J\\033[H'; WSM_RAN=1 &&\n( " +
                       cmd + "\n) </dev/null && G || " + failure + "\n[ -n \"$WSM_RAN\" ] || F 45";
    log("guest$ " + cmd);
    // Keystrokes reach the guest after type_ascii_text returns, so the previous command's green
    // could still be on screen when the next verdict is read, and pass a command that hadn't
    // even run yet. Clear to neutral first and wait until the screen really shows no verdict.
    // (The leading empty line also absorbs a keystroke lost while Terminal's window comes up.)
    // The colour functions come first too, so the check can paint even if the line lost them.
    const uint32_t pace = 12u * static_cast<uint32_t>(type_pace_);
    if (!q.type_ascii_text("\nunset WSM_RAN; " + std::string(kColourFns) + " printf '\\033[0m\\033[2J\\033[3J\\033[H'\n", pace, pace)) {
        log("failed to send Recovery Terminal reset command");
        return false;
    }
    for (int i = 0; i < 60; ++i) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (screen_dump(px, w, h) && read_verdict(px, w, h) == Verdict::None) break;
        Sleep(1000);
    }
    if (!q.type_ascii_text(line + "\n", pace, pace)) {
        log("failed to send Recovery Terminal command");
        return false;
    }
    return true;
}

// Waits for the colour verdict of the last guest_shell command.
static Verdict wait_verdict(Provisioner* self, const std::function<bool(std::vector<uint8_t>&, int&, int&)>& dump,
                            int timeout_s, const std::function<void(int)>& tick) {
    int last_wake = -60;
    for (int t = 0; t < timeout_s; t += 3) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (dump(px, w, h)) {
            auto v = read_verdict(px, w, h);
            if (v != Verdict::None) return v;
            // Recovery turns the display off after ~10 idle minutes, which hides the verdict of a
            // long command (the installer copy from a hard disk or USB drive takes longer). Wake
            // it the way step_wait_first_boot does: move the pointer, then Shift (types nothing).
            size_t lit = 0, n = 0;
            for (int y = 0; y < h; y += 8)
                for (int x = 0; x < w; x += 8, ++n) {
                    const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
                    if (p[0] > 16 || p[1] > 16 || p[2] > 16) ++lit;
                }
            if (n && lit * 20 <= n && t - last_wake >= 30) {
                last_wake = t;
                wsm::core::QmpUnixClient q(self->vm_dir() + "\\qmp.sock");
                std::string response;
                q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":["
                          "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":1000}},"
                          "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":1000}}]}}", response);
                q.send_key_qcode("shift");
                Sleep(1500);
                continue;   // re-read the woken screen at once
            }
        }
        if (tick) tick(t);
        Sleep(3000);
    }
    return Verdict::None;
}

bool Provisioner::wait_for_marker(const std::string&, int, const std::function<void(int)>&) { return false; }

// Recovery's menu bar is at the top; Utilities > Terminal is the third item of the Utilities menu.
// Positions are fractions of the guest display, so they hold at any resolution. Each attempt is
// verified through the colour channel before anything destructive runs.
// Terminal's window: its slate background (about 38,44,56) over a real part of the screen.
// Recovery itself is neutral grey and Apple's setup screens don't use this colour, so nothing is
// ever typed into the installer's or Recovery's own windows.
bool Provisioner::terminal_visible() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return false;
    size_t hit = 0, n = 0;
    for (int y = 0; y < h; y += 6)
        for (int x = 0; x < w; x += 6, ++n) {
            const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
            if (std::abs(p[0] - 38) <= 9 && std::abs(p[1] - 44) <= 9 && std::abs(p[2] - 56) <= 9 && p[2] >= p[0] + 10) ++hit;
        }
    return n && hit * 20 > n;   // > 5 % of the screen
}

// Recovery (the installer's, or the installed disk's): Utilities > Terminal by its shortcut
// (Shift+Cmd+T, any resolution), else through the menu. Verified twice: Terminal's window on
// screen before anything is typed, then a command's green verdict.
bool Provisioner::open_recovery_terminal() {
    wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    for (int attempt = 0; attempt < 4; ++attempt) {
        q.send_key_qcode("esc");
        Sleep(800);
        if (!q.send_key_combo({"shift", "meta_l", "t"}, 100)) log("couldn't send Recovery Terminal shortcut");
        Sleep(6000);
        if (!terminal_visible()) {
            q.send_mouse_click(static_cast<int>(122.0 / 872 * 32767), static_cast<int>(7.0 / 492 * 32767));
            Sleep(1200);
            q.send_mouse_click(static_cast<int>(125.0 / 872 * 32767), static_cast<int>(48.0 / 492 * 32767));
            Sleep(5000);
        }
        if (terminal_visible()) {
            // A previous interrupted command may have left Bash at a continuation prompt.
            q.send_key_combo({"ctrl", "c"}, 100);
            Sleep(3000);
            if (guest_shell("true") && wait_verdict(this, dump, 30, nullptr) == Verdict::Green) return true;
        }
        log("Terminal not confirmed, retrying");
        q.send_key_qcode("esc");
        Sleep(5000);
    }
    return false;
}

// ---------------------------------------------------------------- steps

bool Provisioner::step_create_runtime() {
    if (fs::exists(vm_dir_ + "\\vm.toml")) { log("reusing existing runtime definition"); return true; }
    auto p = plan();
    set(p.reuse_installer ? ProvState::CreatingRuntime : ProvState::Downloading, 2,
        p.reuse_installer ? "Preparing macOS" : "Downloading macOS from Apple",
        p.reuse_installer ? "Using the installer already on this PC" : "About 19.7 GB");
    // reims-util reuses a complete installer image in the downloads folder and resumes a partial one.
    std::string create_output;
    // The first macOS boot can speak Setup Assistant prompts before the account exists.
    // Keep only this VM silent during installation; enable its audio after offline setup.
    MEMORYSTATUSEX memory{}; memory.dwLength = sizeof(memory);
    const uint64_t host_mib = GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys / (1024 * 1024) : 16384;
    const uint64_t install_mib = host_mib >= 24 * 1024 ? 8192 : setup_memory_mib(host_mib);
    const std::string memory_arg = std::to_string(install_mib) + "M";
    // Use the discovered image explicitly: a newer Apple catalog must not turn a
    // reusable local installer into another full macOS download.
    const std::string source = p.reuse_installer
        ? " --installer \"" + p.installer_path + "\""
        : " --macos tahoe --offline";
    SYSTEM_INFO si{}; GetSystemInfo(&si);
    const int setup_cpus = si.dwNumberOfProcessors >= 16 ? 8 : si.dwNumberOfProcessors >= 12 ? 6 : 4;
    const int ssh_port = pick_free_ssh_port(kDefaultSshPort);
    int rc = reims("create wsm-default" + source + " --memory " + memory_arg + " --cpus " + std::to_string(setup_cpus) +
                   " --ssh-port " + std::to_string(ssh_port > 0 ? ssh_port : kDefaultSshPort) + " --network false --audio false", &create_output);
    if (rc != 0) {
        if (create_output.find("a VM named wsm-default already exists") != std::string::npos)
            fail("A WSM runtime with this name is already registered elsewhere. Save a diagnostic report so the existing runtime can be located safely.");
        else
            fail(wsm::runtime::create_failure_text(create_output));
        return false;
    }
    reims("set wsm-default --env REIMS_VGPU_WINDOW=1");
    // A Vulkan driver older than 1.3 is refused by reims-vgpu at the first start (#199): start on
    // compatible graphics (VMware SVGA) right away; Settings > Graphics can switch back later.
    {
        const auto gpu = wsm::core::probe_primary_gpu();
        if (wsm::runtime::vulkan_below_floor(gpu.vulkan_supported, static_cast<int>(gpu.vulkan_api_major), static_cast<int>(gpu.vulkan_api_minor)) &&
            reims("set wsm-default --graphics vmware-svga") == 0) {
            log("GPU below reims-vgpu's floor (Vulkan " + std::to_string(gpu.vulkan_api_major) + "." +
                std::to_string(gpu.vulkan_api_minor) + "): compatible graphics");
            std::ofstream(root_ + "\\runtime\\config\\graphics-fallback.json", std::ios::trunc) << "{\"reason\":\"below-floor\"}\n";
        }
    }
    // Keep the entire 128 GiB qcow2 L2 metadata table (16 MiB) in RAM during installation so
    // macOS's ~200 GB of install I/O never thrashes NTFS with metadata seeks.
    apply_install_io_profile();
    return true;
}

// While macOS installs: keep the qcow2 L2 table in memory and let Windows cache the writes
// without a flush for every fsync of the installer (each flush is a full disk cache flush on
// Windows: minutes of the 92 % step on SSDs, far more on hard disks). Install data is
// disposable: a host crash meanwhile means setup runs again, exactly as before. First boot
// (96 %) replaces these options with the runtime's own, which flush normally.
void Provisioner::apply_install_io_profile() {
    if (fs::exists(root_ + "\\runtime\\config\\runtime-ready.json") || vm_running()) return;
    const std::string toml = read_all(vm_dir_ + "\\vm.toml");
    if (toml.find("wsmpayload") != std::string::npos || toml.find("wsm-cap.sock") != std::string::npos) return;
    if (toml.find("cache.no-flush=on") != std::string::npos) return;
    reims("set " + vm_ + " --extra-args \"-set drive.disk.l2-cache-size=32M -set drive.disk.cache.no-flush=on\"");
}

bool Provisioner::step_boot_recovery(bool* setup_detected) {
    if (setup_detected) *setup_detected = false;
    set(ProvState::BootingRecovery, 42, "Starting the macOS installer");
    apply_install_io_profile();
    if (!vm_running()) {
        std::string out;
        if (reims("start wsm-default", &out) != 0) { fail(start_failure(out, "The macOS installer didn't start.")); return false; }
    }
    // Recovery's desktop is a mostly-dark full-screen picture; wait until it has drawn and settled.
    // On a retry of an already-installed macOS, sshd can answer while the screen is still on the
    // Apple boot logo (< 2% lit); detect that here so retries never time out at 42%.
    for (int t = 0; t < 600 * slow_; t += 5) {
        if (recover_paused_setup_vm()) {
            if (snapshot().state == ProvState::Failed) return false;
            Sleep(5000); continue;
        }
        if (t > 0 && t % 15 == 0 && ssh_ok(5000, false)) break;
        double lit = screen_fraction_nonblack();
        if (lit > 0.02) { Sleep(15000); break; }
        Sleep(5000);
        if (t >= 600 * slow_ - 5) { fail("The macOS installer didn't finish starting within " + std::to_string(10 * slow_) + " minutes."); return false; }
    }
    // If macOS is already installed on the disk, booting without Cmd+R lands on Setup Assistant
    // (e.g. Country) or the already-configured desktop/MiniBuddy (SSH reachable). Detect both
    // before open_recovery_terminal(), because sending Esc on Setup Assistant opens VoiceOver
    // Tutorial and makes Recovery Terminal retries fail.
    auto detect_installed_macos = [&](const char* phase) {
        if (ssh_ok(8000, false)) {
            log(std::string("booting recovery (") + phase + "): installed macOS account is already reachable; preserving disk and continuing sign-in");
            std::error_code ec;
            fs::remove(vm_dir_ + "\\wsm-installing", ec);
            if (setup_detected) *setup_detected = true;
            return true;
        }
        std::vector<uint8_t> frame; int fw = 0, fh = 0;
        if (screen_dump(frame, fw, fh)) {
            const auto first = recognize_setup_assistant(frame.data(), fw, fh);
            if (first.step != SetupAssistantStep::Unknown) {
                Sleep(2000);
                std::vector<uint8_t> confirm; int cw = 0, ch = 0;
                if (screen_dump(confirm, cw, ch) &&
                    recognize_setup_assistant(confirm.data(), cw, ch).step == first.step) {
                    log(std::string("booting recovery (") + phase + "): installed macOS Setup Assistant detected; preserving disk and continuing account setup");
                    std::error_code ec;
                    fs::remove(vm_dir_ + "\\wsm-installing", ec);
                    if (setup_detected) *setup_detected = true;
                    return true;
                }
            }
        }
        return false;
    };
    if (detect_installed_macos("pre-terminal")) return true;
    if (!open_recovery_terminal()) {
        // An already-installed macOS can finish booting while Recovery Terminal retries run.
        if (detect_installed_macos("post-terminal")) return true;
        fail("WSM couldn't take control of the macOS installer.");
        return false;
    }
    return true;
}

bool Provisioner::step_install() {
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    auto verdict = [this, &dump](int timeout, const char* step, const std::function<void(int)>& tick) {
        const auto result = wait_verdict(this, dump, timeout, tick);
        log(std::string(step) + " verdict: " + (result == Verdict::Green ? "success" : result == Verdict::Red ? "command failed" :
                                                result == Verdict::Garbled ? "typed command arrived garbled" : "no verdict before timeout"));
        if (result != Verdict::Green) {
            std::error_code ec;
            fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\installer-error-screen.ppm",
                          fs::copy_options::overwrite_existing, ec);
        }
        return result;
    };
    // Types a command and returns its verdict, or nothing when it couldn't be typed at all. A
    // command whose keystrokes arrived garbled never ran (see guest_shell); it is typed again
    // with slower keystrokes, twice at most (#170).
    auto run = [&](const std::string& cmd, const std::string& failure_log, int timeout, const char* step,
                   const std::function<void(int)>& tick) -> std::optional<Verdict> {
        for (int attempt = 0;; ++attempt) {
            if (!guest_shell(cmd, failure_log)) return std::nullopt;
            const auto result = verdict(timeout, step, tick);
            if (result != Verdict::Garbled || attempt == 2) return result;
            type_pace_ = attempt == 0 ? 3 : 6;
            log("typing Recovery commands " + std::to_string(type_pace_) + "x slower and sending it again");
            Sleep(2000);
        }
    };
    // Inspect structured diskutil data, not human-readable labels which vary across macOS
    // versions. The exact mount point and writable flag both have to match.
    const std::string pick_target =
        "V=; for c in '/Volumes/Macintosh HD' /Volumes/MacintoshHD; do "
        "I=$(diskutil info -plist \"$c\" 2>/dev/null) || continue; "
        "M=$(printf '%s' \"$I\" | plutil -extract MountPoint raw -o - - 2>/dev/null); "
        "W=$(printf '%s' \"$I\" | plutil -extract WritableVolume raw -o - - 2>/dev/null); "
        "[ \"$M\" = \"$c\" ] && [ \"$W\" = true ] && V=$c; done; [ -n \"$V\" ]";
    set(ProvState::PreparingDisk, 46, "Preparing the disk");
    // The system disk is the internal physical disk that holds neither OpenCore nor the installer.
    // If it already carries "Macintosh HD" with the Install app (an interrupted earlier run), keep it.
    const auto prepared = run(
        "if ( " + pick_target + " ); then true; "
        "elif [ -e '/Volumes/Macintosh HD' ] || [ -e /Volumes/MacintoshHD ]; then false; else "
        "T=; for d in $(diskutil list internal physical | grep '^/dev/disk' | cut -d' ' -f1); do "
        "diskutil list $d | grep -qE 'OPENCORE|Installer|RECOVERY' || T=$d; done; "
        "[ -n \"$T\" ] && diskutil eraseDisk APFS 'Macintosh HD' GPT $T; fi", {}, 180 * slow_, "disk preparation", nullptr);
    if (!prepared) { fail("WSM couldn't send the disk preparation command. Save a diagnostic report."); return false; }
    if (*prepared != Verdict::Green) { fail("The disk for macOS couldn't be prepared."); return false; }

    // Resolve the verified target: a mounted, writable volume (never a bare directory on the
    // read-only Recovery root, which is what made the old script fail with //Install.XXXX).
    const auto selected = run(pick_target, {}, 60 * slow_, "disk selection", nullptr);
    if (!selected) { fail("WSM couldn't check the prepared disk. Save a diagnostic report."); return false; }
    if (*selected != Verdict::Green) { fail("The prepared disk wasn't available to the installer."); return false; }

    set(ProvState::CopyingInstaller, 50, "Copying the installer", "This takes a few minutes");
    auto stage_script = read_all(root_ + "\\src\\wsm-guest\\provision\\wsm-stage-installer.sh");
    stage_script.erase(std::remove(stage_script.begin(), stage_script.end(), '\r'), stage_script.end());
    if (stage_script.empty()) { fail("The installer preparation script is missing. Repair the WSM installation."); return false; }
    const auto copied = run("(\n" + pick_target + " &&\n" + recovery_script_transfer(stage_script, "/tmp/wsm-stage-installer.sh") +
                " &&\nsh /tmp/wsm-stage-installer.sh \"$V\"\n) > /tmp/wsm-copy.log 2>&1",
                "/tmp/wsm-copy.log", 7200 * slow_, "installer copy", [this](int t) {
            std::lock_guard<std::mutex> l(mu_); snap_.percent = 50 + std::min(7.0, t / 60.0);
            snap_.detail = "Preparing the local installer; " + std::to_string(t / 60) + " min elapsed. Your downloaded installer is kept.";
        });
    if (!copied) { fail("WSM couldn't send the installer copy command. Save a diagnostic report."); return false; }
    if (*copied != Verdict::Green) { fail("The macOS installer couldn't be copied to the disk."); return false; }

    // License acceptance was given explicitly by the user in the setup wizard (recorded in
    // runtime\config\license-acceptance.json) before begin() could be called.
    set(ProvState::Installing, 58, "Installing macOS", "Your PC can be used normally meanwhile");
    // The stage script names the app it verified (on the target, or on the installer disk
    // when nothing had to be copied); an older script leaves only the target's app.
    const std::string install_cmd = pick_target + " && A=$(cat /tmp/wsm-installer-app 2>/dev/null); "
                "[ -x \"$A/Contents/Resources/startosinstall\" ] || A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app | head -1); "
                // startosinstall restarts the VM when it succeeds. If it refuses the no-copy app on
                // the installer disk, stage the normal copy onto the target and run that one.
                "[ -n \"$A\" ] && { \"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\" || "
                "{ case \"$A\" in \"$V\"/*) false;; esac && echo 'No-copy installer refused; copying it' && "
                "WSM_STAGE_COPY=1 sh /tmp/wsm-stage-installer.sh \"$V\" && A=$(cat /tmp/wsm-installer-app) && "
                "\"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\"; }; } > /tmp/wsm-install.log 2>&1";
    // startosinstall restarts the VM rather than painting a verdict, but a line that arrived
    // garbled paints magenta at once: watch for that briefly and type it again, slower.
    for (int attempt = 0;; ++attempt) {
        if (!guest_shell(install_cmd, "/tmp/wsm-install.log")) {
            fail("WSM couldn't start the macOS installation command. Save a diagnostic report."); return false;
        }
        bool garbled = false;
        for (int t = 0; t < 20 && !garbled; t += 2) {
            Sleep(2000);
            std::vector<uint8_t> px; int w = 0, h = 0;
            garbled = screen_dump(px, w, h) && read_verdict(px, w, h) == Verdict::Garbled;
        }
        if (!garbled) break;
        if (attempt == 2) { fail("WSM's typing into the macOS installer kept arriving garbled. Save a diagnostic report."); return false; }
        type_pace_ = attempt == 0 ? 3 : 6;
        log("installation command arrived garbled; typing it " + std::to_string(type_pace_) + "x slower and sending it again");
    }
    std::ofstream(vm_dir_ + "\\wsm-installing", std::ios::binary) << "startosinstall launched\n";
    return true;
}

bool Provisioner::step_wait_first_boot() {
    // startosinstall prepares, then restarts into the installer, which restarts several more
    // times. Progress is tracked by the disk's growth; completion is the first macOS boot that
    // stays up with the disk quiet.
    // On a resumed install the disk may already hold most or all of macOS (> 20 GiB). Anchor
    // growth to at most the ~20 GiB post-copy baseline so progress does not stay pinned at 58%.
    constexpr uint64_t kPostCopyBaseline = 20ull * 1024 * 1024 * 1024;
    const uint64_t start = std::min(disk_bytes(), kPostCopyBaseline);
    const auto began = std::chrono::steady_clock::now();
    int last_detail_minute = -1;
    int last_wake = -60;
    bool first_poll = true;
    bool saw_dark = false;          // a restart (dark boot screen) happened since the install began
    int card_since = -1;            // a Setup Assistant card has been on screen since
    int quiet_since = -1;           // the disk image has not grown since
    uint64_t last_size = disk_bytes();
    int last_trace_slot = -1;
    int dark_since = -1;            // the screen has stayed dark (< 5 % lit) since
    // A retry that finds macOS already fully written needs no long wait to tell a black first
    // boot from a running install: 10 minutes instead of 45.
    const int dark_limit = (disk_bytes() >= 36000000000ull ? 10 * 60 : 45 * 60) * slow_;
    uint64_t dark_size = 0;         // disk size when it went dark
    for (int t = 0; t < 4 * 3600 * slow_;) {
        if (!first_poll) {
            const int interval = t < 180 ? 5 : 10;
            Sleep(interval * 1000);
        }
        first_poll = false;
        t = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began).count());
        if (t / 60 != last_detail_minute) {
            last_detail_minute = t / 60;
            std::lock_guard<std::mutex> l(mu_);
            snap_.detail = "macOS is installing and may restart several times. Waiting for initial setup; " +
                           std::to_string(t / 60) + " min elapsed.";
        }
        if (!vm_running()) {  // the guest powered off rather than restarting: start it again
            log("runtime stopped during install; starting it again");
            reims("start wsm-default");
            continue;
        }
        if (recover_paused_setup_vm()) {
            if (snapshot().state == ProvState::Failed) return false;
            continue;
        }
        if (out_of_space(2ull * 1000 * 1000 * 1000)) return false;
        // Recognize a stable first-boot Setup Assistant screen before the Recovery error-color
        // heuristic. Country/Welcome screens can contain enough red pixels to look like the
        // synthetic failure verdict; a confirmed known setup screen is stronger evidence.
        std::vector<uint8_t> frame; int frame_w = 0, frame_h = 0;
        const bool captured = screen_dump(frame, frame_w, frame_h);
        const auto setup_screen = captured ? recognize_setup_assistant(frame.data(), frame_w, frame_h) : SetupAssistantAction{};
        if (captured) {
            const uint64_t size_now = disk_bytes();
            if (size_now != last_size) { last_size = size_now; quiet_since = -1; }
            else if (quiet_since < 0) quiet_since = t;
            size_t lit = 0, total = 0;
            for (size_t i = 0; i + 2 < frame.size(); i += 3 * 97) { ++total; if (frame[i] + frame[i + 1] + frame[i + 2] > 60) ++lit; }
            if (total && lit * 20 < total) saw_dark = true;          // < 5 % lit: boot or install screen
            // A first boot that never shows a picture: on some AMD PCs the installed macOS ran
            // (the disk kept changing) with a black screen for hours, so Setup Assistant was never
            // recognised and setup sat at 74-92 %. Recovery's screen works there. Once macOS is
            // fully written (>= 36 GB) and the screen has stayed dark for 45 minutes with the disk
            // barely growing, continue with the account setup from Recovery; SSH proves the result.
            const bool dark_now = total && lit * 20 < total;
            if (!dark_now) dark_since = -1;
            else if (dark_since < 0) { dark_since = t; dark_size = size_now; }
            if (dark_now && t - dark_since >= dark_limit && size_now >= 36000000000ull &&
                size_now < dark_size + 100000000ull) {
                log("first boot shows no picture for " + std::to_string(dark_limit / 60) + " min with macOS written (" + std::to_string(size_now / 1000000000ull) +
                    " GB); continuing with account setup from Recovery");
                std::error_code ec;
                fs::remove(vm_dir_ + "\\wsm-installing", ec);
                return true;
            }
            // Every 5 minutes, what the install is doing: the 92 % reports only ever had "took
            // longer than 4 hours", with no way to tell a slow install from a guest that stopped.
            if (t / 300 != last_trace_slot) {
                last_trace_slot = t / 300;
                char line[200];
                snprintf(line, sizeof(line), "install trace: %d min, disk %.1f GB, unchanged %d min, screen %d%% lit, %s",
                         t / 60, static_cast<double>(size_now) / 1e9, quiet_since >= 0 ? (t - quiet_since) / 60 : 0,
                         total ? static_cast<int>(lit * 100 / total) : 0,
                         setup_screen.step != SetupAssistantStep::Unknown ? "setup screen" : (saw_dark ? "restarted" : "no restart yet"));
                log(line);
            }
            const bool card = setup_screen.step == SetupAssistantStep::Unknown &&
                              setup_assistant_card_visible(frame.data(), frame_w, frame_h);
            if (!card) card_since = -1;
            else if (card_since < 0) card_since = t;
            if (card && saw_dark && t >= 8 * 60 * slow_ && t - card_since >= 90 * slow_ && quiet_since >= 0 && t - quiet_since >= 120 * slow_) {
                log("macOS initial setup detected (unrecognised Setup Assistant screen, disk quiet); starting WSM account setup");
                std::error_code ec;
                fs::remove(vm_dir_ + "\\wsm-installing", ec);
                return true;
            }
        }
        if (captured && setup_screen.step != SetupAssistantStep::Unknown) {
            Sleep(2000);
            std::vector<uint8_t> confirmation; int cw = 0, ch = 0;
            if (screen_dump(confirmation, cw, ch) &&
                recognize_setup_assistant(confirmation.data(), cw, ch).step == setup_screen.step) {
                log("macOS initial setup detected; starting WSM account setup");
                std::error_code ec;
                fs::remove(vm_dir_ + "\\wsm-installing", ec);
                return true;
            }
        }
        // Recovery paints a red verdict when startosinstall fails. A lit red screen is not a
        // successful first boot; keep the screen for diagnostics and stop instead of claiming 95%.
        const auto screen_verdict = captured ? read_verdict(frame, frame_w, frame_h) : Verdict::None;
        if (captured && screen_verdict == Verdict::None) {
            std::error_code ec;
            fs::create_directories(root_ + "\\logs", ec);
            fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\last-installer-screen.ppm",
                          fs::copy_options::overwrite_existing, ec);
        }
        if (captured && screen_verdict == Verdict::Red) {
            std::error_code ec;
            fs::remove(vm_dir_ + "\\wsm-installing", ec);
            fs::create_directories(root_ + "\\logs", ec);
            fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\installer-error-screen.ppm",
                          fs::copy_options::overwrite_existing, ec);
            fail("The macOS installer reported an error before first boot. Save a diagnostic report.");
            return false;
        }
        uint64_t now = disk_bytes();
        const uint64_t grown_bytes = now > start ? now - start : 0;
        // From startosinstall to first boot the disk grows ~38 GB on Tahoe (~19 GB preparing, ~19 GB
        // installing; measured on the D: test runs, with and without the staged copy). The old
        // 14 GB divisor reached 92 % after a third of the install and then sat there for an hour.
        double grown = static_cast<double>(grown_bytes) / (36.0 * 1024 * 1024 * 1024);
        {
            std::lock_guard<std::mutex> l(mu_);
            snap_.percent = std::max(snap_.percent, std::min(92.0, 58 + grown * 34));
        }
        // A quiet qcow2 may still be actively written within already allocated blocks. Recovery
        // Terminal remaining on screen means startosinstall has not reached first boot yet.
        // File size and a lit screen do not prove installation has completed. Wake a sleeping
        // display and wait for a positively recognised initial setup screen instead.
        if (captured && t - last_wake >= 60 && screen_fraction_nonblack() <= 0.05) {
            last_wake = t;
            // Some Tahoe screens ignore Shift alone while asleep. Move the pointer without
            // clicking anything, then wake the keyboard, as confirmed in issue #42.
            wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
            std::string response;
            q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":["
                      "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":1000}},"
                      "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":1000}}]}}", response);
            q.send_key_qcode("shift");
        }
    }
    fail("Installing macOS took longer than " + std::to_string(4 * slow_) + " hours and was stopped." + wsm::runtime::nested_vm_note());
    return false;
}

// ---------------------------------------------------------------- first-boot setup
//
// After the install, macOS would stop at Setup Assistant with no account WSM can use. The
// fix runs offline, from the installed disk's own Recovery (no installer image needed, so it
// also works after the installer was cleaned up):
//   payload folder on Windows -> QEMU virtual FAT USB stick "WSMPAYLOAD"
//   reboot holding Cmd+R (tapped: OpenCore's KeySupport forgets keys that don't repeat)
//   Terminal via Shift+Cmd+T -> sh wsm-offline-setup.sh -> green/red verdict
//   normal boot -> auto-login -> SSH with the new key proves it.

namespace {

int run_quiet(const std::string& cmdline, DWORD timeout_ms) {
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::string cl = cmdline;
    if (!wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 255);
    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

int run_quiet_capture(const std::string& cmdline, DWORD timeout_ms, std::string& out) {
    out.clear();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul; si.hStdOutput = wr; si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::string cl = cmdline;
    BOOL started = wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    CloseHandle(wr);
    if (!started) { CloseHandle(rd); return -1; }
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 255);
    DWORD avail = 0;
    while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0 && out.size() < 512) {
        char buf[256];
        DWORD got = 0;
        const DWORD want = std::min<DWORD>(avail, sizeof(buf));
        if (!ReadFile(rd, buf, want, &got, nullptr) || got == 0) break;
        out.append(buf, got);
    }
    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(rd);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return static_cast<int>(code);
}

std::string read_all(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// /etc/kcpassword: the auto-login password, NUL-terminated, padded to 12 bytes, XORed with
// Apple's fixed key.
std::string kcpassword(const std::string& pw) {
    static const unsigned char key[] = {0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F};
    std::string b = pw + '\0';
    while (b.size() % 12) b.push_back('\0');
    for (size_t i = 0; i < b.size(); ++i) b[i] = static_cast<char>(static_cast<unsigned char>(b[i]) ^ key[i % sizeof(key)]);
    return b;
}

} // namespace

bool Provisioner::make_payload(std::string& dir, std::string& err) {
    if (!ssh_tools_available()) { err = ssh_tools_missing_message(); return false; }
    const std::string guest = root_ + "\\runtime\\config\\guest";
    const std::string key = guest + "\\id_ed25519", pwfile = guest + "\\password";
    std::error_code ec;
    fs::create_directories(guest, ec);
    // The runtime's SSH key: made once, on this PC, never shipped.
    if (!fs::exists(key, ec)) {
        int rc = run_quiet(ssh_tool_command("ssh-keygen") + " -q -t ed25519 -N \"\" -C wsm-runtime -f \"" + key + "\"", 60000);
        if (rc != 0 || !fs::exists(key + ".pub", ec)) { err = "Windows' OpenSSH client (ssh-keygen) isn't available."; return false; }
    }
    // OpenSSH refuses a private key other accounts can read.
    if (ssh_private_key_path(root_).empty()) { err = "WSM couldn't protect its private SSH key."; return false; }
    // The runtime account's password (only for auto-login; WSM itself logs in with the key).
    std::string pw = read_all(pwfile);
    while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r' || pw.back() == ' ')) pw.pop_back();
    if (pw.empty()) {
        static const char cs[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz23456789";
        std::random_device rd;   // MSVC: rand_s, a CSPRNG
        for (int i = 0; i < 20; ++i) pw.push_back(cs[rd() % (sizeof(cs) - 1)]);
        std::ofstream(pwfile, std::ios::binary | std::ios::trunc) << pw;
    }
    dir = root_ + "\\cache\\tmp\\wsm-payload";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::ofstream(dir + "\\authorized_keys", std::ios::binary) << read_all(key + ".pub");
    std::ofstream(dir + "\\password", std::ios::binary) << pw;
    std::string kc = kcpassword(pw);
    std::ofstream(dir + "\\kcpassword", std::ios::binary).write(kc.data(), static_cast<std::streamsize>(kc.size()));
    fs::copy_file(root_ + "\\src\\wsm-guest\\provision\\wsm-offline-setup.sh", dir + "\\wsm-offline-setup.sh",
                  fs::copy_options::overwrite_existing, ec);
    if (ec) { err = "WSM's setup files are missing. Reinstall WSM."; return false; }
    return true;
}

// While setup drives the runtime, nothing else may start it (RuntimeHost checks this file).
Provisioner::SetupLock::SetupLock(const std::string& root) : path_(root + "\\runtime\\config\\setup-running") {
    std::error_code ec;
    fs::create_directories(fs::path(path_).parent_path(), ec);
    std::ofstream(path_) << "setup\n";
}
Provisioner::SetupLock::~SetupLock() { std::error_code ec; fs::remove(path_, ec); }

// Power off, wait until that QEMU is really gone (it holds the SSH port and the disk for a
// moment after the stop), then start; a start that fails is retried.
bool Provisioner::restart_vm() {
    reims("stop " + vm_ + " --force");
    for (int i = 0; i < 30 && vm_running(); ++i) Sleep(1000);
    Sleep(3000);
    for (int t = 0; t < 4; ++t) {
        if (reims("start " + vm_) == 0) return true;
        log("start failed, retrying");
        reims("stop " + vm_ + " --force");
        Sleep(5000);
    }
    return false;
}

bool Provisioner::boot_into_recovery() {
    wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
    auto key_events = [&](bool down, std::initializer_list<const char*> keys) {
        std::string ev;
        for (const char* k : keys)
            ev += std::string(ev.empty() ? "" : ",") + "{\"type\":\"key\",\"data\":{\"down\":" + (down ? "true" : "false") +
                  ",\"key\":{\"type\":\"qcode\",\"data\":\"" + k + "\"}}}";
        std::string r;
        q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + ev + "]}}", r, 1000);
    };
    auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) { return screen_dump(p, w, h); };
    for (int attempt = 0; attempt < 4; ++attempt) {   // the Cmd+R tap misses about half the time
        if (!restart_vm()) return false;
        // QEMU's socket is up within a second; tap Cmd+R through OpenCore's start (25 s).
        for (int i = 0; i < 50; ++i) { std::string r; if (q.execute("{\"execute\":\"query-status\"}", r, 500)) break; Sleep(200); }
        auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(25)) {
            key_events(true, {"meta_l", "r"});
            Sleep(40);
            key_events(false, {"r"});
            Sleep(40);
        }
        key_events(false, {"meta_l"});
        // Recovery takes ~60-100 s. Wait until the screen is lit and has stopped changing (the
        // boot progress bar moves; Recovery's options window sits still), then open Terminal by
        // its shortcut. Nothing is typed until a window has visibly appeared, so keystrokes can
        // never land in Recovery's options window (Enter there would start a restore flow).
        auto signature = [&](uint64_t& sig) {
            std::vector<uint8_t> px; int w = 0, h = 0;
            if (!screen_dump(px, w, h)) return false;
            uint64_t s = 1469598103934665603ull; size_t lit = 0, n = 0;
            std::vector<bool> seen(4096, false);
            int colours = 0;
            for (int y = 0; y < h; y += 8)
                for (int x = 0; x < w; x += 8, ++n) {
                    const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
                    s = (s ^ (p[0] >> 3) ^ ((p[1] >> 3) << 5) ^ ((p[2] >> 3) << 10)) * 1099511628211ull;
                    if (p[0] + p[1] + p[2] > 60) ++lit;
                    int q = (p[0] >> 4) << 8 | (p[1] >> 4) << 4 | (p[2] >> 4);
                    if (!seen[q]) { seen[q] = true; ++colours; }
                }
            // 0 = not a UI yet: mostly black (Apple logo), or a plain screen (the firmware's grey
            // one right after the Cmd+R start). Recovery has a gradient, a window and icons.
            sig = (n && lit * 20 > n && colours >= 24) ? s : 0;
            return true;
        };
        uint64_t prev = 0;
        int settled = 0;
        bool opened = false;
        for (int t = 0; t < 300 * slow_ && !opened; t += 5) {
            Sleep(5000);
            uint64_t sig = 0;
            bool got = signature(sig);
            log("recovery wait " + std::to_string(t) + " s: " + (!got ? "no screen" : sig == 0 ? "not a UI yet" : "UI") +
                ", still " + std::to_string(sig != 0 && sig == prev ? settled + 1 : 0));
            if (!got || sig == 0) { settled = 0; prev = 0; continue; }
            settled = (sig == prev) ? settled + 1 : 0;
            prev = sig;
            if (settled < 3) continue;                           // unchanged for 15 s
            for (int tries = 0; tries < 3 && !opened; ++tries) {
                uint64_t before = sig, after = 0;
                q.send_key_qcode("esc");
                Sleep(800);
                if (!q.send_key_combo({"shift", "meta_l", "t"}, 100)) log("couldn't send Recovery Terminal shortcut");
                Sleep(6000);
                signature(after);
                bool term = terminal_visible();
                log(std::string("terminal shortcut: screen ") + (after != before ? "changed" : "unchanged") + ", terminal " + (term ? "seen" : "not seen"));
                if (after != 0 && after != before && term) opened = true;
            }
            if (!opened) { settled = 0; prev = 0; }
        }
        if (opened) {
            Sleep(3000);   // let Terminal finish opening before typing
            // Only Recovery has the payload stick next to a writable Data volume; normal macOS
            // has no root Terminal here at all, so this can't succeed by accident.
            guest_shell("ls /Volumes/*/wsm-offline-setup.sh >/dev/null");
            if (wait_verdict(this, dump, 60, nullptr) == Verdict::Green) return true;
        }
        log("Recovery Terminal not confirmed (attempt " + std::to_string(attempt + 1) + ")");
    }
    return false;
}

// Setup Assistant came back although offline setup marked it done (seen on Tahoe: Country,
// account and FileVault screens at first boot, then a 20-minute timeout). WSM's key and sudo
// already work at that point, so finish it from inside: the setup markers and MDM-style skip
// keys again, then end Setup Assistant and restart loginwindow, which auto-logs in.
bool Provisioner::skip_setup_assistant_via_ssh() const {
    const std::string key = ssh_private_key_path(root_);
    if (key.empty()) return false;
    const std::string script =
        "D=/private/var/db; S=$D/ConfigurationProfiles/Settings\n"
        "touch $D/.AppleSetupDone $D/.AppleDiagnosticsSetupDone; chown root:wheel $D/.AppleSetupDone; chmod 644 $D/.AppleSetupDone\n"
        "rm -f $D/.AppleSetupTermsOfService $D/.AppleSetupResume\n"
        "mkdir -p $S; touch $S/.cloudConfigProfileInstalled $S/.cloudConfigRecordNotFound\n"
        "rm -f $S/.cloudConfigHasActivationRecord $S/.cloudConfigRecordFound\n"
        "defaults write /Library/Preferences/com.apple.loginwindow autoLoginUser wsm\n"
        "chmod 644 /Library/Preferences/com.apple.loginwindow.plist\n"
        "touch /Users/wsm/.skipbuddy; chown wsm:staff /Users/wsm/.skipbuddy\n"
        "pkill -x 'Setup Assistant'; pkill -x SetupAssistantSpringboard; sleep 2\n"
        "launchctl kickstart -k system/com.apple.loginwindow 2>/dev/null || pkill -x loginwindow\n"
        "exit 0\n";
    const std::string cmd = ssh_tool_command("ssh") + " -i \"" + key + "\"" +
        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
        " -o ConnectTimeout=8 -p " + std::to_string(runtime_ssh_port(root_, vm_)) +
        " wsm@127.0.0.1 \"printf %s " + guest_command_base64(script) + " | base64 -D | sudo -n /bin/sh\"";
    return run_quiet(cmd, 30000) == 0;
}

bool Provisioner::request_guest_restart() const {
    const std::string key = ssh_private_key_path(root_);
    if (key.empty()) return false;
    const std::string cmd = ssh_tool_command("ssh") + " -i \"" + key + "\"" +
        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
        " -o ConnectTimeout=8 -p " + std::to_string(runtime_ssh_port(root_, vm_)) +
        " wsm@127.0.0.1 \"sudo -n /sbin/shutdown -r now\"";
    return run_quiet(cmd, 15000) == 0;
}

bool Provisioner::ssh_ok(uint32_t timeout_ms, bool require_desktop) const {
    const std::string key = ssh_private_key_path(root_);
    if (key.empty()) return false;
    std::string cmd = ssh_tool_command("ssh") + " -i \"" + key + "\"" +
                      " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
                      " -o ConnectTimeout=8 -p " + std::to_string(runtime_ssh_port(root_, vm_)) +
                      // sshd answers before anyone is signed in: ready means WSM's account owns the
                      // desktop (auto-login got past any first-run screen) and sudo needs no password.
                      " wsm@127.0.0.1 \"sudo -n true";
    if (require_desktop) cmd += " && [ \\\"$(stat -f %Su /dev/console)\\\" = wsm ] && "
                               "pgrep -x Finder >/dev/null && ! pgrep -x 'Setup Assistant' >/dev/null && "
                               "! pgrep -x SetupAssistantSpringboard >/dev/null";
    cmd += "\"";
    return run_quiet(cmd, timeout_ms) == 0;
}

bool Provisioner::ssh_signin_status(uint32_t timeout_ms, std::string& summary) const {
    const std::string key = ssh_private_key_path(root_);
    if (key.empty()) return false;
    const std::string cmd = ssh_tool_command("ssh") + " -i \"" + key + "\"" +
        " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
        " -o ConnectTimeout=8 -p " + std::to_string(runtime_ssh_port(root_, vm_)) +
        " wsm@127.0.0.1 \"sudo -n true && echo console=$(stat -f %Su /dev/console) "
        "finder=$(pgrep -x Finder | wc -l | tr -d ' ') "
        "sa=$(pgrep -x 'Setup Assistant' | wc -l | tr -d ' ') "
        "sb=$(pgrep -x SetupAssistantSpringboard | wc -l | tr -d ' ') "
        "uau=$(pgrep -x UserAccountUpdater | wc -l | tr -d ' ')\"";
    return run_quiet_capture(cmd, timeout_ms, summary) == 0;
}

// Only act on an exactly recognised setup screen, never an arbitrary blue button.
bool Provisioner::click_blue_button(int* clicked_step) {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen_dump(px, w, h)) return false;
    const auto first = recognize_setup_assistant(px.data(), w, h);
    if (!setup_action_clickable(first.step)) return false;
    Sleep(500);
    if (!screen_dump(px, w, h)) return false;
    const auto second = recognize_setup_assistant(px.data(), w, h);
    if (second.step != first.step || std::abs(second.x - first.x) > 128 || std::abs(second.y - first.y) > 128) return false;
    log("handling a recognised first-sign-in setup screen (step " + std::to_string(static_cast<int>(first.step)) + ")");
    if (clicked_step) *clicked_step = static_cast<int>(first.step);
    return wsm::core::QmpUnixClient(vm_dir_ + "\\qmp.sock").send_mouse_click(first.x, first.y);
}

bool Provisioner::step_first_boot_setup() {
    set(ProvState::FirstBoot, 93, "Setting up macOS for WSM", "Creating the runtime's account");
    if (ssh_ok(30000)) { log("first-boot setup: already reachable"); return true; }
    if (ssh_ok(10000, false)) {
        log("first-boot setup: account and key already work; resuming desktop setup without Recovery");
        return wait_for_first_sign_in();
    }
    std::string dir, err;
    if (!make_payload(dir, err)) { fail(err); return false; }

    // The payload as a read-only FAT stick, only for this boot.
    // macOS is at the read-only Setup Assistant Country screen, which ignores ACPI shutdown;
    // force-stopping here avoids a 90 s ACPI timeout before Recovery starts.
    reims("stop " + vm_ + " --force");
    if (reims("set " + vm_ + " --extra-args \"" + payload_extra_args(dir) + "\"") != 0) {
        fail("WSM couldn't attach its setup files to Recovery. Save a diagnostic report.");
        return false;
    }
    // A macOS 27 runtime keeps 26's OpenCore configuration for Recovery (macos27.hpp): use it
    // for this boot only. The VM is stopped here and again before the switch is undone.
    const std::string toml_path = vm_dir_ + "\\vm.toml", normal_toml = read_all(toml_path);
    auto write_toml = [&](const std::string& text) {
        const std::string tmp = toml_path + ".tmp";
        { std::ofstream o(tmp, std::ios::binary | std::ios::trunc); if (!(o << text)) return false; }
        std::error_code ec;
        fs::rename(tmp, toml_path, ec);
        return !ec;
    };
    bool recovery_oc = false;
    if (fs::exists(vm_dir_ + "\\" + kRecoveryOpenCore) && !normal_toml.empty()) {
        const std::string switched = set_toml_opencore(normal_toml, kRecoveryOpenCore);
        recovery_oc = switched != normal_toml && write_toml(switched);
        log(recovery_oc ? "first-boot setup: Recovery with opencore-recovery.qcow2 (macOS 27 runtime)"
                        : "first-boot setup: couldn't switch to opencore-recovery.qcow2");
    }
    bool ok = boot_into_recovery();
    if (ok) {
        set(ProvState::FirstBoot, 95, "Setting up macOS for WSM", "Account, sign-in and remote access");
        auto dump = [this](std::vector<uint8_t>& p, int& w, int& h) {
            if (!screen_dump(p, w, h)) return false;
            if (read_verdict(p, w, h) == Verdict::None) {
                std::error_code ec;
                fs::create_directories(root_ + "\\logs", ec);
                fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\last-account-screen.ppm",
                              fs::copy_options::overwrite_existing, ec);
            }
            return true;
        };
        ok = guest_shell("P=$(dirname \"$(ls /Volumes/*/wsm-offline-setup.sh | head -1)\") && "
                         "{ sh \"$P/wsm-offline-setup.sh\" \"$P\" > /tmp/wsm-offline.log 2>&1 || "
                         "{ tail -n 16 /tmp/wsm-offline.log; sleep 15; false; }; }") &&
             wait_verdict(this, dump, 300, nullptr) == Verdict::Green;
        if (!ok) err = "macOS couldn't be set up for WSM.";
    } else {
        err = "WSM couldn't start macOS's recovery system to finish the setup.";
    }
    // Shut Recovery down from the inside, so what the script wrote is on the disk (a forced
    // power-off right after it lost the new key and auto-login), then a normal start without
    // the stick (RuntimeHost adds WSM's own options later).
    if (ok) {
        // macOS's sync only queues the writes; give them time, then let QEMU flush its image
        // (stop) and exit cleanly (quit). Killing QEMU loses the qcow2 index entries it still
        // holds in memory, and with them everything the script wrote.
        guest_shell("sync; sync");
        Sleep(10000);
        wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
        std::string r;
        q.execute("{\"execute\":\"stop\"}", r, 30000);
        q.execute("{\"execute\":\"quit\"}", r, 30000);
        for (int i = 0; i < 60 && vm_running(); ++i) Sleep(1000);
    }
    reims("stop " + vm_ + " --force");   // only if it's somehow still there
    if (recovery_oc) {
        // Back to 27's own configuration, keeping anything reims-ctl changed in the meantime.
        const std::string now = read_all(toml_path);
        const std::string back = set_toml_opencore(now.empty() ? normal_toml : now, toml_opencore(normal_toml));
        if (!write_toml(back)) log("first-boot setup: couldn't switch back from opencore-recovery.qcow2");
    }
    // Enable the fast runtime QEMU options immediately before 96% first boot (VNC frame push,
    // 32 MiB qcow2 L2 cache, detect-zeroes, and dedicated input/capture QMP sockets) so apps
    // launch with low latency the instant setup finishes without requiring an extra restart.
    {
        std::string d = vm_dir_;
        for (auto& c : d) if (c == '\\') c = '/';
        reims("set " + vm_ + " --extra-args \"-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M"
              " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-in.sock,server=on,wait=off") +
              " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-cap.sock,server=on,wait=off") + "\"");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);   // holds the password in clear text
    if (!ok) { fail(err); return false; }

    set(ProvState::FirstBoot, 96, "Starting macOS", "First sign-in");
    // The SSH forward is present only when networking is enabled at the next boot.
    if (reims("set " + vm_ + " --network true") != 0) {
        fail("WSM couldn't enable the macOS runtime's network for first sign-in.");
        return false;
    }
    if (reims("set " + vm_ + " --audio true --env REIMS_AUDIO_LOW_OVERHEAD=1 --env REIMS_AUDIO_NO_HDA=1") != 0) {
        fail("WSM couldn't enable audio for the macOS runtime.");
        return false;
    }
    if (!restart_vm()) { fail("macOS didn't start after setup."); return false; }
    return wait_for_first_sign_in();
}

bool Provisioner::wait_for_first_sign_in() {
    set(ProvState::FirstBoot, 96, "Starting macOS", "Finishing first sign-in");
    // Signed in when WSM's key works (and sudo needs no password). Apple's first-run screen may
    // still want one "Get Started" click; press it when it shows.
    const auto start = std::chrono::steady_clock::now();
    int last_click = 0;
    int last_diag_frame = -30;
    int last_diag_log = -60;
    int last_ssh_probe = -15;
    int last_wake = -60;
    int welcome_since = -1;
    int ssh_stalled_since = -1;
    int last_clicked_step = 0;
    int same_step_clicks = 0;
    int stopped_restarts = 0;
    const bool new_install = !fs::exists(root_ + "\\runtime\\config\\runtime-ready.json");
    const auto restart_marker = vm_dir_ + "\\wsm-welcome-restart";
    bool restart_attempted = fs::exists(restart_marker);
    int uau_since = -1;
    bool uau_unstuck = false;
    int buddy_since = -1;           // Setup Assistant owns the screen while SSH already works
    int buddy_skips = 0;
    int last_buddy_skip = -600;
    int blocked_since = -1;         // no SSH and the same setup screen for this long
    SetupAssistantStep blocked_step = SetupAssistantStep::Unknown;
    auto unstick_account_updater = [&]() {
        const std::string key = ssh_private_key_path(root_);
        if (key.empty()) return false;
        const std::string cmd = ssh_tool_command("ssh") + " -i \"" + key + "\"" +
            " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR"
            " -o ConnectTimeout=8 -p " + std::to_string(runtime_ssh_port(root_, vm_)) +
            " wsm@127.0.0.1 \"V=$(defaults read /System/Library/CoreServices/SystemVersion ProductVersion 2>/dev/null); "
            "B=$(defaults read /System/Library/CoreServices/SystemVersion ProductBuildVersion 2>/dev/null); "
            "if [ -n \\\"$V\\\" ] && [ -n \\\"$B\\\" ]; then "
            "defaults write com.apple.loginwindow BuildVersionStampAsString -string \\\"$B\\\"; "
            "defaults write com.apple.loginwindow SystemVersionStampAsString -string \\\"$V\\\"; "
            "defaults write com.apple.loginwindow lastUpdatedBuildVersion -string \\\"$B\\\"; "
            "defaults write com.apple.loginwindow lastUpdatedSystemVersion -string \\\"$V\\\"; "
            "defaults write com.apple.UserAccountUpdater lastUpdatedBuildVersion -string \\\"$B\\\"; "
            "defaults write com.apple.UserAccountUpdater lastUpdatedSystemVersion -string \\\"$V\\\"; fi; "
            "sudo -n pkill -TERM -x IndexSettings 2>/dev/null; "
            "sudo -n pkill -TERM -x languageassetd 2>/dev/null; sleep 2; "
            "sudo -n pkill -9 -x UserAccountUpdater 2>/dev/null; true\"";
        return run_quiet(cmd, 15000) == 0;
    };
    auto save_signin_screen = [&]() {
        std::vector<uint8_t> snap; int sw = 0, sh = 0;
        if (!screen_dump(snap, sw, sh)) return;
        std::error_code ec;
        fs::create_directories(root_ + "\\logs", ec);
        fs::copy_file(root_ + "\\cache\\tmp\\prov_screen.ppm", root_ + "\\logs\\last-signin-screen.ppm",
                      fs::copy_options::overwrite_existing, ec);
    };
    for (;;) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
        if (elapsed >= 20 * 60 * slow_) break;
        if (!vm_running()) {
            Sleep(3000);
            if (!vm_running()) {
                if (++stopped_restarts > 6) {
                    fail("The macOS runtime repeatedly stopped during first sign-in. Save a diagnostic report.");
                    return false;
                }
                log("runtime stopped during first sign-in; starting it again (attempt " + std::to_string(stopped_restarts) + ")");
                reims("start " + vm_);
                welcome_since = -1;
                ssh_stalled_since = -1;
                Sleep(5000);
                continue;
            }
        }
        if (recover_paused_setup_vm()) {
            if (snapshot().state == ProvState::Failed) return false;
            welcome_since = -1;
            ssh_stalled_since = -1;
            Sleep(5000); continue;
        }
        if (ssh_ok(8000)) { log("first-boot setup: runtime reachable after " + std::to_string(elapsed) + " s"); return true; }
        {
            std::lock_guard<std::mutex> l(mu_);
            snap_.detail = "Waiting for the macOS desktop; " + std::to_string(elapsed / 60) + " min elapsed.";
        }
        const int now_s = static_cast<int>(elapsed);
        if (now_s - last_diag_frame >= 30) {
            save_signin_screen();
            last_diag_frame = now_s;
        }
        SetupAssistantStep current_step = SetupAssistantStep::Unknown;
        {
            std::vector<uint8_t> pixels; int w = 0, h = 0;
            if (screen_dump(pixels, w, h)) {
                current_step = recognize_setup_assistant(pixels.data(), w, h).step;
                if (now_s - last_wake >= 60 && screen_fraction_nonblack() <= 0.05) {
                    last_wake = now_s;
                    wsm::core::QmpUnixClient q(vm_dir_ + "\\qmp.sock");
                    std::string response;
                    q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":["
                              "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":1000}},"
                              "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":1000}}]}}", response);
                    q.send_key_qcode("shift");
                }
            }
        }
        if (current_step == SetupAssistantStep::WelcomePending) {
            if (welcome_since < 0) welcome_since = now_s;
        } else {
            welcome_since = -1;
        }
        if (now_s >= 30 && now_s - last_click >= 10) {
            int clicked_step = 0;
            const bool clicked = click_blue_button(&clicked_step);
            last_click = now_s;
            if (clicked) {
                if (clicked_step != last_clicked_step) {
                    last_clicked_step = clicked_step;
                    same_step_clicks = 1;
                    ssh_stalled_since = -1;
                } else {
                    ++same_step_clicks;
                    if (same_step_clicks < 6) ssh_stalled_since = -1;
                }
                welcome_since = -1;
            }
        }
        if (now_s >= 30 && now_s - last_ssh_probe >= 15) {
            last_ssh_probe = now_s;
            std::string status;
            if (ssh_signin_status(8000, status)) {
                // Never treat active first-login account initialization (UserAccountUpdater) as
                // a stall; rebooting mid-initialization forces macOS to redo it from scratch.
                const bool initializing_account = status.find("uau=0") == std::string::npos;
                if (initializing_account) {
                    ssh_stalled_since = -1;
                    if (uau_since < 0) uau_since = now_s;
                    if (!uau_unstuck && now_s - uau_since >= 90) {
                        uau_unstuck = true;
                        log("UserAccountUpdater hung for 90 s during first sign-in; clearing hung updater so Finder can start");
                        unstick_account_updater();
                        uau_since = -1;
                    }
                } else {
                    uau_since = -1;
                    if (ssh_stalled_since < 0) ssh_stalled_since = now_s;
                }
                const bool buddy_running = status.find("console=wsm") == std::string::npos &&
                    (status.find("sa=0") == std::string::npos || status.find("sb=0") == std::string::npos ||
                     status.find("console=_mbsetupuser") != std::string::npos ||
                     current_step != SetupAssistantStep::Unknown);
                if (!buddy_running) buddy_since = -1;
                else if (buddy_since < 0) buddy_since = now_s;
                if (buddy_running && now_s - buddy_since >= 45 && buddy_skips < 3 && now_s - last_buddy_skip >= 120) {
                    ++buddy_skips;
                    last_buddy_skip = now_s;
                    log("Setup Assistant is running although setup marked it done (" + status +
                        "); finishing it over SSH, attempt " + std::to_string(buddy_skips));
                    skip_setup_assistant_via_ssh();
                    buddy_since = -1;
                    ssh_stalled_since = -1;
                }
                if (now_s - last_diag_log >= 60) {
                    log("first-sign-in waiting (" + std::to_string(now_s) + " s): " + status +
                        " step=" + std::to_string(static_cast<int>(current_step)));
                    last_diag_log = now_s;
                }
            } else {
                ssh_stalled_since = -1;
            }
        }
        if (current_step != SetupAssistantStep::Unknown && current_step == blocked_step) {
            if (blocked_since < 0) blocked_since = now_s;
        } else {
            blocked_step = current_step;
            blocked_since = current_step != SetupAssistantStep::Unknown ? now_s : -1;
        }
        if (new_install && !restart_attempted && blocked_since >= 0 && now_s - blocked_since >= 360 * slow_ &&
            !ssh_ok(8000, false)) {
            std::ofstream marker(restart_marker, std::ios::binary);
            marker << "one forced restart: setup screen without SSH\n";
            marker.close();
            restart_attempted = true;
            log("setup screen " + std::to_string(static_cast<int>(blocked_step)) +
                " unchanged for 6 minutes without SSH; restarting macOS once");
            restart_vm();
            blocked_since = -1;
            welcome_since = -1;
            ssh_stalled_since = -1;
            continue;
        }
        if (new_install && !restart_attempted) {
            const int welcome_elapsed = welcome_since >= 0 ? now_s - welcome_since : 0;
            const int ssh_stalled = ssh_stalled_since >= 0 ? now_s - ssh_stalled_since : 0;
            const bool welcome_due = welcome_restart_due(new_install, restart_attempted, welcome_elapsed);
            if (first_sign_in_restart_due(new_install, restart_attempted, welcome_elapsed, ssh_stalled) &&
                (ssh_stalled >= 180 * slow_ || ssh_ok(10000, false))) {
                // Offline setup already succeeded (SSH + passwordless sudo work), but macOS is
                // stuck on the final Welcome animation or stalled before Finder/desktop appears.
                // One graceful guest restart resolves this on Tahoe. Persist the marker so this
                // recovery runs at most once per new installation and can never reboot-loop.
                std::ofstream marker(restart_marker, std::ios::binary);
                marker << (welcome_due ? "one graceful final-welcome restart\n" : "one graceful first-sign-in stall restart\n");
                marker.close();
                if (!marker) { fail("WSM couldn't save its setup recovery state. Save a diagnostic report."); return false; }
                restart_attempted = true;
                welcome_since = -1;
                ssh_stalled_since = -1;
                log(welcome_due
                    ? "final Welcome animation stalled for 120 s; requesting one graceful macOS restart"
                    : "SSH reachable for 180 s without desktop progress; requesting one graceful macOS restart");
                const bool accepted = request_guest_restart();
                log(accepted ? "graceful first-sign-in restart accepted" : "first-sign-in restart request ended; waiting to verify the desktop");
                Sleep(10000);
                continue;
            }
        }
        Sleep(5000);
    }
    save_signin_screen();
    fail("macOS started, but WSM couldn't sign in to it.");
    return false;
}

bool Provisioner::repair_first_boot(const std::string& vm, int ssh_port, std::string& err) {
    if (!ssh_tools_available()) { err = ssh_tools_missing_message(); return false; }
    if (running_.exchange(true)) { err = "Setup is already running."; return false; }
    vm_ = vm;
    ssh_port_ = ssh_port;
    vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\" + vm;
    { std::lock_guard<std::mutex> l(mu_); snap_ = {}; }
    if (worker_.joinable()) worker_.join();
    setup_crash_restarts_ = 0;
    worker_ = std::thread([this] {
        SetupLock lock(root_);
        if (step_first_boot_setup()) {
            // The main runtime, not yet marked ready (a reset or a just-installed macOS): finish
            // exactly like setup does.
            if (vm_ == "wsm-default" && !fs::exists(root_ + "\\runtime\\config\\runtime-ready.json")) step_finish();
            else set(ProvState::Ready, 100, "macOS is set up for WSM");
        }
        vm_ = "wsm-default";
        ssh_port_ = 2222;
        vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\wsm-default";
        running_ = false;
    });
    return true;
}

bool Provisioner::step_finish() {
    set(ProvState::Finishing, 94, "Finishing up");
    reims("eject wsm-default");
    reims("set wsm-default --network true");
    // The install ran with macOS's screen in a window (REIMS_VGPU_WINDOW=1). From now on macOS is
    // never shown: no window at all, so no Apple logo or progress bar at boot.
    reims("set wsm-default --env REIMS_VGPU_WINDOW=0");
    {
        // Install-time memory boost (see step_create_runtime) back to the everyday size; a size
        // the user chose in Settings is never below 4 GB and is kept only if they set it later.
        MEMORYSTATUSEX memory{}; memory.dwLength = sizeof(memory);
        const uint64_t host_mib = GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys / (1024 * 1024) : 16384;
        if (host_mib >= 24 * 1024 && read_all(vm_dir_ + "\\vm.toml").find("memory_mib = 8192") != std::string::npos)
            reims("set wsm-default --memory " + std::to_string(setup_memory_mib(host_mib)) + "M");
    }
    fs::create_directories(root_ + "\\runtime\\config");
    std::ofstream(root_ + "\\runtime\\config\\runtime-ready.json") << "{\"runtime\":\"full\",\"vm\":\"wsm-default\"}\n";
    std::error_code ec;
    fs::remove(vm_dir_ + "\\wsm-installing", ec);
    set(ProvState::Ready, 100, "macOS is ready");
    return true;
}

// ---------------------------------------------------------------- driver

bool Provisioner::begin(bool license_accepted, std::string& err) {
    if (!license_accepted) { err = "Apple's license must be accepted before macOS can be installed."; return false; }
    if (running_.exchange(true)) { err = "Setup is already running."; return false; }
    fs::create_directories(root_ + "\\runtime\\config");
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[40]; snprintf(ts, sizeof(ts), "%04d-%02d-%02dT%02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::ofstream(root_ + "\\runtime\\config\\license-acceptance.json")
        << "{\"license\":\"Apple macOS Software License Agreement\",\"accepted\":true,\"accepted_at\":\"" << ts
        << "\",\"accepted_via\":\"Install in WSM setup, with the license notice and link shown above it\"}\n";
    { std::lock_guard<std::mutex> l(mu_); snap_ = {}; }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this] { SetupLock lock(root_); run(); running_ = false; });
    return true;
}

void Provisioner::run() {
    setup_crash_restarts_ = 0;
    set(ProvState::Preparing, 1, "Checking this PC");
    if (!ssh_tools_available()) { fail(ssh_tools_missing_message()); return; }
    if (!fs::exists(reims_ctl_)) { fail("WSM's runtime components are missing. Reinstall WSM."); return; }
    slow_ = wsm::core::runtime_emulated() ? 4 : 1;
    if (slow_ > 1)
        log(std::string("runtime emulated by QEMU's TCG (") + (wsm::core::host_is_arm64() ? "arm64 PC" : "REIMS_ACCEL=tcg") +
            "): setup waits " + std::to_string(slow_) + "x longer");
    const auto whpx = wsm::core::probe_whpx(true);
    if (slow_ == 1 && (!whpx.hypervisor_present || !whpx.partition_create_verified)) {
        log("WHPX preflight failed: " + whpx.error_detail);
        fail(wsm::core::whpx_unavailable_message(whpx));
        return;
    }
    // reims-vgpu draws macOS through Vulkan: without a Vulkan driver QEMU exits at once and setup
    // could never get past 42 %. Say so before a 20 GB download.
    if (!vm_running()) {
        const std::string outer_vm = wsm::runtime::windows_vm_product();
        if (!outer_vm.empty()) log("Windows runs in a virtual machine: " + outer_vm);
        const auto gpu = wsm::core::probe_primary_gpu();
        log("GPU: " + gpu.name + (gpu.vulkan_supported ? ", Vulkan " + std::to_string(gpu.vulkan_api_major) + "." +
            std::to_string(gpu.vulkan_api_minor) : ", no Vulkan driver"));
        if (!gpu.vulkan_supported) {
            fail(start_failure("Unable to find a Vulkan driver", ""));
            return;
        }
        // A runtime made before the Vulkan 1.3 check (or by an older WSM) still asks for reims-vgpu, which
        // refuses such a GPU at once: "The macOS installer didn't start" at every retry (#212).
        if (wsm::runtime::vulkan_below_floor(gpu.vulkan_supported, static_cast<int>(gpu.vulkan_api_major),
                                             static_cast<int>(gpu.vulkan_api_minor)) &&
            wsm::runtime::toml_graphics(read_all(vm_dir_ + "\\vm.toml")) == "reims-vgpu" &&
            reims("set wsm-default --graphics vmware-svga") == 0) {
            log("GPU below reims-vgpu's floor: switching the existing runtime to compatible graphics");
            std::ofstream(root_ + "\\runtime\\config\\graphics-fallback.json", std::ios::trunc) << "{\"reason\":\"below-floor\"}\n";
        }
    }
    MEMORYSTATUSEX memory{}; memory.dwLength = sizeof(memory);
    if (!vm_running() && GlobalMemoryStatusEx(&memory)) {
        const auto required = setup_memory_mib(memory.ullTotalPhys / (1024 * 1024), read_all(vm_dir_ + "\\vm.toml"));
        if (!setup_commit_available(memory.ullAvailPageFile, required)) {
            fail("Windows does not have enough available committed memory to start macOS (" +
                 std::to_string(required) + " MiB needed, plus overhead). Close other apps or enable a system-managed Windows paging file, then try again. Downloaded installer files are kept.");
            return;
        }
    }
    if (!fs::exists(root_ + "\\runtime\\config\\runtime-ready.json")) {
        // What is still to be written: the rest of the download, and the disk's growth to its
        // install-time peak. A resumed setup needs only what is left.
        const auto storage = plan();
        const uint64_t have = disk_bytes();
        const uint64_t disk_peak = 40000000000ull;
        const uint64_t still = (storage.reuse_installer ? 0 : storage.download_bytes) + (have < disk_peak ? disk_peak - have : 0);
        if (storage.free_bytes != 0 && storage.free_bytes < still) {
            char need[32], got[32];
            snprintf(need, sizeof(need), "%.1f", static_cast<double>(still) / 1e9);
            snprintf(got, sizeof(got), "%.1f", static_cast<double>(storage.free_bytes) / 1e9);
            fail("Not enough free space on " + storage.drive + ": setup needs about " + need + " GB more, and " + got +
                 " GB is free. Free some space or choose another drive. Afterwards the runtime uses about 20 GB.");
            return;
        }
    }
    if (!step_create_runtime()) return;
    if (!fs::exists(vm_dir_ + "\\wsm-installing") &&
        !fs::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        legacy_install_needs_resume(read_all(root_ + "\\logs\\provision.log"))) {
        std::ofstream marker(vm_dir_ + "\\wsm-installing", std::ios::binary);
        marker << "resuming installer launched by an older WSM build\n"; marker.close();
        if (!marker) { fail("WSM couldn't save the existing installation's recovery state."); return; }
        log("retry: recovered an older installation checkpoint; preserving the existing disk instead of opening Recovery again");
    }
    if (fs::exists(vm_dir_ + "\\wsm-installing") && !vm_running()) {
        log("retry: continuing the installation already launched on the existing disk");
        apply_install_io_profile();
        std::string out;
        if (reims("start wsm-default", &out) != 0) {
            fail(start_failure(out, "The existing macOS installation couldn't be resumed. Save a diagnostic report."));
            return;
        }
    }
    if (vm_running() && ssh_ok(10000, false)) {
        log("retry: existing macOS account is reachable; continuing first sign-in without reinstalling");
        if (wait_for_first_sign_in()) step_finish();
        return;
    }
    // A retry may find an already installed OS waiting at its initial setup screen. Never
    // run disk preparation again in that case; proceed using the existing installed disk.
    std::vector<uint8_t> initial; int iw = 0, ih = 0;
    if (vm_running() && screen_dump(initial, iw, ih)) {
        const auto screen = recognize_setup_assistant(initial.data(), iw, ih).step;
        if (screen != SetupAssistantStep::Unknown) {
            log("retry: installed macOS setup detected; preserving disk and continuing first sign-in");
            if (step_first_boot_setup()) step_finish();
            return;
        }
    }
    if (fs::exists(vm_dir_ + "\\wsm-installing")) {
        set(ProvState::Installing, 58, "Continuing macOS installation", "Using the installation already on this disk");
    } else {
        bool already_at_setup = false;
        if (!step_boot_recovery(&already_at_setup)) return;
        if (already_at_setup) {
            if (step_first_boot_setup()) step_finish();
            return;
        }
        if (!step_install()) return;
    }
    if (!step_wait_first_boot()) return;
    if (!step_first_boot_setup()) return;
    step_finish();
}

} // namespace wsm::runtime
