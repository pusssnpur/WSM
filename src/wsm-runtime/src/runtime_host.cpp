#include "wsm/child_processes.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/qemu_extra_args.hpp"
#include "wsm/process_identity.hpp"
#include "wsm/vm_health.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/graphics_fallback.hpp"
#include "wsm/macos27.hpp"

#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace fs = std::filesystem;

namespace wsm::runtime {

const char* rt_state_name(RtState s) {
    switch (s) {
        case RtState::NotInstalled: return "not_installed";
        case RtState::Off: return "stopped";
        case RtState::Starting: return "starting";
        case RtState::Running: return "ready";
        case RtState::Paused: return "paused";
        case RtState::Stopping: return "stopping";
    }
    return "unknown";
}

RuntimeHost::RuntimeHost(std::string root, std::string vm) : root_(std::move(root)), vm_(std::move(vm)) {
    vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\" + vm_;
    reims_ctl_ = root_ + "\\cache\\cargo\\bin\\reims-ctl.exe";
}

int RuntimeHost::reims(const std::string& args, std::string* out) const {
    SetEnvironmentVariableA("XDG_DATA_HOME", (root_ + "\\runtime").c_str());
    SetEnvironmentVariableA("XDG_CACHE_HOME", (root_ + "\\cache").c_str());
    std::string cmd = "\"" + reims_ctl_ + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nul;   // never wait on an input nobody gives
    PROCESS_INFORMATION pi{};
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL started = wsm::runtime::create_owned_process_a(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, root_.c_str(), &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    std::string acc; char chunk[2048]; DWORD n = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &n, nullptr) && n) acc.append(chunk, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    std::ofstream(root_ + "\\logs\\runtime.log", std::ios::app) << "reims-ctl " << args << " -> " << code << "\n" << acc << "\n";
    if (out) *out = acc;
    return static_cast<int>(code);
}

uint32_t RuntimeHost::pid() const {
    std::ifstream f(vm_dir_ + "\\qemu.pid");
    uint32_t p = 0;
    if (!(f >> p) || !p) return 0;
    return process_runs_executable(p, root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe") ? p : 0;
}

bool RuntimeHost::qmp(const std::string& json, std::string& resp, uint32_t timeout_ms) const {
    return wsm::core::QmpUnixClient(qmp_socket()).execute(json, resp, timeout_ms);
}

RtStatus RuntimeHost::status() const {
    RtStatus s;
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { s.state = RtState::NotInstalled; return s; }
    s.pid = pid();
    if (!s.pid) { s.state = RtState::Off; return s; }
    std::string r;
    s.qmp_reachable = qmp("{\"execute\":\"query-status\"}", r, 1500);
    if (!s.qmp_reachable) s.state = RtState::Starting;
    else if (r.find("\"running\": true") != std::string::npos || r.find("\"running\":true") != std::string::npos) s.state = RtState::Running;
    else if (r.find("\"paused\"") != std::string::npos) s.state = RtState::Paused;
    else if (r.find("shutdown") != std::string::npos) s.state = RtState::Stopping;
    else s.state = RtState::Starting;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, s.pid);
    if (h) {
        PROCESS_MEMORY_COUNTERS pmc{}; pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) s.working_set_mb = pmc.WorkingSetSize >> 20;
        CloseHandle(h);
    }
    return s;
}

