//! Lightweight x86-64 vCPU VM-exit dispatcher for `wsm-vmm`.
//!
//! Dispatches only the minimal exits needed by macOS + `reims-vgpu`:
//! - PCIe ECAM configuration space (`0xB000_0000..0xC000_0000`)
//! - `reims-graphics-pci` BAR 0 registers & BAR 4 per-process doorbells
//! - `virtio-blk` / `virtio-net` / `virtio-vsock` MMIO queue notifications
//! - Minimal AppleSMC (`0x300..0x320`) & COM1 serial (`0x3F8`) I/O ports
//! - macOS-compatible Intel Skylake CPUID & VMware TSC frequency leaf (`0x40000010`)
//!
//! Notice: **WSM Pro Audio** (`0xC008_0000`, 2 MiB) is mapped directly as guest RAM and NEVER
//! triggers a `MemoryAccess` VM exit!

use crate::memory::{
    PCIE_ECAM_BASE, PCIE_ECAM_SIZE, REIMS_VGPU_BAR0_GPA, REIMS_VGPU_BAR4_GPA,
};
use crate::pci::PciBus;
use crate::reims_vgpu::ReimsVgpuDevice;
use crate::virtio::blk::{VirtioBlk, VIRTIO_BLK_BAR0_GPA};
use crate::virtio::net::{VirtioNet, VIRTIO_NET_BAR0_GPA};
use crate::virtio::vsock::{VirtioVsock, VIRTIO_VSOCK_BAR0_GPA};
use crate::whp::{HypervisorBackend, VcpuExit, VmmError};

pub const APPLESMC_PORT_BASE: u16 = 0x300;
pub const APPLESMC_PORT_END: u16 = 0x31F;
pub const SERIAL_COM1_BASE: u16 = 0x3F8;
pub const SERIAL_COM1_END: u16 = 0x3FF;

#[derive(Clone, Debug, Default)]
pub struct VcpuExitStats {
    pub total_exits: u64,
    pub mmio_exits: u64,
    pub pio_exits: u64,
    pub cpuid_exits: u64,
    pub msr_exits: u64,
    pub halt_exits: u64,
    pub audio_vm_exits: u64, // Always 0 for WSM Pro Audio shared-memory path!
}

pub struct ExitContext<'a> {
    pub pci: &'a mut PciBus,
    pub vgpu: &'a mut ReimsVgpuDevice,
    pub blk: &'a mut VirtioBlk,
    pub net: &'a mut VirtioNet,
    pub vsock: &'a mut VirtioVsock,
    pub serial_out: &'a mut Vec<u8>,
    pub stats: &'a mut VcpuExitStats,
}

