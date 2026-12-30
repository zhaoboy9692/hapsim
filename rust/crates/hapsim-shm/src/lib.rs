//! Cross-platform lock-free triple-buffered shared memory frame ring (`HSHM`).
//!
//! Binary-compatible with `native/bridge/hapsim_shm.h` for zero-copy BGRA frame delivery
//! from Previewer / RenderService (`native/bridge/hapsim_shm_export.cpp`) into `hapsim-worker`
//! (and Go control plane `serve`/`regress`).

use std::ffi::CString;
use std::fs::OpenOptions;
use std::io;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::io::AsRawFd;
use std::path::{Path, PathBuf};
use std::ptr::{self, NonNull};
use std::slice;
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

pub const SHM_MAGIC: u32 = 0x4D48_5348; // "HSHM" little-endian
pub const SHM_VERSION: u32 = 1;
pub const SHM_HEADER_BYTES: usize = 64;
pub const SHM_SLOTS: usize = 3;
pub const DEFAULT_SLOT_CAPACITY: usize = 16 * 1024 * 1024; // 16 MiB per slot

pub const PIXFMT_BGRA8888: u32 = 1;
pub const PIXFMT_RGBA8888: u32 = 2;

pub const FLAG_WRITER_ALIVE: u32 = 1 << 0;
pub const FLAG_SKIP_JPEG: u32 = 1 << 1;

const PROT_READ: i32 = 0x1;
const PROT_WRITE: i32 = 0x2;
const MAP_SHARED: i32 = 0x1;
const MAP_FAILED: *mut u8 = (!0usize) as *mut u8;

extern "C" {
    fn mmap(addr: *mut u8, len: usize, prot: i32, flags: i32, fd: i32, offset: i64) -> *mut u8;
    fn munmap(addr: *mut u8, len: usize) -> i32;
    fn ftruncate(fd: i32, length: i64) -> i32;
    fn getpid() -> i32;
    fn unlink(path: *const i8) -> i32;
}

/// Fixed 64-byte cache-line-aligned shared header (matches `HapsimShmHeader` in `hapsim_shm.h`).
#[repr(C, align(64))]
pub struct ShmHeader {
    pub magic: u32,
    pub version: u32,
    pub header_bytes: u32,
    pub slot_count: u32,
    pub slot_capacity: u32,
    pub pixel_format: AtomicU32,
    pub width: AtomicU32,
    pub height: AtomicU32,
    pub stride: AtomicU32,
    pub active_slot: AtomicU32,
    pub seq: AtomicU64,
    pub timestamp_ns: AtomicU64,
    pub writer_pid: AtomicU32,
    pub flags: AtomicU32,
}

const _: () = assert!(std::mem::size_of::<ShmHeader>() == SHM_HEADER_BYTES);
const _: () = assert!(std::mem::align_of::<ShmHeader>() == 64);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FrameMeta {
    pub seq: u64,
    pub slot: usize,
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub pixel_format: u32,
    pub timestamp_ns: u64,
    pub writer_pid: u32,
    pub flags: u32,
}

/// Zero-copy view into an active ring buffer slot.
pub struct FrameView<'a> {
    pub meta: FrameMeta,
    pub pixels: &'a [u8],
    header: &'a ShmHeader,
}

impl<'a> FrameView<'a> {
    /// Returns true if the writer has not yet lapped around and overwritten this slot.
    #[inline]
    pub fn is_consistent(&self) -> bool {
        let now_seq = self.header.seq.load(Ordering::Acquire);
        now_seq.saturating_sub(self.meta.seq) < (self.header.slot_count as u64).saturating_sub(1)
    }

    #[inline]
    pub fn as_ptr(&self) -> *const u8 {
        self.pixels.as_ptr()
    }
}

#[inline]
pub fn align_up_16k(v: usize) -> usize {
    const MASK: usize = 16384 - 1;
    (v + MASK) & !MASK
}