bool RuntimeHost::pause(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"stop\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::resume(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"cont\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::ensure_running(std::string& err, uint64_t* took_ms) {
    auto t0 = std::chrono::steady_clock::now();
    auto done = [&] {
        if (took_ms) *took_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        return true;
    };
    auto st = status();
    if (st.state == RtState::NotInstalled) { err = "The macOS runtime isn't installed."; return false; }
    // Setup drives the runtime itself (stops, boots Recovery, restarts): never start it alongside
    // (two QEMUs on one disk) or change its options meanwhile.
    if (std::filesystem::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    if (st.state == RtState::Running || st.state == RtState::Starting) return done();
    if (st.state == RtState::Paused) {
        if (!resume(err)) return false;
        Sleep(250);
        if (status().state != RtState::Paused) return done();
        const std::string tail = qemu_log_tail(8192);
        if (tail.find("WHPX: Unexpected VP exit code 4") == std::string::npos) {
            err = "The macOS runtime remains paused. Save a diagnostic report in Settings.";
            return false;
        }
        std::lock_guard<std::mutex> l(mu_);
        if (reims("stop " + vm_ + " --force") != 0 || reims("start " + vm_) != 0) {
            err = "The stopped macOS runtime couldn't be restarted."; return false;
        }
        return done();
    }
    std::lock_guard<std::mutex> l(mu_);
    // A PID may now belong to another program. Preserve its file for diagnostics, and
    // never let a stale PID prevent startup or cause an unrelated process to be stopped.
    if (!pid() && fs::exists(vm_dir_ + "\\qemu.pid")) {
        std::string reply;
        if (qmp("{\"execute\":\"query-status\"}", reply, 500)) {
            err = "The runtime process identity couldn't be verified. Save a diagnostic report."; return false;
        }
        std::error_code ec;
        fs::rename(vm_dir_ + "\\qemu.pid", vm_dir_ + "\\qemu.pid.stale-" + std::to_string(GetTickCount64()), ec);
        if (ec) { err = "WSM couldn't preserve the stale runtime process record."; return false; }
    }
    apply_profile();
    ensure_free_ssh_port();
    std::string out;
    if (reims("start " + vm_, &out) != 0) {
        // A GPU below reims-vgpu's floor makes QEMU exit at once (Intel Iris Xe, #193): start
        // on VMware SVGA instead, which every PC can draw (graphics_fallback.hpp).
        const auto fault = gpu_fault_in_log(out + qemu_log_tail(64 * 1024));
        if (fault == GpuFault::BelowFloor && graphics() == "reims-vgpu" &&
            gpu_action(fault, 0, is_macos27()) == GpuAction::UseCompatible &&
            reims("set " + vm_ + " --graphics vmware-svga") == 0) {
            record_graphics_fallback(gpu_fault_name(fault));
            if (reims("start " + vm_, &out) == 0) return done();
        }
        err = fault == GpuFault::BelowFloor && is_macos27()
                  ? "This PC's graphics can't run macOS 27, which needs GPU acceleration (the GPU lacks Vulkan features WSM's runtime needs)."
                  : "The macOS runtime didn't start.";
        return false;
    }
    return done();
}

void RuntimeHost::resources(int& cpus, uint64_t& memory_mib) const {
    cpus = 4; memory_mib = 5120;
    std::ifstream toml(vm_dir_ + "\\vm.toml");
    for (std::string line; std::getline(toml, line);) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(0, key.find_first_not_of(" \t"));
        key.erase(key.find_last_not_of(" \t") + 1);
        const long long v = std::atoll(line.c_str() + eq + 1);
        if (key == "cpus" && v > 0 && v <= 64) cpus = static_cast<int>(v);
        if (key == "memory_mib" && v >= 1024) memory_mib = static_cast<uint64_t>(v);
    }
}

bool RuntimeHost::set_resources(int cpus, uint64_t memory_mib, std::string& err) {
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);
    if (reims("set " + vm_ + " --cpus " + std::to_string(cpus) + " --memory " + std::to_string(memory_mib) + "M") != 0) {
        err = "WSM couldn't save the runtime's resources."; return false;
    }
    return true;
}

std::string RuntimeHost::display_resolution() const {
    std::ifstream toml(vm_dir_ + "\\vm.toml");
    bool in_display = false;
    for (std::string line; std::getline(toml, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] == '[') { in_display = line == "[display]"; continue; }
        const auto eq = line.find('=');
        if (!in_display || eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(0, key.find_first_not_of(" \t"));
        key.erase(key.find_last_not_of(" \t") + 1);
        if (key != "resolution") continue;
        const auto a = line.find('"', eq), b = line.rfind('"');
        if (a != std::string::npos && b > a) return line.substr(a + 1, b - a - 1);
    }
    return "1920x1080";
}

