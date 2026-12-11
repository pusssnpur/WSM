# WSM QEMU Dependency Map & Migration Architecture

This document maps every boundary where WSM currently depends on QEMU (`qemu-system-x86_64.exe` via `reims-ctl.exe`), enumerates all QEMU flags, emulated devices, OpenCore boot arguments, and shared-memory regions (`reims-vgpu` and `WSM Pro Audio`), and defines the migration path to a lean, zero-VM-exit audio pipeline and lightweight Windows Hypervisor Platform (WHP) VMM (`src/wsm-vmm`).

---

## 1. Current Execution & Control Boundaries in `src/`

| Layer | File(s) | QEMU Dependency | Replacement Target |
| --- | --- | --- | --- |
| **VM lifecycle owner** | `src/wsm-runtime/src/runtime_host.cpp`, `src/wsm-runtime/include/wsm/runtime_host.hpp` | Spawns `reims-ctl.exe start/stop/set`, reads `qemu.pid` and `vm.toml`, appends QEMU `-vnc` / `-qmp` / `-set drive.disk.*` via `--extra-args`, runs `qemu-img.exe` for compaction and work disks | `wsm-vmm` direct WHP partition lifecycle (`WHvCreatePartition` / `WHvRunVirtualProcessor`) |
| **Legacy QEMU builder** | `src/wsm-core/src/vm_manager.cpp`, `src/wsm-core/include/wsm/vm_manager.hpp` | Builds raw `qemu-system-x86_64.exe` command line and speaks TCP QMP | Retained as legacy compatibility path; audio switched to zero-VM-exit `ivshmem-plain` (`ProAudio`) |
| **QMP control & input** | `src/wsm-core/src/qmp_unix.cpp`, `src/wsm-core/include/wsm/qmp_unix.hpp` | `AF_UNIX` QMP client (`qmp.sock`, `wsm-in.sock`, `wsm-cap.sock`) for `query-status`, `stop`/`cont`, `system_powerdown`, `system_reset`, `screendump`, `input-send-event`, `device_add`/`device_del` | Direct in-process VMM control API + `virtio-vsock` input/control channel |
| **Window streaming** | `src/wsm-runtime/src/window_streamer.cpp` | Connects to QEMU's local VNC server (`127.0.0.1:5915`, `-vnc 127.0.0.1:15,display=gfx`), falls back to QMP `screendump` PPMs (`wsm-cap.sock`), injects HID over QMP `wsm-in.sock`, watches windows/clipboard over SSH (`127.0.0.1:2222`) | Direct `reims-vgpu` scanout / shared Vulkan surface handoff + `virtio-vsock` guest agent |
| **USB passthrough** | `src/wsm-runtime/include/wsm/usb_bridge.hpp`, `usb_passthrough.hpp` | Dynamic `usb-host` hot-plug over QMP `device_add`/`device_del` onto `xhci.0` (UsbDk on Windows) | Optional USB/IP or scoped xHCI passthrough module when iOS device attached |
| **Provisioning & Recovery** | `src/wsm-runtime/src/provisioner.cpp`, `src/wsm-runtime/src/macos27_build.cpp`, `src/wsm-runtime/include/wsm/qemu_extra_args.hpp` | `reims-ctl create/start/stop`, VVFAT `wsmpayload` on `usb-storage`, QMP `screendump` + `send-key` driving Recovery Terminal, `wsmwork` secondary virtio-blk disk | Retained for offline Recovery provisioning; runtime execution uses lean `wsm-vmm` |
| **Audio subsystem** | `src/wsm-services/src/services.cpp`, `src/wsm-services/src/pro_audio_engine.cpp`, `src/wsm-core/include/wsm/audio_config.hpp` | Previously `-audiodev dsound` + `virtio-sound-pci` + `ich9-intel-hda` (`hda-output`) | **`WSM Pro Audio`**: lock-free 2 MiB shared-memory ring (`ivshmem-plain` under QEMU, direct GPA RAM under `wsm-vmm`) + Windows WASAPI `IAudioClient3` (`Pro Audio` AVRT thread) + macOS `AudioServerPlugIn` |
| **Process window hiding** | `src/wsm-runtime/src/wsmd.cpp` (`hide_runtime_windows_once`) | Parks hidden `qemu-system-x86_64.exe` windows off-screen (`-32000, -32000`) | Unneeded in headless `wsm-vmm` (no host window created) |
| **Upstream patches** | `packaging/patches/*.patch`, `packaging/patches/QEMU-SOURCES.txt` | 7 QEMU patches (WHPX Win10 compat, VNC 60 Hz, display latency, 1 ms USB kbd) + 2 `reims-ctl` patches (ARM64 TCG, low-overhead/SHM audio) + 3 `reims-vgpu`/`metal2vulkan` patches | `reims-vgpu` + `metal2vulkan` stay intact; QEMU emulation patches retired once `wsm-vmm` reaches parity |

---

