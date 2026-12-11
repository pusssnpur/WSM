//! Lean `virtio-net` (PCI `1AF4:1041`) device for `wsm-vmm`.

use crate::memory::VIRTIO_MMIO_BASE;
use crate::pci::{PciFunction, SLOT_VIRTIO_NET};
use crate::virtio::{VirtioCommon, VIRTIO_DEV_NET, VIRTIO_PCI_VENDOR};
use std::collections::VecDeque;

pub const VIRTIO_NET_BAR0_GPA: u64 = VIRTIO_MMIO_BASE + 0x1000;
pub const VIRTIO_NET_F_MAC: u64 = 1 << 5;
pub const VIRTIO_NET_F_STATUS: u64 = 1 << 16;
pub const VIRTIO_F_VERSION_1: u64 = 1 << 32;

pub struct VirtioNet {
    pub common: VirtioCommon,
    pub mac: [u8; 6],
    pub rx_queue: VecDeque<Vec<u8>>,
    pub tx_queue: VecDeque<Vec<u8>>,
    pub tx_packets: u64,
    pub rx_packets: u64,
}

impl VirtioNet {
    pub fn new(mac: [u8; 6]) -> Self {
        Self {
            // Queue 0 = RX, Queue 1 = TX
            common: VirtioCommon::new(
                VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS | VIRTIO_F_VERSION_1,
                &[256, 256],
            ),
            mac,
            rx_queue: VecDeque::new(),
            tx_queue: VecDeque::new(),
            tx_packets: 0,
            rx_packets: 0,
        }
    }

    pub fn pci_function(&self) -> PciFunction {
        let mut bars = [0u64; 6];
        let mut bar_sizes = [0u64; 6];
        bars[0] = VIRTIO_NET_BAR0_GPA;
        bar_sizes[0] = 4096;
        PciFunction {
            slot: SLOT_VIRTIO_NET,
            vendor_id: VIRTIO_PCI_VENDOR,
            device_id: VIRTIO_DEV_NET,
            class_code: 0x02, // Network controller
            subclass: 0x00,
            name: "virtio-net",
            bars,
            bar_sizes,
            command: 0x0006,
        }
    }

    pub fn guest_tx_frame(&mut self, frame: Vec<u8>) {
        self.tx_queue.push_back(frame);
        self.tx_packets += 1;
    }

    pub fn host_inject_rx_frame(&mut self, frame: Vec<u8>) {
        self.rx_queue.push_back(frame);
        self.rx_packets += 1;
    }
}