bool RuntimeHost::set_display_resolution(const std::string& resolution, std::string& err) {
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);
    if (reims("set " + vm_ + " --resolution " + resolution + " --env REIMS_VGPU_HEADLESS_MODE=" + resolution) != 0) { err = "WSM couldn't save the Mac screen size."; return false; }
    return true;
}

wsm::core::AudioMode RuntimeHost::audio_mode() const {
    {
        std::ifstream cfg_file(root_ + "\\runtime\\config\\audio.json", std::ios::binary);
        if (cfg_file) {
            const std::string json((std::istreambuf_iterator<char>(cfg_file)), std::istreambuf_iterator<char>());
            if (json.find("\"mode\"") != std::string::npos) {
                return wsm::core::parse_audio_config_json(json).mode;
            }
        }
    }
    std::ifstream toml(vm_dir_ + "\\vm.toml", std::ios::binary);
    if (!toml) return wsm::core::AudioMode::Standard;
    const std::string all((std::istreambuf_iterator<char>(toml)), std::istreambuf_iterator<char>());
    return wsm::core::infer_audio_mode_from_toml(all);
}

bool RuntimeHost::audio_enabled() const {
    std::ifstream toml(vm_dir_ + "\\vm.toml", std::ios::binary);
    if (!toml) return true;
    const std::string all((std::istreambuf_iterator<char>(toml)), std::istreambuf_iterator<char>());
    return wsm::core::toml_audio_enabled(all);
}

std::string RuntimeHost::audio_backend() const {
    std::ifstream toml(vm_dir_ + "\\vm.toml", std::ios::binary);
    if (!toml) return "auto";
    const std::string all((std::istreambuf_iterator<char>(toml)), std::istreambuf_iterator<char>());
    const std::string b = wsm::core::toml_audio_backend(all);
    return b.empty() ? std::string("auto") : b;
}

bool RuntimeHost::set_audio_mode(wsm::core::AudioMode mode, std::string& err) {
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);

    std::string args;
    switch (mode) {
        case wsm::core::AudioMode::ProAudio: {
            // Zero-VM-exit shared-memory audio: disable emulated QEMU audio devices (-audiodev/HDA/virtio-snd)
            // and expose the 2 MiB lock-free ring via ivshmem-plain (or wsm-vmm GPA mapping).
            std::string shm = pro_audio_shm_path();
            for (char& c : shm) if (c == '\\') c = '/';
            args = "set " + vm_ + " --audio false --env REIMS_AUDIO_SHM_PATH=" + shm +
                   " --env REIMS_AUDIO_NO_HDA=1";
            break;
        }
        case wsm::core::AudioMode::Standard:
            args = "set " + vm_ + " --audio true --audio-backend auto"
                   " --env REIMS_AUDIO_SHM_PATH= --env REIMS_AUDIO_INPUT=1 --env REIMS_AUDIO_LOW_OVERHEAD=1 --env REIMS_AUDIO_NO_HDA=1";
            break;
        case wsm::core::AudioMode::OutputOnly:
            args = "set " + vm_ + " --audio true --audio-backend auto"
                   " --env REIMS_AUDIO_SHM_PATH= --env REIMS_AUDIO_INPUT=0 --env REIMS_AUDIO_LOW_OVERHEAD=1 --env REIMS_AUDIO_NO_HDA=1";
            break;
        case wsm::core::AudioMode::Muted:
            // Keep virtio-sound-pci attached on QEMU's `none` backend so Safari and streaming video
            // players keep working while incurring zero host DirectSound/WASAPI overhead.
            args = "set " + vm_ + " --audio true --audio-backend none"
                   " --env REIMS_AUDIO_SHM_PATH= --env REIMS_AUDIO_INPUT=0 --env REIMS_AUDIO_LOW_OVERHEAD=1 --env REIMS_AUDIO_NO_HDA=1";
            break;
        case wsm::core::AudioMode::Off:
            args = "set " + vm_ + " --audio false --env REIMS_AUDIO_SHM_PATH=";
            break;
    }

    if (reims(args) != 0) {
        err = "WSM couldn't save the audio setting.";
        return false;
    }

    std::error_code ec;
    fs::create_directories(root_ + "\\runtime\\config", ec);
    wsm::core::AudioConfig cfg{};
    cfg.mode = mode;
    std::ofstream(root_ + "\\runtime\\config\\audio.json", std::ios::binary | std::ios::trunc)
        << wsm::core::audio_config_to_json(cfg) << "\n";
    return true;
}