## 2. Complete QEMU CLI Flags & Machine Topology

When `reims-ctl` (v3731afd + WSM patches) launches macOS x86-64 on Windows x64, QEMU is invoked with:

### Core Machine, Memory & Hypervisor
```text
-machine q35,memory-backend=ram,max-ram-below-4g=1G
-object memory-backend-ram,id=ram,size=<RAM>M,share=on     # Pagefile-backed Windows section
-accel whpx                                               # Windows Hypervisor Platform (or tcg,thread=multi,tb-size=1024 on ARM64)
-m <RAM>M
-cpu Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check
-smp <N>,sockets=1,cores=<N>,threads=1
-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off
-global ICH9-LPC.disable_s3=1                             # S3 leaves reims-vgpu display dark
-device isa-applesmc,osk="ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc"
-drive if=pflash,format=raw,readonly=on,file=<OVMF_CODE.fd>
-drive if=pflash,format=raw,file=<OVMF_VARS.fd>
-smbios type=2
-smbios type=17,speed=2666,memory_type=26                 # DDR4 2666 MHz for macOS About This Mac
```

### PCIe Bus (`pcie.0`) Slot Assignments

| PCI Slot | QEMU Device | Purpose | VM-Exit / Overhead Profile | `wsm-vmm` Disposition |
| --- | --- | --- | --- | --- |
| `0x01` | `pcie-root-port` (`slot=1,speed=16,width=32`) | Root port | Low | Omitted (flat PCIe ECAM) |
| `0x02` | `ich9-ahci` (`id=sata`) + `ide-hd` (`sata.2` OpenCore, `sata.3` fallback disk, `sata.4/5` installer) | Emulated SATA/AHCI controller | **High** (AHCI MMIO/FIS traps; boot 60s -> 47s when moved to virtio) | **Replaced** by `virtio-blk` |
| `0x03` | `virtio-net-pci` (`netdev=net0`, SLIRP NAT `hostfwd` SSH `2222->22`) | Guest networking | Medium (SLIRP user-mode TCP stack) | **Kept** as lean `virtio-net` |
| `0x04` | `reims-graphics-pci` (PCI `1234:5247`, class `0x0380`) or `vmware-svga` | Metal-to-Vulkan paravirtualized GPU | Low (BAR 2 shared memory + ioeventfd/doorbell pages) | **Kept intact** (`src/wsm-vmm/src/reims_vgpu.rs`) |
| `0x05` | `qemu-xhci` (`p2=7,p3=7`) + `usb-kbd` + `usb-tablet` + dynamic `usb-host` | HID input + iPhone/iPad passthrough | **High** (1 ms USB polling timer + xHCI ring emulation) | **Eliminated** on hot path (replaced by `virtio-vsock` input; USB optional) |
| `0x06` | `virtio-blk-pci` (`drive=disk`, `detect-zeroes=on`, `l2-cache-size=32M`) | Installed macOS APFS system disk | Low | **Kept** as lean `virtio-blk` |
| `0x07` | *(Legacy)* `virtio-sound-pci` (`streams=1`, `audiodev=snd0`) | Playback audio | **High** (virtqueue kicks + 10 ms QEMU timer + DirectSound 44.1 kHz mixeng + 60–90 ms reserve) | **Eliminated** in `ProAudio` mode |
| `0x08` | *(Legacy)* `virtio-sound-pci` (`streams=1,input-streams=1`) | Capture audio | **High** (continuous DirectSoundCapture polling) | **Eliminated** in `ProAudio` mode |
| `0x09` | **`ivshmem-plain`** (`memdev=wsmaudio`, 2 MiB `share=on`) | **`WSM Pro Audio` lock-free shared-memory ring** | **Zero VM exits per audio period** | **First-class GPA shared region** in `wsm-vmm` |
| `0x1b` | *(Legacy — REMOVED)* `ich9-intel-hda` + `hda-output` | OpenCore boot chime only | **Very High** (CORB/RIRB/BDL DMA traps & IRQ storms; completely unused because `StartupMute=%01`) | **Removed completely** |

### WSM `--extra-args` Appended by `RuntimeHost`
```text
-vnc 127.0.0.1:15,display=gfx
-set drive.disk.detect-zeroes=on
-set drive.disk.l2-cache-size=32M
-qmp 'unix:<vm_dir>/wsm-in.sock,server=on,wait=off'
-qmp 'unix:<vm_dir>/wsm-cap.sock,server=on,wait=off'
```
*(Plus optional `wsmwork` virtio-blk disk during macOS 27 builds and `wsmpayload` VVFAT USB drive during Recovery setup.)*

---

## 3. OpenCore Configuration, Boot Arguments & Kexts

Generated by `reims-util` (pinned at `7867384c`) and inspected/maintained by `reims-ctl` (`crates/reims-ctl/src/opencore.rs`):

