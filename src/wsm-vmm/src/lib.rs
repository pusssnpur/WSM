//! `wsm-vmm` — Lightweight Windows Hypervisor Platform (WHP) VMM for WSM.
//!
//! Replaces general-purpose QEMU device emulation with a minimal, low-latency VMM exposing ONLY:
//! - `virtio-blk` (macOS APFS disk)
//! - `virtio-net` (networking)
//! - `virtio-vsock` (host <-> guest control, window, clipboard & input bridge)
//! - `reims-graphics-pci` (`1234:5247` Metal-to-Vulkan GPU passthrough)
//! - `wsm-pro-audio` (2 MiB lock-free shared-memory ring — **zero VM exits** for DAW audio)

pub mod memory;
pub mod pci;
pub mod reims_vgpu;
pub mod shm_audio;
pub mod vcpu;
pub mod virtio;
pub mod whp;

use crate::memory::{GuestMemory, PRO_AUDIO_SHM_GPA};
use crate::pci::{PciBus, PciFunction, SLOT_PRO_AUDIO_SHM};
use crate::reims_vgpu::ReimsVgpuDevice;
use crate::shm_audio::{ProAudioShmRegion, PRO_AUDIO_SHM_SIZE};
use crate::vcpu::{handle_vcpu_exit, ExitContext, VcpuExitStats};
use crate::virtio::blk::VirtioBlk;
use crate::virtio::net::VirtioNet;
use crate::virtio::vsock::{VirtioVsock, VSOCK_GUEST_CID};
use crate::whp::{GpaFlags, HypervisorBackend, VmmError};

#[derive(Clone, Debug)]
pub struct VmmConfig {
    pub vcpus: u32,
    pub ram_mb: u64,
    pub display_width: u32,
    pub display_height: u32,
    pub vgpu_bar2_mb: usize,
    pub audio_sample_rate: u32,
    pub audio_channels: u32,
    pub audio_period_frames: u32,
    pub disk_size_bytes: usize,
    /// Optional cap on physical host RAM committed in dry-run/test/bench mode.
    pub backing_ram_cap_bytes: Option<u64>,
}

impl Default for VmmConfig {
    fn default() -> Self {
        Self {
            vcpus: 4,
            ram_mb: 5120,
            display_width: 1920,
            display_height: 1080,
            vgpu_bar2_mb: 16,
            audio_sample_rate: 48_000,
            audio_channels: 2,
            audio_period_frames: 128,
            disk_size_bytes: 1024 * 1024,
            backing_ram_cap_bytes: Some(4 * 1024 * 1024),
        }
    }
}

pub struct WsmVmm<H: HypervisorBackend> {
    pub cfg: VmmConfig,
    pub hv: H,
    pub memory: GuestMemory,
    pub pci: PciBus,
    pub blk: VirtioBlk,
    pub net: VirtioNet,
    pub vsock: VirtioVsock,
    pub vgpu: ReimsVgpuDevice,
    pub pro_audio: ProAudioShmRegion,
    pub serial_out: Vec<u8>,
    pub stats: VcpuExitStats,
}

impl<H: HypervisorBackend> WsmVmm<H> {
    pub fn build(cfg: VmmConfig, mut hv: H) -> Result<Self, VmmError> {
        hv.configure_processor_count(cfg.vcpus)?;
        hv.setup_partition()?;

        let vgpu_bar2_bytes = cfg.vgpu_bar2_mb * 1024 * 1024;
        let mut memory = GuestMemory::allocate(
            cfg.ram_mb * 1024 * 1024,
            vgpu_bar2_bytes as u64,
            cfg.backing_ram_cap_bytes,
        );
        memory.map_into_hypervisor(&mut hv)?;

        let blk = VirtioBlk::new_memory_disk(cfg.disk_size_bytes, false);
        let net = VirtioNet::new([0x52, 0x54, 0x00, 0x01, 0x02, 0x03]);
        let vsock = VirtioVsock::new(VSOCK_GUEST_CID);
        let mut vgpu = ReimsVgpuDevice::new(cfg.display_width, cfg.display_height, vgpu_bar2_bytes);
        vgpu.map_bar2(&mut hv)?;

        let mut pro_audio =
            ProAudioShmRegion::new(cfg.audio_sample_rate, cfg.audio_channels, cfg.audio_period_frames);
        // Map the 2 MiB WSM Pro Audio shared-memory ring directly as write-back guest RAM
        // so guest CoreAudio I/O incurs ZERO VM exits.
        unsafe {
            hv.map_gpa_range(
                pro_audio.as_mut_ptr(),
                PRO_AUDIO_SHM_GPA,
                PRO_AUDIO_SHM_SIZE as u64,
                GpaFlags::RW,
            )?;
        }

        let mut pci = PciBus::new();
        pci.register(blk.pci_function());
        pci.register(net.pci_function());
        pci.register(vsock.pci_function());
        pci.register(vgpu.pci_function());
        pci.register(Self::pro_audio_pci_function());

        for vcpu_id in 0..cfg.vcpus {
            hv.create_vcpu(vcpu_id)?;
        }

        Ok(Self {
            cfg,
            hv,
            memory,
            pci,
            blk,
            net,
            vsock,
            vgpu,
            pro_audio,
            serial_out: Vec::new(),
            stats: VcpuExitStats::default(),
        })
    }

