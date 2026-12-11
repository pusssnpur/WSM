//! Guest Physical Address (GPA) layout for `wsm-vmm`.
//!
//! Mirrors the verified macOS x86-64 / `reims-vgpu` memory topology:
//! - Below 4 GiB RAM capped at 1 GiB (`max-ram-below-4g=1G`) so `reims-graphics-pci` BAR 2
//!   (up to 1 GiB prefetchable Metal allocations) and ECAM/MMIO sit cleanly below 4 GiB.
//! - High RAM above 4 GiB (`0x1_0000_0000`).
//! - 2 MiB `WSM Pro Audio` lock-free shared-memory ring mapped directly as write-back RAM
//!   (zero VM exits on audio I/O).
//! - Dynamic `reims-vgpu` Shared Pool GPA window above high RAM (`0x20_0000_0000`).

use crate::whp::{GpaFlags, HypervisorBackend, VmmError};

pub const LOW_RAM_BASE: u64 = 0x0000_0000;
pub const LOW_RAM_MAX: u64 = 0x4000_0000;          // 1 GiB below 4 GiB
pub const PCIE_ECAM_BASE: u64 = 0xB000_0000;       // 256 MiB ECAM window (bus 0..255)
pub const PCIE_ECAM_SIZE: u64 = 0x1000_0000;
pub const REIMS_VGPU_BAR0_GPA: u64 = 0xC000_0000;  // 4 KiB control registers + MSI-X
pub const REIMS_VGPU_BAR4_GPA: u64 = 0xC001_0000;  // 256 KiB per-process doorbells
pub const PRO_AUDIO_SHM_GPA: u64 = 0xC008_0000;    // 2 MiB lock-free WSM Pro Audio ring
pub const VIRTIO_MMIO_BASE: u64 = 0xC040_0000;     // VirtIO PCI BARs (blk, net, vsock)
pub const REIMS_VGPU_BAR2_GPA: u64 = 0xC100_0000;  // Up to 512 MiB / 1 GiB GPU section
pub const OVMF_FLASH_BASE: u64 = 0xFFC0_0000;      // 4 MiB OVMF code flash at top of 4 GiB
pub const HIGH_RAM_BASE: u64 = 0x1_0000_0000;      // 4 GiB
pub const REIMS_SHARED_POOL_BASE: u64 = 0x20_0000_0000; // 128 GiB GPA mark for dynamic Vulkan heaps

#[derive(Clone, Debug)]
pub struct MemoryLayout {
    pub low_ram_bytes: u64,
    pub high_ram_bytes: u64,
    pub pro_audio_gpa: u64,
    pub pro_audio_bytes: u64,
    pub vgpu_bar2_gpa: u64,
    pub vgpu_bar2_bytes: u64,
    pub vgpu_pool_base: u64,
    pub vgpu_pool_next: u64,
}

#[repr(C, align(4096))]
#[derive(Clone, Copy)]
struct AlignedPage([u8; 4096]);

/// 4 KiB page-aligned host memory buffer suitable for `WHvMapGpaRange`.
pub struct PageAlignedBuffer {
    pages: Box<[AlignedPage]>,
}

impl PageAlignedBuffer {
    pub fn new_zeroed(byte_len: usize) -> Self {
        let num_pages = byte_len.div_ceil(4096);
        let pages = vec![AlignedPage([0u8; 4096]); num_pages].into_boxed_slice();
        Self { pages }
    }

    pub fn len(&self) -> usize {
        self.pages.len() * 4096
    }

    pub fn is_empty(&self) -> bool {
        self.pages.is_empty()
    }

    pub fn as_ptr(&self) -> *const u8 {
        self.pages.as_ptr().cast::<u8>()
    }

    pub fn as_mut_ptr(&mut self) -> *mut u8 {
        self.pages.as_mut_ptr().cast::<u8>()
    }

    pub fn as_slice(&self) -> &[u8] {
        unsafe { std::slice::from_raw_parts(self.as_ptr(), self.len()) }
    }

    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        unsafe { std::slice::from_raw_parts_mut(self.as_mut_ptr(), self.len()) }
    }
}