/// Handles a single vCPU VM exit and advances RIP when appropriate. Returns `false` to stop.
pub fn handle_vcpu_exit(
    hv: &mut dyn HypervisorBackend,
    vcpu_id: u32,
    exit: &VcpuExit,
    ctx: &mut ExitContext<'_>,
) -> Result<bool, VmmError> {
    ctx.stats.total_exits += 1;
    match *exit {
        VcpuExit::MemoryAccess {
            gpa,
            is_write,
            data,
            instruction_len,
            ..
        } => {
            ctx.stats.mmio_exits += 1;
            let mut read_val: u32 = 0;

            if (PCIE_ECAM_BASE..PCIE_ECAM_BASE + PCIE_ECAM_SIZE).contains(&gpa) {
                let off = gpa - PCIE_ECAM_BASE;
                if is_write {
                    ctx.pci.write_ecam_u32(off, data as u32);
                } else {
                    read_val = ctx.pci.read_ecam_u32(off);
                }
            } else if (REIMS_VGPU_BAR0_GPA..REIMS_VGPU_BAR0_GPA + 4096).contains(&gpa) {
                let off = gpa - REIMS_VGPU_BAR0_GPA;
                if is_write {
                    ctx.vgpu.write_bar0(off, data as u32);
                } else {
                    read_val = ctx.vgpu.read_bar0(off);
                }
            } else if (REIMS_VGPU_BAR4_GPA..REIMS_VGPU_BAR4_GPA + 256 * 1024).contains(&gpa) {
                if is_write {
                    ctx.vgpu.write_bar4_doorbell(gpa - REIMS_VGPU_BAR4_GPA, data as u32);
                }
            } else if (VIRTIO_BLK_BAR0_GPA..VIRTIO_BLK_BAR0_GPA + 4096).contains(&gpa) {
                if is_write {
                    ctx.blk.common.notify_queue(0);
                } else {
                    read_val = ctx.blk.common.status as u32;
                }
            } else if (VIRTIO_NET_BAR0_GPA..VIRTIO_NET_BAR0_GPA + 4096).contains(&gpa) {
                if is_write {
                    ctx.net.common.notify_queue((data & 1) as usize);
                } else {
                    read_val = ctx.net.common.status as u32;
                }
            } else if (VIRTIO_VSOCK_BAR0_GPA..VIRTIO_VSOCK_BAR0_GPA + 4096).contains(&gpa) {
                if is_write {
                    ctx.vsock.common.notify_queue((data & 1) as usize);
                } else {
                    read_val = ctx.vsock.common.status as u32;
                }
            }

            let mut regs = hv.get_regs(vcpu_id)?;
            if !is_write {
                regs.rax = read_val as u64;
            }
            regs.rip = regs.rip.wrapping_add(instruction_len as u64);
            hv.set_regs(vcpu_id, &regs)?;
            Ok(true)
        }
        VcpuExit::IoPortAccess {
            port,
            is_write,
            rax,
            instruction_len,
            ..
        } => {
            ctx.stats.pio_exits += 1;
            let mut regs = hv.get_regs(vcpu_id)?;
            if (SERIAL_COM1_BASE..=SERIAL_COM1_END).contains(&port) {
                if is_write && port == SERIAL_COM1_BASE {
                    ctx.serial_out.push((rax & 0xFF) as u8);
                } else if !is_write && port == SERIAL_COM1_BASE + 5 {
                    regs.rax = 0x60; // Line Status Register: TX holding register empty
                }
            } else if (APPLESMC_PORT_BASE..=APPLESMC_PORT_END).contains(&port) && !is_write {
                regs.rax = 0x00; // AppleSMC status idle
            }
            regs.rip = regs.rip.wrapping_add(instruction_len as u64);
            hv.set_regs(vcpu_id, &regs)?;
            Ok(true)
        }
        VcpuExit::Cpuid {
            rax,
            instruction_len,
            ..
        } => {
            ctx.stats.cpuid_exits += 1;
            let mut regs = hv.get_regs(vcpu_id)?;
            match rax {
                0x0000_0000 => {
                    // GenuineIntel vendor string expected by macOS XNU
                    regs.rax = 0x16;
                    regs.rbx = u32::from_le_bytes(*b"Genu") as u64;
                    regs.rdx = u32::from_le_bytes(*b"ineI") as u64;
                    regs.rcx = u32::from_le_bytes(*b"ntel") as u64;
                }
                0x4000_0000 => {
                    // VMware/KVM timing leaf signature for macOS TSC frequency discovery
                    regs.rax = 0x4000_0010;
                    regs.rbx = u32::from_le_bytes(*b"WSMV") as u64;
                    regs.rcx = u32::from_le_bytes(*b"MM\0\0") as u64;
                    regs.rdx = 0;
                }
                0x4000_0010 => {
                    // TSC frequency in kHz (3.0 GHz nominal) & bus frequency (100 MHz)
                    regs.rax = 3_000_000;
                    regs.rbx = 100_000;
                    regs.rcx = 0;
                    regs.rdx = 0;
                }
                _ => {
                    regs.rax = 0;
                    regs.rbx = 0;
                    regs.rcx = 0;
                    regs.rdx = 0;
                }
            }
            regs.rip = regs.rip.wrapping_add(instruction_len as u64);
            hv.set_regs(vcpu_id, &regs)?;
            Ok(true)
        }
        VcpuExit::MsrAccess {
            instruction_len, ..
        } => {
            ctx.stats.msr_exits += 1;
            let mut regs = hv.get_regs(vcpu_id)?;
            regs.rip = regs.rip.wrapping_add(instruction_len as u64);
            hv.set_regs(vcpu_id, &regs)?;
            Ok(true)
        }
        VcpuExit::Halt | VcpuExit::Canceled => {
            ctx.stats.halt_exits += 1;
            Ok(false)
        }
        VcpuExit::Unsupported(_) => Ok(false),
    }
}