- **NVRAM (`7C436110-AB2A-4BBB-A880-FE41995C9F82`)**:
  - `boot-args`: empty by default (`-v` only for verbose diagnostics; no `alcid=` needed once HDA is removed).
  - `csr-active-config`: empty (SIP default) for Tahoe 26; modified only in Liberator macOS 27 builds.
  - `StartupMute=%01`: set by `src/wsm-guest/agent/wsm-trim.sh` to silence the EFI/macOS boot chime.
  - `prev-lang:kbd`: optional locale override (e.g. `en-US:0`).
- **PlatformInfo > Generic (SMBIOS)**:
  - `SystemProductName`: `iMac20,1` or `iMacPro1,1` (matches SMBIOS Type 17 DDR4 2666 MHz).
  - `SystemSerialNumber`, `MLB`, `SystemUUID`, 6-byte `ROM` preserved across OpenCore renewals.
- **Injected Kexts (`Kernel > Add`)**:
  1. `Graft.kext`
  2. `ReimsGraphics.kext` (binds PCI `1234:5247` → exposes Metal GPU backed by host Vulkan)
  3. `RgfxGate.kext`
  *(Legacy `Lilu.kext`, `ReimsGraphicsLoader.kext`, `RgfxIOGraphicsFamilyBridge.kext`, and `RgfxAppleGraphicsDeviceControlBridge.kext` are retired.)*
  - No kernel audio kext (`AppleALC` / `VoodooHDA`) is required: **`WSM Pro Audio`** runs entirely in macOS user space as a standard CoreAudio HAL `AudioServerPlugIn` (`/Library/Audio/Plug-Ins/HAL/WSMProAudio.driver`).

---

## 4. Shared-Memory Channels (`reims-vgpu` & `WSM Pro Audio`)

### A. `reims-graphics-pci` (PCI `1234:5247`, Class `0x0380`)
From `qemu-reims-vgpu/hw/display/reims-graphics-pci.c`:
- **BAR 0 (4 KiB, 32-bit MMIO)**:
  - Control registers + `DOORBELL` register + MSI-X table/PBA (`RVG_GRAPHICS_MSIX_OFFSET`, 1 vector).
  - Writes of `RVG_GRAPHICS_DOORBELL_CONTROL` or routed command-queue IDs signal an event/ioeventfd asynchronously without blocking the vCPU.
- **BAR 2 (1 GiB, 64-bit prefetchable RAM region)**:
  - Backed by a Windows section view mapped write-back into guest physical address space (requiring `max-ram-below-4g=1G`).
  - Lower range: control rings (`< RVG_GRAPHICS_ALLOCATIONS_OFFSET`).
  - Upper range: guest Metal buffer/texture allocations (`>= RVG_GRAPHICS_ALLOCATIONS_OFFSET`).
- **BAR 4 (32-bit non-prefetchable MMIO)**:
  - Per-process doorbell pages (`RVG_GRAPHICS_DOORBELL_PAGES` pages); `ReimsGraphics.kext` maps one page per Metal client process so user-space apps ring GPU queues without entering the kext.
- **Guest Shared Pool (dynamic GPA range above 64-bit PCI hole)**:
  - Reserved past `pci-hole64-end` / `etc/reserved-memory-end`.
  - Host Vulkan memory heap blocks are mapped/unmapped dynamically into GPA via `WHvMapGpaRange` / `WHvAdviseGpaRange` as Metal heaps grow and shrink.

### B. `WSM Pro Audio` Shared-Memory Channel (2 MiB Lock-Free Ring)
Defined identically in C++ (`src/wsm-proto/include/wsm/pro_audio_shm.hpp`), macOS HAL (`src/wsm-guest-audio/wsm_pro_audio_plugin.cpp`), and Rust (`src/wsm-vmm/src/shm_audio.rs`):
- **Transport**:
  - Under QEMU transition path: `ivshmem-plain` at PCI slot `0x09` backed by a 2 MiB `memory-backend-file` (`share=on`, `%TEMP%\wsm-pro-audio.shm` or `<vm_dir>\wsm-pro-audio.shm`).
  - Under `wsm-vmm`: Direct 2 MiB host `CreateFileMappingW` section mapped into guest physical memory via `WHvMapGpaRange` (PCI slot `0x05` BAR 2, write-back RAM).
- **Zero-VM-Exit Data Path**:
  - Cache-line-isolated (`alignas(64)`) header + playback SPSC ring (16,384 stereo float32 frames = 341 ms @ 48 kHz / 170 ms @ 96 kHz) + capture SPSC ring (16,384 stereo float32 frames).
  - macOS `AudioServerPlugIn::DoIOOperation` writes/reads PCM with release/acquire atomics directly in shared RAM — **0 MMIO traps, 0 IRQs, 0 VM exits per audio period**.
  - Windows host `ProAudioEngine` (`IAudioClient3::InitializeSharedAudioStream`, 64–256 frame period, MMCSS `"Pro Audio"` AVRT critical thread) drains/fills the ring on each hardware WASAPI event interrupt.