void RuntimeHost::ensure_free_ssh_port() {
    // Only while the runtime is off: QEMU itself holds the port while it runs.
    if (pid()) return;
    const int current = runtime_ssh_port(root_, vm_);
    if (tcp_port_free(current)) return;
    const int next = pick_free_ssh_port(current);
    if (next <= 0 || next == current) return;
    if (reims("set " + vm_ + " --ssh-port " + std::to_string(next)) == 0)
        std::ofstream(root_ + "\\logs\\runtime.log", std::ios::app)
            << "SSH port " << current << " is used by another program; the runtime now uses " << next << "\n";
}

void RuntimeHost::apply_profile() {
    // v1: frames pushed by QEMU's VNC server (key -> pixel ~46 ms instead of ~580 ms with
    // screendumps), and zero writes stored as nothing (so the image can shrink). Before this was
    // set here it existed only on the machine it was measured on.
    // v2: the installed system disk on virtio-blk instead of emulated SATA (AHCI is slow under
    // WHPX; boot 60 s -> 47 s). Tried once: "2-trial" until macOS is seen up on it
    // (confirm_disk_profile), "2-ahci" when it wasn't and SATA was put back.
    const std::string mark = vm_dir_ + "\\wsm-profile";
    std::string all;
    {
        std::ifstream toml(vm_dir_ + "\\vm.toml");   // closed before reims-ctl rewrites it
        all.assign(std::istreambuf_iterator<char>(toml), std::istreambuf_iterator<char>());
    }
    // Always, once installed: no window for macOS's screen (setup leaves it on; it showed the
    // Apple logo and progress bar at every boot).
    if (std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        all.find("REIMS_VGPU_WINDOW = \"0\"") == std::string::npos)
        reims("set " + vm_ + " --env REIMS_VGPU_WINDOW=0");
    // Low-overhead audio: ask patched reims-ctl to bypass QEMU's 44.1 kHz s16 mixing engine,
    // use a 20 ms safety-net timer, and omit the unused ich9-intel-hda boot-chime controller
    // (WSM already mutes the boot chime via nvram StartupMute=%01). Ignored cleanly by older reims-ctl.
    if (std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        (all.find("REIMS_AUDIO_LOW_OVERHEAD = \"1\"") == std::string::npos ||
         all.find("REIMS_AUDIO_NO_HDA = \"1\"") == std::string::npos)) {
        reims("set " + vm_ + " --env REIMS_AUDIO_LOW_OVERHEAD=1 --env REIMS_AUDIO_NO_HDA=1");
    }
    // WSM's QEMU options, checked against vm.toml itself (setup replaces the extra args, so a
    // marker file could claim options that are gone): frames pushed by QEMU's VNC server, zero
    // writes stored as nothing (so the image can shrink), and two QMP sockets of WSM's own,
    // held open for input and frame capture (QEMU serves one client per QMP socket).
    std::string d = vm_dir_;
    for (auto& c : d) if (c == '\\') c = '/';
    if (all.find("unix:" + d + "/wsm-cap.sock") == std::string::npos ||
        all.find("l2-cache-size=32M") == std::string::npos ||
        has_work_disk() != (all.find("id=wsmwork") != std::string::npos)) {
        reims("set " + vm_ + " --extra-args \"" + wsm_extra_args() + "\"");
    }
    // The QEMU log, kept small (warnings only): without it WSM can't see the GPU being lost.
    if (!toml_logs_enabled(all)) reims("set " + vm_ + " --logs true --log-level warn");
    std::string v = profile_state();
    if (v.empty() || v == "0") {
        v = "1";
        std::ofstream(mark, std::ios::trunc) << v << "\n";
    }
    // Only once macOS is installed (setup ejects the installer first, as reims-ctl requires).
    if (v == "1" && std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        reims("set " + vm_ + " --disk-controller virtio") == 0)
        std::ofstream(mark, std::ios::trunc) << "2-trial\n";
}

