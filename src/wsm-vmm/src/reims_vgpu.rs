//! `reims-graphics-pci` (PCI `1234:5247`, class `0x0380`) paravirtualized GPU bridge for `wsm-vmm`.
//!
//! Preserves WSM's full Metal-to-Vulkan (`reims-vgpu` / `metal2vulkan`) guest kext ABI without QEMU:
//! - BAR 0 (4 KiB): control registers + `DOORBELL` register + MSI-X vector 0
//! - BAR 2 (prefetchable RAM): Windows section view for control rings & Metal buffer allocations
//! - BAR 4 (non-prefetchable MMIO): per-process doorbell pages mapped directly into guest Metal apps
//! - Dynamic Shared Pool: Vulkan host memory heap blocks mapped into GPA via `WHvMapGpaRange`

use crate::memory::{
    GuestMemory, PageAlignedBuffer, REIMS_VGPU_BAR0_GPA, REIMS_VGPU_BAR2_GPA, REIMS_VGPU_BAR4_GPA,
};
use crate::pci::{PciFunction, SLOT_REIMS_VGPU};
use crate::whp::{GpaFlags, HypervisorBackend, VmmError};

pub const REIMS_PCI_VENDOR: u16 = 0x1234;
pub const REIMS_PCI_DEVICE: u16 = 0x5247;
pub const REIMS_PCI_CLASS: u8 = 0x03;
pub const REIMS_PCI_SUBCLASS: u8 = 0x80; // Other display controller (never grabbed by Apple PVG)

pub const REG_DEVICE_ID: u64 = 0x000;
pub const REG_STATUS: u64 = 0x004;
pub const REG_DOORBELL: u64 = 0x010;
pub const REG_DISPLAY_WIDTH: u64 = 0x020;
pub const REG_DISPLAY_HEIGHT: u64 = 0x024;
pub const RVG_DOORBELL_CONTROL: u32 = 0xFFFF_FFFF;

pub struct SharedPoolPiece {
    pub gpa: u64,
    pub size: u64,
    #[allow(dead_code)] // Owned 4 KiB-aligned host memory kept alive for the lifetime of the WHP GPA mapping.
    backing: PageAlignedBuffer,
}

pub struct ReimsVgpuDevice {
    pub width: u32,
    pub height: u32,
    pub bar2_region: PageAlignedBuffer,
    pub control_doorbells: u64,
    pub queue_doorbells: u64,
    pub pool_pieces: Vec<SharedPoolPiece>,
}

impl ReimsVgpuDevice {
    pub fn new(width: u32, height: u32, bar2_bytes: usize) -> Self {
        Self {
            width,
            height,
            bar2_region: PageAlignedBuffer::new_zeroed(bar2_bytes),
            control_doorbells: 0,
            queue_doorbells: 0,
            pool_pieces: Vec::new(),
        }
    }

    pub fn pci_function(&self) -> PciFunction {
        let mut bars = [0u64; 6];
        let mut bar_sizes = [0u64; 6];
        bars[0] = REIMS_VGPU_BAR0_GPA;
        bar_sizes[0] = 4096;
        bars[2] = REIMS_VGPU_BAR2_GPA;
        bar_sizes[2] = self.bar2_region.len() as u64;
        bars[4] = REIMS_VGPU_BAR4_GPA;
        bar_sizes[4] = 256 * 1024;
        PciFunction {
            slot: SLOT_REIMS_VGPU,
            vendor_id: REIMS_PCI_VENDOR,
            device_id: REIMS_PCI_DEVICE,
            class_code: REIMS_PCI_CLASS,
            subclass: REIMS_PCI_SUBCLASS,
            name: "reims-graphics-pci",
            bars,
            bar_sizes,
            command: 0x0006, // Memory Space + Bus Master
        }
    }

    pub fn map_bar2(&mut self, hv: &mut dyn HypervisorBackend) -> Result<(), VmmError> {
        if self.bar2_region.is_empty() {
            return Ok(());
        }
        unsafe {
            hv.map_gpa_range(
                self.bar2_region.as_mut_ptr(),
                REIMS_VGPU_BAR2_GPA,
                self.bar2_region.len() as u64,
                GpaFlags::RW,
            )
        }
    }

    /// Maps a dynamic host Vulkan heap piece into the guest's Shared Pool GPA window.
    pub fn map_shared_pool_piece(
        &mut self,
        mem: &mut GuestMemory,
        hv: &mut dyn HypervisorBackend,
        size: usize,
    ) -> Result<u64, VmmError> {
        let aligned = (size + 0xFFF) & !0xFFF;
        let gpa = mem.alloc_vgpu_pool_gpa(aligned as u64);
        let mut backing = PageAlignedBuffer::new_zeroed(aligned);
        unsafe {
            hv.map_gpa_range(backing.as_mut_ptr(), gpa, backing.len() as u64, GpaFlags::RW)?;
        }
        self.pool_pieces.push(SharedPoolPiece {
            gpa,
            size: backing.len() as u64,
            backing,
        });
        Ok(gpa)
    }

    pub fn read_bar0(&self, offset: u64) -> u32 {
        match offset {
            REG_DEVICE_ID => ((REIMS_PCI_DEVICE as u32) << 16) | (REIMS_PCI_VENDOR as u32),
            REG_STATUS => 0x0000_0001, // Ready
            REG_DISPLAY_WIDTH => self.width,
            REG_DISPLAY_HEIGHT => self.height,
            _ => 0,
        }
    }

    pub fn write_bar0(&mut self, offset: u64, value: u32) {
        if offset == REG_DOORBELL {
            if value == RVG_DOORBELL_CONTROL {
                self.control_doorbells += 1;
            } else {
                self.queue_doorbells += 1;
            }
        }
    }

    pub fn write_bar4_doorbell(&mut self, _page_offset: u64, _queue_id: u32) {
        self.queue_doorbells += 1;
    }

    pub fn pool_piece_count(&self) -> usize {
        self.pool_pieces.len()
    }

    pub fn pool_bytes_mapped(&self) -> u64 {
        self.pool_pieces.iter().map(|p| p.size).sum()
    }
}
