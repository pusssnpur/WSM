//! Minimal VirtIO 1.0 modern transport primitives and WSM's 3 paravirtualized VirtIO devices:
//! - [`blk::VirtioBlk`] (`virtio-blk`)
//! - [`net::VirtioNet`] (`virtio-net`)
//! - [`vsock::VirtioVsock`] (`virtio-vsock`)

pub mod blk;
pub mod net;
pub mod vsock;

pub const VIRTIO_PCI_VENDOR: u16 = 0x1AF4;
pub const VIRTIO_DEV_NET: u16 = 0x1041;
pub const VIRTIO_DEV_BLK: u16 = 0x1042;
pub const VIRTIO_DEV_VSOCK: u16 = 0x1053;

pub const VIRTIO_STATUS_ACKNOWLEDGE: u8 = 1;
pub const VIRTIO_STATUS_DRIVER: u8 = 2;
pub const VIRTIO_STATUS_DRIVER_OK: u8 = 4;
pub const VIRTIO_STATUS_FEATURES_OK: u8 = 8;

/// Minimal split virtqueue state (VirtIO 1.0 §2.7).
#[derive(Clone, Debug, Default)]
pub struct VirtQueue {
    pub size: u16,
    pub ready: bool,
    pub desc_gpa: u64,
    pub avail_gpa: u64,
    pub used_gpa: u64,
    pub next_avail: u16,
    pub next_used: u16,
    pub kicks: u64,
}

impl VirtQueue {
    pub fn new(size: u16) -> Self {
        Self {
            size,
            ..Self::default()
        }
    }
}

/// Common VirtIO 1.0 device control register state.
#[derive(Clone, Debug)]
pub struct VirtioCommon {
    pub device_features: u64,
    pub driver_features: u64,
    pub status: u8,
    pub queue_select: u16,
    pub queues: Vec<VirtQueue>,
}

impl VirtioCommon {
    pub fn new(device_features: u64, queue_sizes: &[u16]) -> Self {
        Self {
            device_features,
            driver_features: 0,
            status: 0,
            queue_select: 0,
            queues: queue_sizes.iter().map(|&sz| VirtQueue::new(sz)).collect(),
        }
    }

    pub fn is_driver_ok(&self) -> bool {
        (self.status & VIRTIO_STATUS_DRIVER_OK) != 0
    }

    pub fn notify_queue(&mut self, queue_idx: usize) {
        if let Some(q) = self.queues.get_mut(queue_idx) {
            q.kicks += 1;
        }
    }
}