std::string RuntimeHost::profile_state() const {
    std::ifstream in(vm_dir_ + "\\wsm-profile");
    std::string v;
    std::getline(in, v);
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}

void RuntimeHost::confirm_disk_profile(bool came_up) {
    if (profile_state() != "2-trial") return;
    const std::string mark = vm_dir_ + "\\wsm-profile";
    if (came_up) { std::ofstream(mark, std::ios::trunc) << "2\n"; return; }
    // macOS didn't come up on virtio: back to SATA for good, and start again.
    std::string e;
    {
        std::lock_guard<std::mutex> l(mu_);
        reims("stop " + vm_ + " --force");
        reims("set " + vm_ + " --disk-controller ahci");
        std::ofstream(mark, std::ios::trunc) << "2-ahci\n";
    }
    ensure_running(e);
}

std::string RuntimeHost::wsm_extra_args() const {
    std::string d = vm_dir_;
    for (auto& c : d) if (c == '\\') c = '/';
    std::string a = "-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M"
                    " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-in.sock,server=on,wait=off") +
                    " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-cap.sock,server=on,wait=off");
    if (has_work_disk()) a += " " + work_disk_extra_args(vm_dir_ + "\\" + kWorkDisk);
    return a;
}

bool RuntimeHost::has_work_disk() const {
    return std::filesystem::exists(vm_dir_ + "\\" + kWorkDisk);
}

bool RuntimeHost::set_work_disk(bool attach, std::string& err) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "macOS must be shut down first."; return false; }
    const std::string disk = vm_dir_ + "\\" + kWorkDisk;
    std::error_code ec;
    if (attach && !fs::exists(disk)) {
        // Sparse: it only takes the space macOS writes to it (about 50 GB at the peak).
        const std::string bin = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
        std::string cl = "\"" + bin + "\" create -f qcow2 -o cluster_size=2M \"" + disk + "\" " + std::to_string(kWorkDiskGiB) + "G";
        STARTUPINFOA si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        DWORD rc = 1;
        if (wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                                  nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 120000);
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
        if (rc != 0 || !fs::exists(disk)) { fs::remove(disk, ec); err = "WSM couldn't create the work disk."; return false; }
    }
    if (!attach) fs::remove(disk, ec);
    if (!attach && fs::exists(disk)) { err = "WSM couldn't delete the work disk."; return false; }
    if (reims("set " + vm_ + " --extra-args \"" + wsm_extra_args() + "\"") != 0) {
        err = attach ? "WSM couldn't attach the work disk." : "WSM couldn't detach the work disk.";
        return false;
    }
    return true;
}

bool RuntimeHost::compact(std::string& err, uint64_t* before_bytes, uint64_t* after_bytes) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "The runtime must be stopped first."; return false; }
    const std::string bin = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
    const std::string disk = vm_dir_ + "\\disk.qcow2", tmp = vm_dir_ + "\\disk.compact.qcow2", old = vm_dir_ + "\\disk.old.qcow2";
    std::error_code ec;
    // Follow a link: the runtime's folder may live on another drive.
    uint64_t before = fs::file_size(disk, ec);
    if (ec) { err = "The runtime's disk wasn't found."; return false; }
    // Enough room for the new file next to the old one (it ends up far smaller than this).
    auto space = fs::space(vm_dir_, ec);
    if (!ec && space.available < before / 2) { err = "Not enough free space to compact the runtime."; return false; }
    fs::remove(tmp, ec);
    auto run = [](const std::string& cmdline, DWORD timeout_ms) {
        STARTUPINFOA si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::string cl = cmdline;
        if (!wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                            nullptr, nullptr, &si, &pi)) return -1;
        DWORD w = WaitForSingleObject(pi.hProcess, timeout_ms);
        if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    };
    // Flattens any backing chain, skips unused and zero clusters, compresses the rest (zstd).
    int rc = run("\"" + bin + "\" convert -c -m 8 -W -O qcow2 -o compression_type=zstd \"" + disk + "\" \"" + tmp + "\"",
                 3 * 60 * 60 * 1000);
    if (rc != 0 || run("\"" + bin + "\" check -q \"" + tmp + "\"", 30 * 60 * 1000) != 0) {
        fs::remove(tmp, ec);
        err = "The runtime's disk couldn't be compacted.";
        return false;
    }
    fs::remove(old, ec);
    fs::rename(disk, old, ec);
    if (ec) { fs::remove(tmp, ec); err = "The runtime's disk is in use."; return false; }
    fs::rename(tmp, disk, ec);
    if (ec) { std::error_code e2; fs::rename(old, disk, e2); err = "The compacted disk couldn't be put in place."; return false; }
    fs::remove(old, ec);
    if (before_bytes) *before_bytes = before;
    if (after_bytes) *after_bytes = fs::file_size(disk, ec);
    return true;
}