    fn pro_audio_pci_function() -> PciFunction {
        let mut bars = [0u64; 6];
        let mut bar_sizes = [0u64; 6];
        bars[2] = PRO_AUDIO_SHM_GPA;
        bar_sizes[2] = PRO_AUDIO_SHM_SIZE as u64;
        PciFunction {
            slot: SLOT_PRO_AUDIO_SHM,
            vendor_id: 0x1AF4,
            device_id: 0x1110, // ivshmem-compatible BAR 2 shared memory device
            class_code: 0x05,  // Memory controller
            subclass: 0x00,
            name: "wsm-pro-audio-shm",
            bars,
            bar_sizes,
            command: 0x0002,
        }
    }

    /// Runs the vCPU exit loop on `vcpu_id` until `Halt` or `max_exits`.
    pub fn run_vcpu_loop(&mut self, vcpu_id: u32, max_exits: u64) -> Result<u64, VmmError> {
        let mut handled = 0u64;
        while handled < max_exits {
            let exit = self.hv.run_vcpu(vcpu_id)?;
            let mut ctx = ExitContext {
                pci: &mut self.pci,
                vgpu: &mut self.vgpu,
                blk: &mut self.blk,
                net: &mut self.net,
                vsock: &mut self.vsock,
                serial_out: &mut self.serial_out,
                stats: &mut self.stats,
            };
            let cont = handle_vcpu_exit(&mut self.hv, vcpu_id, &exit, &mut ctx)?;
            handled += 1;
            if !cont {
                break;
            }
        }
        Ok(handled)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::memory::{PCIE_ECAM_BASE, REIMS_VGPU_BAR0_GPA};
    use crate::pci::{SLOT_PRO_AUDIO_SHM, SLOT_REIMS_VGPU};
    use crate::reims_vgpu::{REG_DEVICE_ID, REG_DOORBELL, RVG_DOORBELL_CONTROL};
    use crate::shm_audio::PRO_AUDIO_SHM_MAGIC;
    use crate::virtio::blk::{VIRTIO_BLK_T_FLUSH, VIRTIO_BLK_T_IN, VIRTIO_BLK_T_OUT};
    use crate::whp::{SimulatedWhpBackend, VcpuExit};

    #[test]
    fn lean_vmm_topology_has_zero_hda_and_maps_vgpu_plus_pro_audio() {
        let hv = SimulatedWhpBackend::new();
        let cfg = VmmConfig {
            vcpus: 6,
            ram_mb: 8192,
            vgpu_bar2_mb: 4,
            audio_sample_rate: 96_000,
            audio_period_frames: 64,
            backing_ram_cap_bytes: Some(2 * 1024 * 1024),
            ..VmmConfig::default()
        };
        let mut vmm = WsmVmm::build(cfg, hv).expect("VMM build");

        // Exactly 5 lean PCI devices: virtio-blk, virtio-net, virtio-vsock, reims-vgpu, pro-audio-shm.
        assert_eq!(vmm.pci.device_count(), 5);
        for d in vmm.pci.devices() {
            assert_ne!(d.name, "ich9-intel-hda");
            assert_ne!(d.name, "qemu-xhci");
        }

        // Verify reims-vgpu PCI ID (1234:5247) and WSM Pro Audio PCI ID (1AF4:1110) via ECAM.
        let vgpu_id = vmm.pci.read_ecam_u32((SLOT_REIMS_VGPU as u64) << 15);
        assert_eq!(vgpu_id, 0x5247_1234);
        let audio_id = vmm.pci.read_ecam_u32((SLOT_PRO_AUDIO_SHM as u64) << 15);
        assert_eq!(audio_id, 0x1110_1AF4);

        // Verify Pro Audio shared memory header & GPA mapping.
        assert_eq!(vmm.pro_audio.header().config.magic, PRO_AUDIO_SHM_MAGIC);
        assert_eq!(vmm.pro_audio.header().config.sample_rate, 96_000);
        assert_eq!(vmm.pro_audio.header().config.period_frames, 64);
        assert!(vmm.hv.mapped_regions.contains_key(&PRO_AUDIO_SHM_GPA));

        // Verify dynamic reims-vgpu Shared Pool GPA mapping.
        let pool_gpa = vmm
            .vgpu
            .map_shared_pool_piece(&mut vmm.memory, &mut vmm.hv, 256 * 1024)
            .expect("map shared pool");
        assert!(vmm.hv.mapped_regions.contains_key(&pool_gpa));
        assert_eq!(vmm.vgpu.pool_piece_count(), 1);
    }

    #[test]
    fn vcpu_dispatch_handles_cpuid_vgpu_doorbell_and_serial_with_zero_audio_exits() {
        let mut hv = SimulatedWhpBackend::new();
        hv.push_exit(VcpuExit::Cpuid { rax: 0, rcx: 0, instruction_len: 2 });
        hv.push_exit(VcpuExit::MemoryAccess {
            gpa: PCIE_ECAM_BASE + ((SLOT_REIMS_VGPU as u64) << 15),
            is_write: false,
            access_size: 4,
            data: 0,
            instruction_len: 4,
        });
        hv.push_exit(VcpuExit::MemoryAccess {
            gpa: REIMS_VGPU_BAR0_GPA + REG_DEVICE_ID,
            is_write: false,
            access_size: 4,
            data: 0,
            instruction_len: 4,
        });
        hv.push_exit(VcpuExit::MemoryAccess {
            gpa: REIMS_VGPU_BAR0_GPA + REG_DOORBELL,
            is_write: true,
            access_size: 4,
            data: RVG_DOORBELL_CONTROL as u64,
            instruction_len: 4,
        });
        hv.push_exit(VcpuExit::IoPortAccess {
            port: 0x3F8,
            is_write: true,
            access_size: 1,
            rax: b'W' as u64,
            instruction_len: 1,
        });
        hv.push_exit(VcpuExit::Halt);

        let mut vmm = WsmVmm::build(VmmConfig::default(), hv).expect("VMM build");
        let n = vmm.run_vcpu_loop(0, 32).expect("run vcpu");
        assert_eq!(n, 6);
        assert_eq!(vmm.vgpu.control_doorbells, 1);
        assert_eq!(vmm.serial_out, b"W");
        assert_eq!(vmm.stats.audio_vm_exits, 0);
    }

    #[test]
    fn virtio_blk_net_vsock_and_zero_exit_pro_audio_roundtrip() {
        let hv = SimulatedWhpBackend::new();
        let mut vmm = WsmVmm::build(VmmConfig::default(), hv).expect("VMM build");

        // virtio-blk write -> read -> flush
        let mut wbuf = [0xABu8; 512];
        assert_eq!(vmm.blk.process_request(VIRTIO_BLK_T_OUT, 2, &mut wbuf), 0);
        let mut rbuf = [0u8; 512];
        assert_eq!(vmm.blk.process_request(VIRTIO_BLK_T_IN, 2, &mut rbuf), 0);
        assert_eq!(rbuf, wbuf);
        assert_eq!(vmm.blk.process_request(VIRTIO_BLK_T_FLUSH, 0, &mut []), 0);

        // virtio-net & virtio-vsock queues
        vmm.net.guest_tx_frame(vec![0xFF; 64]);
        vmm.net.host_inject_rx_frame(vec![0x11; 64]);
        assert_eq!(vmm.net.tx_packets, 1);
        assert_eq!(vmm.net.rx_packets, 1);

        vmm.vsock.send_to_guest(4445, 4445, b"WSM1".to_vec());
        vmm.vsock.recv_from_guest(4445, 4445, b"ACK".to_vec());
        assert_eq!(vmm.vsock.packets_tx, 1);
        assert_eq!(vmm.vsock.packets_rx, 1);

        // Zero-VM-exit WSM Pro Audio 64-frame @ 96 kHz stereo cycle (wrap-around stress)
        let mut in_pcm = vec![0.0f32; 128 * 2];
        let mut out_pcm = vec![0.0f32; 128 * 2];
        for cycle in 0..200u32 {
            let val = (cycle as f32) * 0.001;
            in_pcm.fill(val);
            assert_eq!(vmm.pro_audio.guest_write_playback(&in_pcm, 128), 128);
            assert_eq!(vmm.pro_audio.host_read_playback(&mut out_pcm, 128), 128);
            assert!((out_pcm[0] - val).abs() < 1e-6);
            assert!((out_pcm[255] - val).abs() < 1e-6);
        }
        assert_eq!(vmm.stats.audio_vm_exits, 0);
    }
}
