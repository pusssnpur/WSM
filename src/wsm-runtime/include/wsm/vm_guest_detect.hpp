#pragma once
#include <windows.h>
#include <string>

namespace wsm::runtime {

// The virtual machine product Windows itself runs in, from the firmware's SMBIOS strings
// ("VMware", "VirtualBox", "Hyper-V", ...), or "" on real hardware. WSM inside a VM is nested
// virtualization: the outer hypervisor hides CPU timer features macOS relies on and its virtual
// graphics card has no Vulkan, so setup stops at 42 % or stalls at 92 % (user reports).
// The hypervisor CPUID bit is no use here: Windows with Hyper-V or VBS sets it on real PCs too.
inline std::string windows_vm_product() {
    auto read = [](const char* name) {
        char buf[256]{}; DWORD size = sizeof(buf);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
            return std::string();
        return std::string(buf);
    };
    const std::string id = read("SystemManufacturer") + " | " + read("SystemProductName") + " | " + read("BIOSVendor");
    struct { const char* needle; const char* product; } known[] = {
        {"VMware", "VMware"}, {"VirtualBox", "VirtualBox"}, {"innotek", "VirtualBox"},
        {"Virtual Machine", "Hyper-V"}, {"QEMU", "QEMU/KVM"}, {"KVM", "QEMU/KVM"}, {"Parallels", "Parallels"},
        {"Xen", "Xen"}, {"Amazon EC2", "Amazon EC2"}, {"Google Compute Engine", "Google Cloud"}, {"BHYVE", "bhyve"},
    };
    for (const auto& k : known)
        if (id.find(k.needle) != std::string::npos) return k.product;
    return "";
}

inline std::string nested_vm_note() {
    const std::string vm = windows_vm_product();
    if (vm.empty()) return "";
    if (vm == "Hyper-V") {
        return " Windows is running inside a Hyper-V VM. Ensure nested virtualization "
               "(Set-VMProcessor -ExposeVirtualizationExtensions $true) and a Vulkan-capable GPU "
               "(DDA or GPU-PV with Vulkan Compatibility Pack) are enabled on the Hyper-V host.";
    }
    return " Windows itself is running in a virtual machine (" + vm + "). WSM needs to run on a real PC: inside "
           "a virtual machine its macOS gets no graphics acceleration and unreliable timers, and setup cannot finish.";
}

}  // namespace wsm::runtime