pub struct GuestMemory {
    pub layout: MemoryLayout,
    low_ram: PageAlignedBuffer,
    high_ram: PageAlignedBuffer,
}

impl GuestMemory {
    /// Allocates guest RAM split across low (< 1 GiB) and high (>= 4 GiB) regions.
    /// In lightweight/dry-run mode `backing_cap_bytes` lets tests/benchmarks exercise the full
    /// layout without committing gigabytes of host pages.
    pub fn allocate(total_ram_bytes: u64, vgpu_bar2_bytes: u64, backing_cap_bytes: Option<u64>) -> Self {
        let low_ram_bytes = total_ram_bytes.min(LOW_RAM_MAX);
        let high_ram_bytes = total_ram_bytes.saturating_sub(low_ram_bytes);

        let low_alloc = backing_cap_bytes.map_or(low_ram_bytes, |c| low_ram_bytes.min(c)) as usize;
        let high_alloc = backing_cap_bytes
            .map_or(high_ram_bytes, |c| high_ram_bytes.min(c.saturating_sub(low_alloc as u64)))
            as usize;

        let layout = MemoryLayout {
            low_ram_bytes,
            high_ram_bytes,
            pro_audio_gpa: PRO_AUDIO_SHM_GPA,
            pro_audio_bytes: crate::shm_audio::PRO_AUDIO_SHM_SIZE as u64,
            vgpu_bar2_gpa: REIMS_VGPU_BAR2_GPA,
            vgpu_bar2_bytes,
            vgpu_pool_base: REIMS_SHARED_POOL_BASE,
            vgpu_pool_next: REIMS_SHARED_POOL_BASE,
        };

        Self {
            layout,
            low_ram: PageAlignedBuffer::new_zeroed(low_alloc),
            high_ram: PageAlignedBuffer::new_zeroed(high_alloc),
        }
    }

    pub fn map_into_hypervisor(&mut self, hv: &mut dyn HypervisorBackend) -> Result<(), VmmError> {
        if !self.low_ram.is_empty() {
            unsafe {
                hv.map_gpa_range(
                    self.low_ram.as_mut_ptr(),
                    LOW_RAM_BASE,
                    self.low_ram.len() as u64,
                    GpaFlags::RWX,
                )?;
            }
        }
        if !self.high_ram.is_empty() {
            unsafe {
                hv.map_gpa_range(
                    self.high_ram.as_mut_ptr(),
                    HIGH_RAM_BASE,
                    self.high_ram.len() as u64,
                    GpaFlags::RWX,
                )?;
            }
        }
        Ok(())
    }

    pub fn read_slice(&self, gpa: u64, out: &mut [u8]) -> bool {
        let low = self.low_ram.as_slice();
        if gpa < low.len() as u64 && (gpa as usize + out.len()) <= low.len() {
            out.copy_from_slice(&low[gpa as usize..gpa as usize + out.len()]);
            return true;
        }
        let high = self.high_ram.as_slice();
        if gpa >= HIGH_RAM_BASE {
            let off = (gpa - HIGH_RAM_BASE) as usize;
            if off + out.len() <= high.len() {
                out.copy_from_slice(&high[off..off + out.len()]);
                return true;
            }
        }
        false
    }

    pub fn write_slice(&mut self, gpa: u64, data: &[u8]) -> bool {
        let low = self.low_ram.as_mut_slice();
        if gpa < low.len() as u64 && (gpa as usize + data.len()) <= low.len() {
            low[gpa as usize..gpa as usize + data.len()].copy_from_slice(data);
            return true;
        }
        let high = self.high_ram.as_mut_slice();
        if gpa >= HIGH_RAM_BASE {
            let off = (gpa - HIGH_RAM_BASE) as usize;
            if off + data.len() <= high.len() {
                high[off..off + data.len()].copy_from_slice(data);
                return true;
            }
        }
        false
    }

    pub fn alloc_vgpu_pool_gpa(&mut self, size: u64) -> u64 {
        let aligned = (size + 0x1F_FFFF) & !0x1F_FFFF; // 2 MiB aligned
        let gpa = self.layout.vgpu_pool_next;
        self.layout.vgpu_pool_next += aligned;
        gpa
    }
}
