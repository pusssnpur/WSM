//! Lean `virtio-blk` (PCI `1AF4:1042`) replacing emulated `ich9-ahci` / SATA.

use crate::memory::VIRTIO_MMIO_BASE;
use crate::pci::{PciFunction, SLOT_VIRTIO_BLK};
use crate::virtio::{VirtioCommon, VIRTIO_DEV_BLK, VIRTIO_PCI_VENDOR};

pub const VIRTIO_BLK_BAR0_GPA: u64 = VIRTIO_MMIO_BASE;
pub const VIRTIO_BLK_F_FLUSH: u64 = 1 << 9;
pub const VIRTIO_BLK_F_DISCARD: u64 = 1 << 13;
pub const VIRTIO_F_VERSION_1: u64 = 1 << 32;

pub const VIRTIO_BLK_T_IN: u32 = 0;
pub const VIRTIO_BLK_T_OUT: u32 = 1;
pub const VIRTIO_BLK_T_FLUSH: u32 = 4;

pub struct VirtioBlk {
    pub common: VirtioCommon,
    pub capacity_sectors: u64,
    pub read_only: bool,
    pub reads: u64,
    pub writes: u64,
    pub flushes: u64,
    backing: Vec<u8>,
}

impl VirtioBlk {
    pub fn new_memory_disk(size_bytes: usize, read_only: bool) -> Self {
        let aligned = (size_bytes + 511) & !511;
        Self {
            common: VirtioCommon::new(
                VIRTIO_BLK_F_FLUSH | VIRTIO_BLK_F_DISCARD | VIRTIO_F_VERSION_1,
                &[256],
            ),
            capacity_sectors: (aligned / 512) as u64,
            read_only,
            reads: 0,
            writes: 0,
            flushes: 0,
            backing: vec![0u8; aligned],
        }
    }

    pub fn pci_function(&self) -> PciFunction {
        let mut bars = [0u64; 6];
        let mut bar_sizes = [0u64; 6];
        bars[0] = VIRTIO_BLK_BAR0_GPA;
        bar_sizes[0] = 4096;
        PciFunction {
            slot: SLOT_VIRTIO_BLK,
            vendor_id: VIRTIO_PCI_VENDOR,
            device_id: VIRTIO_DEV_BLK,
            class_code: 0x01, // Mass Storage
            subclass: 0x00,
            name: "virtio-blk",
            bars,
            bar_sizes,
            command: 0x0006,
        }
    }

    pub fn process_request(&mut self, req_type: u32, sector: u64, buf: &mut [u8]) -> u8 {
        let byte_off = (sector as usize).saturating_mul(512);
        match req_type {
            VIRTIO_BLK_T_IN => {
                if byte_off + buf.len() > self.backing.len() {
                    return 1; // VIRTIO_BLK_S_IOERR
                }
                buf.copy_from_slice(&self.backing[byte_off..byte_off + buf.len()]);
                self.reads += 1;
                0
            }
            VIRTIO_BLK_T_OUT => {
                if self.read_only || byte_off + buf.len() > self.backing.len() {
                    return 1;
                }
                self.backing[byte_off..byte_off + buf.len()].copy_from_slice(buf);
                self.writes += 1;
                0
            }
            VIRTIO_BLK_T_FLUSH => {
                self.flushes += 1;
                0
            }
            _ => 2, // VIRTIO_BLK_S_UNSUPP
        }
    }
}