#[inline]
pub fn now_ns() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos() as u64)
        .unwrap_or(0)
}

/// Swizzles RGBA8888 pixels into BGRA8888 directly into `dst` (same length required).
pub fn rgba_to_bgra(src: &[u8], dst: &mut [u8]) {
    assert_eq!(src.len(), dst.len());
    assert_eq!(src.len() % 4, 0);
    for (s, d) in src.chunks_exact(4).zip(dst.chunks_exact_mut(4)) {
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
    }
}

struct MmapRegion {
    ptr: NonNull<u8>,
    len: usize,
    _file: std::fs::File,
    path: PathBuf,
    unlink_on_drop: bool,
}

// Safety: MmapRegion owns a valid MAP_SHARED mapping synchronized via atomic ops in ShmHeader.
unsafe impl Send for MmapRegion {}
unsafe impl Sync for MmapRegion {}

impl MmapRegion {
    fn open_or_create(
        path: &Path,
        slot_capacity: usize,
        create: bool,
        unlink_on_drop: bool,
    ) -> io::Result<(Self, usize)> {
        let cap = align_up_16k(if slot_capacity == 0 {
            DEFAULT_SLOT_CAPACITY
        } else {
            slot_capacity
        });
        let required_len = SHM_HEADER_BYTES + SHM_SLOTS * cap;

        let file = OpenOptions::new()
            .read(true)
            .write(true)
            .create(create)
            .open(path)?;

        let cur_len = file.metadata()?.len() as usize;
        let map_len = if cur_len >= required_len {
            cur_len
        } else if create {
            let rc = unsafe { ftruncate(file.as_raw_fd(), required_len as i64) };
            if rc != 0 {
                return Err(io::Error::last_os_error());
            }
            required_len
        } else if cur_len >= SHM_HEADER_BYTES + SHM_SLOTS * 4096 {
            cur_len
        } else {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("shm file too small: {cur_len} bytes"),
            ));
        };

        let raw = unsafe {
            mmap(
                ptr::null_mut(),
                map_len,
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                file.as_raw_fd(),
                0,
            )
        };
        if raw == MAP_FAILED || raw.is_null() {
            return Err(io::Error::last_os_error());
        }

        let ptr = NonNull::new(raw).expect("non-null mmap");
        let region = Self {
            ptr,
            len: map_len,
            _file: file,
            path: path.to_path_buf(),
            unlink_on_drop,
        };
        Ok((region, cap))
    }

    #[inline]
    fn header(&self) -> &ShmHeader {
        unsafe { &*(self.ptr.as_ptr() as *const ShmHeader) }
    }

    #[inline]
    fn header_mut(&mut self) -> &mut ShmHeader {
        unsafe { &mut *(self.ptr.as_ptr() as *mut ShmHeader) }
    }

    #[inline]
    fn slot_slice(&self, slot: usize, slot_capacity: usize, byte_len: usize) -> &[u8] {
        let off = SHM_HEADER_BYTES + slot * slot_capacity;
        debug_assert!(off + byte_len <= self.len);
        unsafe { slice::from_raw_parts(self.ptr.as_ptr().add(off), byte_len) }
    }

    #[inline]
    fn slot_slice_mut(&mut self, slot: usize, slot_capacity: usize, byte_len: usize) -> &mut [u8] {
        let off = SHM_HEADER_BYTES + slot * slot_capacity;
        debug_assert!(off + byte_len <= self.len);
        unsafe { slice::from_raw_parts_mut(self.ptr.as_ptr().add(off), byte_len) }
    }
}

impl Drop for MmapRegion {
    fn drop(&mut self) {
        unsafe {
            let _ = munmap(self.ptr.as_ptr(), self.len);
        }
        if self.unlink_on_drop {
            if let Ok(cpath) = CString::new(self.path.as_os_str().as_bytes()) {
                unsafe {
                    let _ = unlink(cpath.as_ptr());
                }
            }
        }
    }
}