bool RuntimeHost::shutdown(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (!pid()) return true;
    std::string r;
    qmp("{\"execute\":\"cont\"}", r);  // a paused guest can't hear the power button
    if (reims("stop " + vm_) != 0) { err = "The runtime didn't shut down cleanly."; return false; }
    return true;
}

std::string RuntimeHost::qemu_log_tail(size_t bytes) const {
    for (const char* rel : {"\\logs\\qemu.log", "\\qemu.log"}) {
        std::ifstream f(vm_dir_ + rel, std::ios::binary | std::ios::ate);
        if (!f) continue;
        const auto end = f.tellg();
        const auto want = static_cast<std::streamoff>(bytes);
        f.seekg(end > want ? end - want : std::streampos(0));
        return std::string(std::istreambuf_iterator<char>(f), {});
    }
    return {};
}

std::string RuntimeHost::graphics() const {
    std::ifstream toml(vm_dir_ + "\\vm.toml", std::ios::binary);
    return toml_graphics(std::string(std::istreambuf_iterator<char>(toml), {}));
}

bool RuntimeHost::is_macos27() const {
    if (fs::exists(vm_dir_ + "\\" + kRecoveryOpenCore)) return true;
    std::ifstream f(root_ + "\\runtime\\config\\macos27.json", std::ios::binary);
    const std::string j(std::istreambuf_iterator<char>(f), {});
    return j.find("\"macos27\":true") != std::string::npos;
}

int RuntimeHost::gpu_fault() const {
    return static_cast<int>(gpu_fault_in_log(qemu_log_tail(64 * 1024)));
}

void RuntimeHost::record_graphics_fallback(const std::string& reason) const {
    std::ofstream(root_ + "\\runtime\\config\\graphics-fallback.json", std::ios::trunc)
        << "{\"reason\":\"" << reason << "\",\"time\":" << static_cast<long long>(time(nullptr)) << "}\n";
    std::ofstream(root_ + "\\logs\\runtime.log", std::ios::app)
        << "graphics: switched to VMware SVGA (" << reason << ")\n";
}

bool RuntimeHost::set_graphics(const std::string& mode, std::string& err) {
    if (mode != "reims-vgpu" && mode != "vmware-svga") { err = "Unknown graphics mode."; return false; }
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    if (mode == "vmware-svga" && is_macos27()) { err = "macOS 27 only runs with GPU acceleration."; return false; }
    std::error_code ec;
    if (graphics() == mode) {
        if (mode == "reims-vgpu") fs::remove(root_ + "\\runtime\\config\\graphics-fallback.json", ec);
        return true;
    }
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) {
        std::string r;
        qmp("{\"execute\":\"cont\"}", r);
        if (reims("stop " + vm_) != 0) reims("stop " + vm_ + " --force");
    }
    // reims-ctl makes the OpenCore image again for the other graphics' drivers.
    if (reims("set " + vm_ + " --graphics " + mode) != 0) { err = "WSM couldn't change the graphics."; return false; }
    if (mode == "reims-vgpu") {
        fs::remove(root_ + "\\runtime\\config\\graphics-fallback.json", ec);
        fs::remove(root_ + "\\runtime\\config\\gpu-lost", ec);
    }
    return true;
}

} // namespace wsm::runtime
