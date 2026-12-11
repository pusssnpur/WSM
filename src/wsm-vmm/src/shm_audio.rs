//! Binary-identical Rust mirror of `src/wsm-proto/include/wsm/pro_audio_shm.hpp`.
//!
//! Mapped directly into Guest Physical Address space (`WHvMapGpaRange`) so the macOS
//! `WSMProAudio.driver` AudioServerPlugIn and Windows WASAPI `IAudioClient3` ("Pro Audio" AVRT)
//! exchange 48 kHz / 96 kHz PCM with **zero VM exits**.

use std::sync::atomic::{fence, AtomicU32, AtomicU64, Ordering};

pub const PRO_AUDIO_SHM_MAGIC: u64 = 0x5753_4D41_5544_3031; // "WSMAUD01"
pub const PRO_AUDIO_SHM_VERSION: u32 = 1;
pub const PRO_AUDIO_SHM_SIZE: usize = 2 * 1024 * 1024; // 2 MiB
pub const PRO_AUDIO_RING_FRAMES: u32 = 16_384;
pub const PRO_AUDIO_RING_MASK: u32 = PRO_AUDIO_RING_FRAMES - 1;
pub const PRO_AUDIO_MAX_CHANNELS: u32 = 8;
pub const PRO_AUDIO_PLAYBACK_OFFSET: usize = 4096;
pub const PRO_AUDIO_BUFFER_BYTES: usize =
    (PRO_AUDIO_RING_FRAMES as usize) * (PRO_AUDIO_MAX_CHANNELS as usize) * std::mem::size_of::<f32>();
pub const PRO_AUDIO_CAPTURE_OFFSET: usize = PRO_AUDIO_PLAYBACK_OFFSET + PRO_AUDIO_BUFFER_BYTES;

pub const FLAG_HOST_READY: u32 = 1 << 0;
pub const FLAG_GUEST_READY: u32 = 1 << 1;
pub const FLAG_HOST_RUNNING: u32 = 1 << 2;
pub const FLAG_GUEST_RUNNING: u32 = 1 << 3;

#[repr(C, align(64))]
pub struct ProAudioConfigLine {
    pub magic: u64,
    pub version: u32,
    pub sample_rate: u32,
    pub channels: u32,
    pub period_frames: u32,
    pub ring_frames: u32,
    pub playback_offset: u32,
    pub capture_offset: u32,
    pub flags: AtomicU32,
    pub reserved: [u32; 6],
}

#[repr(C, align(64))]
pub struct ProAudioPlaybackProducerLine {
    pub write_frame: AtomicU64,
    pub overruns: AtomicU64,
    pub guest_io_cycles: AtomicU64,
    pub guest_io_active: AtomicU32,
    pub guest_requested_period: AtomicU32,
    pub reserved: [u32; 8],
}

#[repr(C, align(64))]
pub struct ProAudioPlaybackConsumerLine {
    pub read_frame: AtomicU64,
    pub underruns: AtomicU64,
    pub host_sample_clock: AtomicU64,
    pub host_time_ns: AtomicU64,
    pub host_actual_period: AtomicU32,
    pub host_stream_active: AtomicU32,
    pub host_volume_q16: AtomicU32,
    pub host_muted: AtomicU32,
    pub reserved: [u32; 4],
}

#[repr(C, align(64))]
pub struct ProAudioCaptureProducerLine {
    pub write_frame: AtomicU64,
    pub overruns: AtomicU64,
    pub capture_active: AtomicU32,
    pub reserved: [u32; 11],
}

#[repr(C, align(64))]
pub struct ProAudioCaptureConsumerLine {
    pub read_frame: AtomicU64,
    pub underruns: AtomicU64,
    pub reserved: [u32; 12],
}

#[repr(C, align(64))]
pub struct ProAudioShmHeader {
    pub config: ProAudioConfigLine,
    pub pb_prod: ProAudioPlaybackProducerLine,
    pub pb_cons: ProAudioPlaybackConsumerLine,
    pub cap_prod: ProAudioCaptureProducerLine,
    pub cap_cons: ProAudioCaptureConsumerLine,
}

// Compile-time ABI checks matching C++ `pro_audio_shm.hpp`.
const _: () = assert!(std::mem::size_of::<ProAudioConfigLine>() == 64);
const _: () = assert!(std::mem::size_of::<ProAudioPlaybackProducerLine>() == 64);
const _: () = assert!(std::mem::size_of::<ProAudioPlaybackConsumerLine>() == 64);
const _: () = assert!(std::mem::size_of::<ProAudioCaptureProducerLine>() == 64);
const _: () = assert!(std::mem::size_of::<ProAudioCaptureConsumerLine>() == 64);
const _: () = assert!(std::mem::size_of::<ProAudioShmHeader>() == 320);

#[repr(C, align(4096))]
#[derive(Clone, Copy)]
struct AlignedPage([u8; 4096]);

const PRO_AUDIO_SHM_PAGES: usize = PRO_AUDIO_SHM_SIZE / 4096;

/// 2 MiB 4 KiB-page-aligned backing store for the WSM Pro Audio shared-memory region.
/// Guarantees alignment for both `WHvMapGpaRange` and 64-byte cache-line-aligned atomics.
pub struct ProAudioShmRegion {
    pages: Box<[AlignedPage]>,
}