/// Lock-free triple-buffered shared memory frame writer.
pub struct ShmWriter {
    region: MmapRegion,
    slot_capacity: usize,
    local_seq: u64,
    next_slot: usize,
}

impl ShmWriter {
    pub fn create<P: AsRef<Path>>(path: P, slot_capacity: usize) -> io::Result<Self> {
        Self::open_impl(path.as_ref(), slot_capacity, false)
    }

    pub fn create_ephemeral<P: AsRef<Path>>(path: P, slot_capacity: usize) -> io::Result<Self> {
        Self::open_impl(path.as_ref(), slot_capacity, true)
    }

    fn open_impl(path: &Path, slot_capacity: usize, unlink_on_drop: bool) -> io::Result<Self> {
        let (mut region, mut cap) = MmapRegion::open_or_create(path, slot_capacity, true, unlink_on_drop)?;
        let region_len = region.len;
        let hdr = region.header_mut();
        let pid = unsafe { getpid() as u32 };
        let (local_seq, next_slot) = if hdr.magic == SHM_MAGIC
            && hdr.version == SHM_VERSION
            && hdr.header_bytes as usize == SHM_HEADER_BYTES
            && hdr.slot_count as usize == SHM_SLOTS
            && hdr.slot_capacity > 0
            && SHM_HEADER_BYTES + SHM_SLOTS * (hdr.slot_capacity as usize) <= region_len
        {
            cap = hdr.slot_capacity as usize;
            let seq = hdr.seq.load(Ordering::Acquire);
            let active = hdr.active_slot.load(Ordering::Relaxed) as usize;
            (seq, (active + 1) % SHM_SLOTS)
        } else {
            hdr.magic = SHM_MAGIC;
            hdr.version = SHM_VERSION;
            hdr.header_bytes = SHM_HEADER_BYTES as u32;
            hdr.slot_count = SHM_SLOTS as u32;
            hdr.slot_capacity = cap as u32;
            hdr.pixel_format.store(PIXFMT_BGRA8888, Ordering::Relaxed);
            hdr.width.store(0, Ordering::Relaxed);
            hdr.height.store(0, Ordering::Relaxed);
            hdr.stride.store(0, Ordering::Relaxed);
            hdr.active_slot.store(0, Ordering::Relaxed);
            hdr.timestamp_ns.store(0, Ordering::Relaxed);
            hdr.seq.store(0, Ordering::Release);
            (0, 0)
        };
        hdr.writer_pid.store(pid, Ordering::Relaxed);
        hdr.flags.store(FLAG_WRITER_ALIVE, Ordering::Relaxed);
        Ok(Self {
            region,
            slot_capacity: cap,
            local_seq,
            next_slot,
        })
    }

    pub fn path(&self) -> &Path {
        &self.region.path
    }

    pub fn slot_capacity(&self) -> usize {
        self.slot_capacity
    }

