//! Minimal PCIe ECAM configuration space for `wsm-vmm`.
//!
//! Hosts ONLY WSM's required paravirtual devices (zero legacy HDA, AHCI, xHCI, UHCI, VGA, or PS/2):
//! - Slot 0x01: `virtio-blk`       (1AF4:1042)
//! - Slot 0x02: `virtio-net`       (1AF4:1041)
//! - Slot 0x03: `virtio-vsock`     (1AF4:1053)
//! - Slot 0x04: `reims-graphics`   (1234:5247, class 0x0380)
//! - Slot 0x05: `wsm-pro-audio`    (1AF4:1110, ivshmem-compatible 2 MiB BAR 2)

use std::collections::BTreeMap;

pub const SLOT_VIRTIO_BLK: u8 = 0x01;
pub const SLOT_VIRTIO_NET: u8 = 0x02;
pub const SLOT_VIRTIO_VSOCK: u8 = 0x03;
pub const SLOT_REIMS_VGPU: u8 = 0x04;
pub const SLOT_PRO_AUDIO_SHM: u8 = 0x05;

#[derive(Clone, Debug)]
pub struct PciFunction {
    pub slot: u8,
    pub vendor_id: u16,
    pub device_id: u16,
    pub class_code: u8,
    pub subclass: u8,
    pub name: &'static str,
    pub bars: [u64; 6],
    pub bar_sizes: [u64; 6],
    pub command: u16,
}

impl PciFunction {
    pub fn read_config_u32(&self, offset: u16) -> u32 {
        match offset {
            0x00 => (self.vendor_id as u32) | ((self.device_id as u32) << 16),
            0x04 => (self.command as u32) | (0x0010u32 << 16), // Status: Capabilities List
            0x08 => ((self.class_code as u32) << 24) | ((self.subclass as u32) << 16),
            0x0C => 0x0000_0000, // Header type 0 (endpoint)
            0x10..=0x24 => {
                let idx = ((offset - 0x10) / 4) as usize;
                self.bars[idx] as u32
            }
            0x2C => (self.vendor_id as u32) | ((self.device_id as u32) << 16),
            _ => 0,
        }
    }

    pub fn write_config_u32(&mut self, offset: u16, value: u32) {
        if offset == 0x04 {
            self.command = (value & 0xFFFF) as u16;
        }
    }
}

pub struct PciBus {
    devices: BTreeMap<u8, PciFunction>,
}

impl PciBus {
    pub fn new() -> Self {
        Self {
            devices: BTreeMap::new(),
        }
    }

    pub fn register(&mut self, dev: PciFunction) {
        self.devices.insert(dev.slot, dev);
    }

    pub fn device_count(&self) -> usize {
        self.devices.len()
    }

    pub fn devices(&self) -> impl Iterator<Item = &PciFunction> {
        self.devices.values()
    }

    /// Decodes a PCIe ECAM access relative to `PCIE_ECAM_BASE` (bus 0 only).
    pub fn read_ecam_u32(&self, offset: u64) -> u32 {
        let bus = ((offset >> 20) & 0xFF) as u8;
        let slot = ((offset >> 15) & 0x1F) as u8;
        let func = ((offset >> 12) & 0x07) as u8;
        let reg = (offset & 0xFFC) as u16;
        if bus != 0 || func != 0 {
            return 0xFFFF_FFFF;
        }
        self.devices
            .get(&slot)
            .map_or(0xFFFF_FFFF, |d| d.read_config_u32(reg))
    }

    pub fn write_ecam_u32(&mut self, offset: u64, value: u32) {
        let bus = ((offset >> 20) & 0xFF) as u8;
        let slot = ((offset >> 15) & 0x1F) as u8;
        let func = ((offset >> 12) & 0x07) as u8;
        let reg = (offset & 0xFFC) as u16;
        if bus == 0 && func == 0 {
            if let Some(d) = self.devices.get_mut(&slot) {
                d.write_config_u32(reg, value);
            }
        }
    }
}

impl Default for PciBus {
    fn default() -> Self {
        Self::new()
    }
}