impl ProAudioShmRegion {
    pub fn new(sample_rate: u32, channels: u32, period_frames: u32) -> Self {
        let mut region = Self {
            pages: vec![AlignedPage([0u8; 4096]); PRO_AUDIO_SHM_PAGES].into_boxed_slice(),
        };
        region.init_host(sample_rate, channels, period_frames);
        region
    }

    pub fn as_ptr(&self) -> *const u8 {
        self.pages.as_ptr() as *const u8
    }

    pub fn as_mut_ptr(&mut self) -> *mut u8 {
        self.pages.as_mut_ptr() as *mut u8
    }

    pub fn len(&self) -> usize {
        self.pages.len() * 4096
    }

    pub fn header(&self) -> &ProAudioShmHeader {
        unsafe { &*(self.as_ptr() as *const ProAudioShmHeader) }
    }

    pub fn header_mut(&mut self) -> &mut ProAudioShmHeader {
        unsafe { &mut *(self.as_mut_ptr() as *mut ProAudioShmHeader) }
    }

    pub fn init_host(&mut self, sample_rate: u32, channels: u32, period_frames: u32) {
        let sr = match sample_rate {
            44_100 | 48_000 | 96_000 => sample_rate,
            _ => 48_000,
        };
        let ch = channels.clamp(2, PRO_AUDIO_MAX_CHANNELS);
        let period = if period_frames <= 64 {
            64
        } else if period_frames <= 128 {
            128
        } else {
            256
        };
        let h = self.header_mut();
        h.config.version = PRO_AUDIO_SHM_VERSION;
        h.config.sample_rate = sr;
        h.config.channels = ch;
        h.config.period_frames = period;
        h.config.ring_frames = PRO_AUDIO_RING_FRAMES;
        h.config.playback_offset = PRO_AUDIO_PLAYBACK_OFFSET as u32;
        h.config.capture_offset = PRO_AUDIO_CAPTURE_OFFSET as u32;
        h.pb_cons.host_actual_period.store(period, Ordering::Relaxed);
        h.pb_cons.host_volume_q16.store(65536, Ordering::Relaxed);
        h.pb_cons.host_muted.store(0, Ordering::Relaxed);
        h.config.flags.store(FLAG_HOST_READY, Ordering::Release);
        fence(Ordering::Release);
        h.config.magic = PRO_AUDIO_SHM_MAGIC;
    }

    pub fn guest_write_playback(&mut self, src: &[f32], frames: u32) -> u32 {
        let ch = self.header().config.channels as usize;
        if frames == 0 || src.len() < (frames as usize) * ch {
            return 0;
        }
        let w = self.header().pb_prod.write_frame.load(Ordering::Relaxed);
        let r = self.header().pb_cons.read_frame.load(Ordering::Acquire);
        let used = w.saturating_sub(r);
        let avail = (PRO_AUDIO_RING_FRAMES as u64).saturating_sub(used) as u32;
        let to_write = frames.min(avail);
        if to_write < frames {
            self.header().pb_prod.overruns.fetch_add(1, Ordering::Relaxed);
        }
        if to_write == 0 {
            return 0;
        }

        let start = (w as u32 & PRO_AUDIO_RING_MASK) as usize;
        let first = (to_write as usize).min((PRO_AUDIO_RING_FRAMES as usize) - start);
        let second = (to_write as usize) - first;

        let ring_ptr = unsafe { self.as_mut_ptr().add(PRO_AUDIO_PLAYBACK_OFFSET) as *mut f32 };
        unsafe {
            std::ptr::copy_nonoverlapping(src.as_ptr(), ring_ptr.add(start * ch), first * ch);
            if second > 0 {
                std::ptr::copy_nonoverlapping(src.as_ptr().add(first * ch), ring_ptr, second * ch);
            }
        }
        self.header()
            .pb_prod
            .write_frame
            .store(w + to_write as u64, Ordering::Release);
        self.header()
            .pb_prod
            .guest_io_cycles
            .fetch_add(1, Ordering::Relaxed);
        to_write
    }

    pub fn host_read_playback(&mut self, dst: &mut [f32], frames: u32) -> u32 {
        let ch = self.header().config.channels as usize;
        if frames == 0 || dst.len() < (frames as usize) * ch {
            return 0;
        }
        let r = self.header().pb_cons.read_frame.load(Ordering::Relaxed);
        let w = self.header().pb_prod.write_frame.load(Ordering::Acquire);
        let avail = w.saturating_sub(r).min(PRO_AUDIO_RING_FRAMES as u64) as u32;
        let to_read = frames.min(avail);

        let ring_ptr = unsafe { self.as_ptr().add(PRO_AUDIO_PLAYBACK_OFFSET) as *const f32 };
        if to_read > 0 {
            let start = (r as u32 & PRO_AUDIO_RING_MASK) as usize;
            let first = (to_read as usize).min((PRO_AUDIO_RING_FRAMES as usize) - start);
            let second = (to_read as usize) - first;
            unsafe {
                std::ptr::copy_nonoverlapping(ring_ptr.add(start * ch), dst.as_mut_ptr(), first * ch);
                if second > 0 {
                    std::ptr::copy_nonoverlapping(ring_ptr, dst.as_mut_ptr().add(first * ch), second * ch);
                }
            }
            self.header()
                .pb_cons
                .read_frame
                .store(r + to_read as u64, Ordering::Release);
        }
        if to_read < frames {
            dst[(to_read as usize) * ch..(frames as usize) * ch].fill(0.0);
        }
        to_read
    }
}