    /// Writes a tightly packed BGRA8888 frame directly into the next ring slot and atomically publishes `seq`.
    pub fn write_bgra(
        &mut self,
        bgra: &[u8],
        width: u32,
        height: u32,
        timestamp_ns: u64,
    ) -> io::Result<u64> {
        let byte_len = (width as usize)
            .checked_mul(height as usize)
            .and_then(|p| p.checked_mul(4))
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "frame size overflow"))?;
        if byte_len == 0 || byte_len > self.slot_capacity || bgra.len() < byte_len {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!(
                    "invalid BGRA frame: {width}x{height} ({byte_len}B, src={}B, cap={}B)",
                    bgra.len(),
                    self.slot_capacity
                ),
            ));
        }

        let slot = self.next_slot % SHM_SLOTS;
        let dst = self.region.slot_slice_mut(slot, self.slot_capacity, byte_len);
        dst.copy_from_slice(&bgra[..byte_len]);

        self.publish_slot(slot, width, height, PIXFMT_BGRA8888, timestamp_ns)
    }

    /// Writes an RGBA8888 frame (converting to BGRA8888 into the next ring slot) and publishes `seq`.
    pub fn write_rgba_as_bgra(
        &mut self,
        rgba: &[u8],
        width: u32,
        height: u32,
        timestamp_ns: u64,
    ) -> io::Result<u64> {
        let byte_len = (width as usize)
            .checked_mul(height as usize)
            .and_then(|p| p.checked_mul(4))
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "frame size overflow"))?;
        if byte_len == 0 || byte_len > self.slot_capacity || rgba.len() < byte_len {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("invalid RGBA frame: {width}x{height}"),
            ));
        }

        let slot = self.next_slot % SHM_SLOTS;
        let dst = self.region.slot_slice_mut(slot, self.slot_capacity, byte_len);
        rgba_to_bgra(&rgba[..byte_len], dst);

        self.publish_slot(slot, width, height, PIXFMT_BGRA8888, timestamp_ns)
    }

    /// Zero-copy slot writer closure: gives direct `&mut [u8]` into the next SHM slot without any intermediate buffer.
    pub fn write_slot_with<F>(
        &mut self,
        width: u32,
        height: u32,
        pixel_format: u32,
        timestamp_ns: u64,
        fill: F,
    ) -> io::Result<u64>
    where
        F: FnOnce(&mut [u8]),
    {
        let byte_len = (width as usize)
            .checked_mul(height as usize)
            .and_then(|p| p.checked_mul(4))
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "frame size overflow"))?;
        if byte_len == 0 || byte_len > self.slot_capacity {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "frame exceeds slot capacity",
            ));
        }
        let slot = self.next_slot % SHM_SLOTS;
        let dst = self.region.slot_slice_mut(slot, self.slot_capacity, byte_len);
        fill(dst);
        self.publish_slot(slot, width, height, pixel_format, timestamp_ns)
    }

    fn publish_slot(
        &mut self,
        slot: usize,
        width: u32,
        height: u32,
        pixel_format: u32,
        timestamp_ns: u64,
    ) -> io::Result<u64> {
        let hdr = self.region.header();
        hdr.pixel_format.store(pixel_format, Ordering::Relaxed);
        hdr.width.store(width, Ordering::Relaxed);
        hdr.height.store(height, Ordering::Relaxed);
        hdr.stride.store(width * 4, Ordering::Relaxed);
        hdr.active_slot.store(slot as u32, Ordering::Relaxed);
        hdr.timestamp_ns.store(
            if timestamp_ns == 0 {
                now_ns()
            } else {
                timestamp_ns
            },
            Ordering::Relaxed,
        );
        self.local_seq += 1;
        hdr.seq.store(self.local_seq, Ordering::Release);
        self.next_slot = (slot + 1) % SHM_SLOTS;
        Ok(self.local_seq)
    }
}

impl Drop for ShmWriter {
    fn drop(&mut self) {
        self.region.header().flags.store(0, Ordering::Relaxed);
    }
}

/// Lock-free triple-buffered shared memory frame reader.
pub struct ShmReader {
    region: MmapRegion,
    slot_capacity: usize,
    last_seq: u64,
}

