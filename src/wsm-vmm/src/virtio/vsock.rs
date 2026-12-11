//! Lean `virtio-vsock` (PCI `1AF4:1053`) replacing SSH + VNC + QMP control/window channels.
//!
//! Host CID = `2`, Guest CID = `3` (standard VirtIO vsock convention). Carries WSM's `WSM1`
//! control, window geometry, clipboard, and input frames with sub-millisecond latency.

use crate::memory::VIRTIO_MMIO_BASE;
use crate::pci::{PciFunction, SLOT_VIRTIO_VSOCK};
use crate::virtio::{VirtioCommon, VIRTIO_DEV_VSOCK, VIRTIO_PCI_VENDOR};
use std::collections::VecDeque;

pub const VIRTIO_VSOCK_BAR0_GPA: u64 = VIRTIO_MMIO_BASE + 0x2000;
pub const VIRTIO_F_VERSION_1: u64 = 1 << 32;
pub const VSOCK_HOST_CID: u64 = 2;
pub const VSOCK_GUEST_CID: u64 = 3;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VsockPacket {
    pub src_cid: u64,
    pub dst_cid: u64,
    pub src_port: u32,
    pub dst_port: u32,
    pub payload: Vec<u8>,
}

pub struct VirtioVsock {
    pub common: VirtioCommon,
    pub guest_cid: u64,
    pub host_to_guest: VecDeque<VsockPacket>,
    pub guest_to_host: VecDeque<VsockPacket>,
    pub packets_tx: u64,
    pub packets_rx: u64,
}

impl VirtioVsock {
    pub fn new(guest_cid: u64) -> Self {
        Self {
            // Queue 0 = RX, Queue 1 = TX, Queue 2 = Event
            common: VirtioCommon::new(VIRTIO_F_VERSION_1, &[128, 128, 16]),
            guest_cid,
            host_to_guest: VecDeque::new(),
            guest_to_host: VecDeque::new(),
            packets_tx: 0,
            packets_rx: 0,
        }
    }

    pub fn pci_function(&self) -> PciFunction {
        let mut bars = [0u64; 6];
        let mut bar_sizes = [0u64; 6];
        bars[0] = VIRTIO_VSOCK_BAR0_GPA;
        bar_sizes[0] = 4096;
        PciFunction {
            slot: SLOT_VIRTIO_VSOCK,
            vendor_id: VIRTIO_PCI_VENDOR,
            device_id: VIRTIO_DEV_VSOCK,
            class_code: 0x07, // Simple communications controller
            subclass: 0x80,
            name: "virtio-vsock",
            bars,
            bar_sizes,
            command: 0x0006,
        }
    }

    pub fn send_to_guest(&mut self, src_port: u32, dst_port: u32, payload: Vec<u8>) {
        self.host_to_guest.push_back(VsockPacket {
            src_cid: VSOCK_HOST_CID,
            dst_cid: self.guest_cid,
            src_port,
            dst_port,
            payload,
        });
        self.packets_tx += 1;
    }

    pub fn recv_from_guest(&mut self, src_port: u32, dst_port: u32, payload: Vec<u8>) {
        self.guest_to_host.push_back(VsockPacket {
            src_cid: self.guest_cid,
            dst_cid: VSOCK_HOST_CID,
            src_port,
            dst_port,
            payload,
        });
        self.packets_rx += 1;
    }
}