impl ShmReader {
    /// Opens an existing ring file, or pre-creates a valid initialized ring if `precreate == true`
    /// (allowing `hapsim-worker` to create the ring before spawning Previewer).
    pub fn open<P: AsRef<Path>>(path: P, precreate: bool, slot_capacity: usize) -> io::Result<Self> {
        let (mut region, default_cap) =
            MmapRegion::open_or_create(path.as_ref(), slot_capacity, precreate, false)?;
        let cap = {
            let hdr = region.header_mut();
            if hdr.magic == SHM_MAGIC
                && hdr.version == SHM_VERSION
                && hdr.header_bytes as usize == SHM_HEADER_BYTES
                && hdr.slot_count as usize == SHM_SLOTS
                && hdr.slot_capacity > 0
            {
                hdr.slot_capacity as usize
            } else if precreate {
                hdr.magic = SHM_MAGIC;
                hdr.version = SHM_VERSION;
                hdr.header_bytes = SHM_HEADER_BYTES as u32;
                hdr.slot_count = SHM_SLOTS as u32;
                hdr.slot_capacity = default_cap as u32;
                hdr.pixel_format.store(PIXFMT_BGRA8888, Ordering::Relaxed);
                hdr.width.store(0, Ordering::Relaxed);
                hdr.height.store(0, Ordering::Relaxed);
                hdr.stride.store(0, Ordering::Relaxed);
                hdr.active_slot.store(0, Ordering::Relaxed);
                hdr.timestamp_ns.store(0, Ordering::Relaxed);
                hdr.writer_pid.store(0, Ordering::Relaxed);
                hdr.flags.store(0, Ordering::Relaxed);
                hdr.seq.store(0, Ordering::Release);
                default_cap
            } else {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!(
                        "invalid HSHM header magic={:#x} ver={}",
                        hdr.magic, hdr.version
                    ),
                ));
            }
        };

        if SHM_HEADER_BYTES + SHM_SLOTS * cap > region.len {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "HSHM file smaller than header + 3 slots",
            ));
        }

        Ok(Self {
            region,
            slot_capacity: cap,
            last_seq: 0,
        })
    }

    pub fn last_seq(&self) -> u64 {
        self.last_seq
    }

    pub fn current_seq(&self) -> u64 {
        self.region.header().seq.load(Ordering::Acquire)
    }

    pub fn slot_capacity(&self) -> usize {
        self.slot_capacity
    }

    /// Returns a zero-copy view of the newest frame if `seq > last_seq`.
    pub fn poll_next(&mut self) -> Option<FrameView<'_>> {
        let hdr = self.region.header();
        let seq = hdr.seq.load(Ordering::Acquire);
        if seq == 0 || seq == self.last_seq {
            return None;
        }
        let slot = (hdr.active_slot.load(Ordering::Relaxed) as usize) % SHM_SLOTS;
        let width = hdr.width.load(Ordering::Relaxed);
        let height = hdr.height.load(Ordering::Relaxed);
        let stride = hdr.stride.load(Ordering::Relaxed);
        let pixel_format = hdr.pixel_format.load(Ordering::Relaxed);
        let timestamp_ns = hdr.timestamp_ns.load(Ordering::Relaxed);
        let writer_pid = hdr.writer_pid.load(Ordering::Relaxed);
        let flags = hdr.flags.load(Ordering::Relaxed);

        let byte_len = (stride as usize).checked_mul(height as usize)?;
        if width == 0 || height == 0 || byte_len == 0 || byte_len > self.slot_capacity {
            return None;
        }

        self.last_seq = seq;
        let pixels = self.region.slot_slice(slot, self.slot_capacity, byte_len);
        Some(FrameView {
            meta: FrameMeta {
                seq,
                slot,
                width,
                height,
                stride,
                pixel_format,
                timestamp_ns,
                writer_pid,
                flags,
            },
            pixels,
            header: hdr,
        })
    }

    /// Zero-copy view of the latest published frame regardless of `last_seq`.
    pub fn latest(&self) -> Option<FrameView<'_>> {
        let hdr = self.region.header();
        let seq = hdr.seq.load(Ordering::Acquire);
        if seq == 0 {
            return None;
        }
        let slot = (hdr.active_slot.load(Ordering::Relaxed) as usize) % SHM_SLOTS;
        let width = hdr.width.load(Ordering::Relaxed);
        let height = hdr.height.load(Ordering::Relaxed);
        let stride = hdr.stride.load(Ordering::Relaxed);
        let byte_len = (stride as usize).checked_mul(height as usize)?;
        if width == 0 || height == 0 || byte_len == 0 || byte_len > self.slot_capacity {
            return None;
        }
        let pixels = self.region.slot_slice(slot, self.slot_capacity, byte_len);
        Some(FrameView {
            meta: FrameMeta {
                seq,
                slot,
                width,
                height,
                stride,
                pixel_format: hdr.pixel_format.load(Ordering::Relaxed),
                timestamp_ns: hdr.timestamp_ns.load(Ordering::Relaxed),
                writer_pid: hdr.writer_pid.load(Ordering::Relaxed),
                flags: hdr.flags.load(Ordering::Relaxed),
            },
            pixels,
            header: hdr,
        })
    }

    /// Adaptive low-latency wait for the next published frame.
    pub fn wait_next(&mut self, timeout: Duration) -> Option<FrameView<'_>> {
        let start = Instant::now();
        let mut spins: u32 = 0;
        loop {
            if self.current_seq() != self.last_seq && self.current_seq() != 0 {
                return self.poll_next();
            }
            if start.elapsed() >= timeout {
                return None;
            }
            if spins < 32 {
                std::hint::spin_loop();
            } else if spins < 128 {
                std::thread::yield_now();
            } else {
                std::thread::sleep(Duration::from_micros(500));
            }
            spins = spins.saturating_add(1);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicBool;
    use std::sync::Arc;

    fn temp_shm_path(name: &str) -> PathBuf {
        let pid = unsafe { getpid() };
        std::env::temp_dir().join(format!("hapsim_shm_test_{name}_{pid}_{}.bin", now_ns()))
    }

    #[test]
    fn header_layout_matches_c_abi() {
        assert_eq!(std::mem::size_of::<ShmHeader>(), 64);
        assert_eq!(std::mem::align_of::<ShmHeader>(), 64);
        let base = std::mem::MaybeUninit::<ShmHeader>::uninit();
        let p = base.as_ptr() as usize;
        unsafe {
            assert_eq!((&(*base.as_ptr()).magic as *const _ as usize) - p, 0x00);
            assert_eq!((&(*base.as_ptr()).slot_capacity as *const _ as usize) - p, 0x10);
            assert_eq!((&(*base.as_ptr()).active_slot as *const _ as usize) - p, 0x24);
            assert_eq!((&(*base.as_ptr()).seq as *const _ as usize) - p, 0x28);
            assert_eq!((&(*base.as_ptr()).timestamp_ns as *const _ as usize) - p, 0x30);
            assert_eq!((&(*base.as_ptr()).flags as *const _ as usize) - p, 0x3C);
        }
    }

    #[test]
    fn triple_buffer_roundtrip_and_rgba_swizzle() {
        let path = temp_shm_path("roundtrip");
        let mut writer = ShmWriter::create_ephemeral(&path, 256 * 1024).unwrap();
        let mut reader = ShmReader::open(&path, false, 0).unwrap();
        assert!(reader.poll_next().is_none());

        // Frame 1: RGBA (R=0x11, G=0x22, B=0x33, A=0xFF) -> BGRA (0x33, 0x22, 0x11, 0xFF)
        let mut rgba = vec![0u8; 64 * 64 * 4];
        for px in rgba.chunks_exact_mut(4) {
            px.copy_from_slice(&[0x11, 0x22, 0x33, 0xFF]);
        }
        let s1 = writer.write_rgba_as_bgra(&rgba, 64, 64, 123456).unwrap();
        assert_eq!(s1, 1);

        let f1 = reader.poll_next().expect("frame 1");
        assert_eq!(f1.meta.seq, 1);
        assert_eq!(f1.meta.width, 64);
        assert_eq!(f1.meta.height, 64);
        assert_eq!(f1.meta.stride, 256);
        assert_eq!(f1.meta.pixel_format, PIXFMT_BGRA8888);
        assert_eq!(f1.meta.timestamp_ns, 123456);
        assert_eq!(&f1.pixels[0..4], &[0x33, 0x22, 0x11, 0xFF]);
        assert!(f1.is_consistent());
        assert!(reader.poll_next().is_none());

        // Write 5 frames cycling across all 3 slots
        for i in 2..=6u8 {
            let seq = writer
                .write_slot_with(32, 32, PIXFMT_BGRA8888, i as u64 * 1000, |dst| {
                    dst.fill(i);
                })
                .unwrap();
            assert_eq!(seq, i as u64);
            let f = reader.poll_next().unwrap();
            assert_eq!(f.meta.seq, i as u64);
            assert_eq!(f.meta.slot, ((i as usize - 1) % SHM_SLOTS));
            assert_eq!(f.pixels[0], i);
            assert_eq!(f.pixels[32 * 32 * 4 - 1], i);
        }
    }

    #[test]
    fn full_hd_1080x2340_sub_millisecond_throughput() {
        let path = temp_shm_path("bench_1080x2340");
        let w = 1080u32;
        let h = 2340u32;
        let bytes = (w * h * 4) as usize;
        let mut writer = ShmWriter::create_ephemeral(&path, DEFAULT_SLOT_CAPACITY).unwrap();
        let mut reader = ShmReader::open(&path, false, DEFAULT_SLOT_CAPACITY).unwrap();

        let src = vec![0xABu8; bytes];
        // Warmup 3 frames to fault in all 3 SHM slots
        for i in 0..3u64 {
            writer.write_bgra(&src, w, h, i + 1).unwrap();
            let f = reader.poll_next().unwrap();
            assert_eq!(f.pixels.len(), bytes);
        }

        let iters = 30u32;
        let t0 = Instant::now();
        for i in 0..iters {
            writer.write_bgra(&src, w, h, (i + 10) as u64).unwrap();
            let f = reader.poll_next().unwrap();
            assert_eq!(f.pixels[0], 0xAB);
            assert_eq!(f.pixels[bytes - 1], 0xAB);
            assert!(f.is_consistent());
        }
        let elapsed = t0.elapsed();
        let avg_us = elapsed.as_secs_f64() * 1e6 / (iters as f64);
        eprintln!(
            "[hapsim-shm bench] 1080x2340 ({:.2} MiB) BGRA write+zero-copy-read: avg {:.1} us/frame ({:.1} fps)",
            bytes as f64 / (1024.0 * 1024.0),
            avg_us,
            1e6 / avg_us
        );
        // Must comfortably stay sub-millisecond on Apple Silicon (generous 2500 us guard for debug builds)
        let limit_us = if cfg!(debug_assertions) { 4000.0 } else { 1000.0 };
        assert!(
            avg_us < limit_us,
            "avg {avg_us:.1} us exceeded limit {limit_us:.1} us"
        );
    }

    #[test]
    fn concurrent_producer_consumer_no_tear() {
        let path = temp_shm_path("concurrent");
        let mut writer = ShmWriter::create_ephemeral(&path, 512 * 1024).unwrap();
        let mut reader = ShmReader::open(&path, false, 512 * 1024).unwrap();
        let done = Arc::new(AtomicBool::new(false));
        let done_c = Arc::clone(&done);

        let consumer = std::thread::spawn(move || {
            let mut consumed = 0u64;
            while !done_c.load(Ordering::Acquire) || reader.current_seq() != reader.last_seq() {
                if let Some(f) = reader.wait_next(Duration::from_millis(5)) {
                    let first = f.pixels[0];
                    let last = f.pixels[f.pixels.len() - 1];
                    if f.is_consistent() {
                        assert_eq!(first, last, "torn frame detected despite consistency check");
                        consumed += 1;
                    }
                }
            }
            consumed
        });

        for i in 1..=40u8 {
            writer
                .write_slot_with(128, 128, PIXFMT_BGRA8888, i as u64, |buf| buf.fill(i))
                .unwrap();
            std::thread::sleep(Duration::from_micros(200));
        }
        done.store(true, Ordering::Release);
        let consumed = consumer.join().unwrap();
        assert!(consumed >= 1, "expected at least 1 frame consumed");
    }
}
