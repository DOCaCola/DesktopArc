// SPDX-License-Identifier: MPL-2.0

//! Shared-memory ring for encoded video and audio, from the agent to the service.
//!
//! The ring has one producer, the agent, and one consumer, the service.
//! Positions grow without wrapping and the offset is the position modulo the
//! capacity. Each record is contiguous. A record that would cross the end
//! leaves a wrap marker and starts at offset 0. When the space left before
//! the end is smaller than a record header, both sides skip it without a marker.
//!
//! | Offset | Size | Field |
//! | --- | --- | --- |
//! | 0 | 4 | Total length of the record, header included, a multiple of 8 |
//! | 4 | 4 | Payload length |
//! | 8 | 1 | Kind, 0 wrap marker, 1 video, 2 audio |
//! | 9 | 1 | Display |
//! | 10 | 1 | Flags, bit 0 keyframe |
//! | 11 | 1 | Codec as its protocol value |
//! | 12 | 4 | Reserved |
//! | 16 | 8 | Capture time in microseconds |
//! | 24 | 8 | Encode start in microseconds |
//! | 32 | 8 | Encode end in microseconds |

use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};

use windows::Win32::Foundation::{CloseHandle, HANDLE, INVALID_HANDLE_VALUE, WAIT_OBJECT_0};
use windows::Win32::System::Memory::{
    CreateFileMappingW, FILE_MAP_ALL_ACCESS, MEMORY_MAPPED_VIEW_ADDRESS, MapViewOfFile, OpenFileMappingW,
    PAGE_READWRITE, UnmapViewOfFile,
};
use windows::Win32::System::Threading::{
    CreateEventW, EVENT_MODIFY_STATE, OpenEventW, SYNCHRONIZATION_SYNCHRONIZE, SetEvent, WaitForSingleObject,
};
use windows::core::HSTRING;

use crate::IpcError;
use crate::security::SecurityDescriptor;

const MAGIC: u32 = 0x4441_5231;
const RECORD_HEADER_LEN: usize = 40;

/// Header of the mapping. Positions sit on their own cache lines.
#[repr(C, align(64))]
struct RingHeader {
    magic: AtomicU32,
    capacity: AtomicU32,
    _line0: [u8; 56],
    write: AtomicU64,
    _line1: [u8; 56],
    read: AtomicU64,
    _line2: [u8; 56],
}

const HEADER_SIZE: usize = std::mem::size_of::<RingHeader>();

/// Default ring size, room for several 4K keyframes.
pub const DEFAULT_CAPACITY: usize = 16 * 1024 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum RecordKind {
    Video = 1,
    Audio = 2,
    /// An encoded AudioFormat message for the packets that follow it.
    AudioFormat = 3,
}

const KIND_WRAP: u8 = 0;
const FLAG_KEYFRAME: u8 = 1;

/// One encoded access unit or Opus packet.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FrameRecord {
    pub kind: RecordKind,
    pub display: u8,
    pub keyframe: bool,
    /// Codec as its protocol value, 0 for audio.
    pub codec: u8,
    pub capture_us: u64,
    pub encode_start_us: u64,
    pub encode_end_us: u64,
    pub data: Vec<u8>,
}

pub fn ring_names(suffix: &str) -> (String, String) {
    (format!(r"Global\DesktopArc-{suffix}-ring"), format!(r"Global\DesktopArc-{suffix}-ring-event"))
}

/// The ring header and data area, read and written with the single producer,
/// single consumer protocol. The memory is a file mapping in production and a
/// heap allocation in tests.
struct RingMemory {
    base: *mut u8,
    capacity: usize,
}

impl RingMemory {
    /// # Safety
    ///
    /// `base` is aligned to 64 bytes and points to `HEADER_SIZE + capacity`
    /// bytes that stay valid while the `RingMemory` exists.
    unsafe fn new(base: *mut u8, capacity: usize) -> RingMemory {
        RingMemory { base, capacity }
    }

    fn header(&self) -> &RingHeader {
        unsafe { &*(self.base as *const RingHeader) }
    }

    fn data(&self) -> *mut u8 {
        unsafe { self.base.add(HEADER_SIZE) }
    }

    /// Resets the positions and publishes the capacity for the producer.
    fn initialize(&self) {
        let header = self.header();
        header.write.store(0, Ordering::Relaxed);
        header.read.store(0, Ordering::Relaxed);
        header.capacity.store(self.capacity as u32, Ordering::Relaxed);
        header.magic.store(MAGIC, Ordering::Release);
    }

    fn pop(&self) -> Option<FrameRecord> {
        let header = self.header();
        let capacity = self.capacity as u64;
        let mut read = header.read.load(Ordering::Relaxed);
        let write = header.write.load(Ordering::Acquire);
        while read < write {
            let offset = (read % capacity) as usize;
            let to_end = capacity as usize - offset;
            if to_end < RECORD_HEADER_LEN {
                read += to_end as u64;
                continue;
            }
            let mut head = [0u8; RECORD_HEADER_LEN];
            unsafe { std::ptr::copy_nonoverlapping(self.data().add(offset), head.as_mut_ptr(), RECORD_HEADER_LEN) };
            let total = u32::from_le_bytes(head[0..4].try_into().expect("4 bytes")) as u64;
            if head[8] == KIND_WRAP {
                read += to_end as u64;
                continue;
            }
            let payload_len = u32::from_le_bytes(head[4..8].try_into().expect("4 bytes")) as usize;
            let mut data = vec![0u8; payload_len];
            unsafe {
                std::ptr::copy_nonoverlapping(
                    self.data().add(offset + RECORD_HEADER_LEN),
                    data.as_mut_ptr(),
                    payload_len,
                );
            }
            let u64_at = |at: usize| u64::from_le_bytes(head[at..at + 8].try_into().expect("8 bytes"));
            let record = FrameRecord {
                kind: match head[8] {
                    kind if kind == RecordKind::Audio as u8 => RecordKind::Audio,
                    kind if kind == RecordKind::AudioFormat as u8 => RecordKind::AudioFormat,
                    _ => RecordKind::Video,
                },
                display: head[9],
                keyframe: head[10] & FLAG_KEYFRAME != 0,
                codec: head[11],
                capture_us: u64_at(16),
                encode_start_us: u64_at(24),
                encode_end_us: u64_at(32),
                data,
            };
            header.read.store(read + total, Ordering::Release);
            return Some(record);
        }
        header.read.store(read, Ordering::Release);
        None
    }

    fn push(&self, record: &FrameRecord) -> Result<(), IpcError> {
        let capacity = self.capacity;
        let total = (RECORD_HEADER_LEN + record.data.len()).next_multiple_of(8);
        if total > capacity / 2 {
            return Err(IpcError::TooLarge(total));
        }
        let header = self.header();
        let mut write = header.write.load(Ordering::Relaxed);
        let read = header.read.load(Ordering::Acquire);
        let offset = (write % capacity as u64) as usize;
        let to_end = capacity - offset;
        let skip = if to_end < total { to_end } else { 0 };
        let used = (write - read) as usize;
        if used + skip + total > capacity {
            return Err(IpcError::Full(total));
        }
        let data = self.data();
        if skip > 0 {
            if skip >= RECORD_HEADER_LEN {
                let mut marker = [0u8; RECORD_HEADER_LEN];
                marker[0..4].copy_from_slice(&(skip as u32).to_le_bytes());
                marker[8] = KIND_WRAP;
                unsafe { std::ptr::copy_nonoverlapping(marker.as_ptr(), data.add(offset), RECORD_HEADER_LEN) };
            }
            write += skip as u64;
        }
        let offset = (write % capacity as u64) as usize;
        let mut head = [0u8; RECORD_HEADER_LEN];
        head[0..4].copy_from_slice(&(total as u32).to_le_bytes());
        head[4..8].copy_from_slice(&(record.data.len() as u32).to_le_bytes());
        head[8] = record.kind as u8;
        head[9] = record.display;
        head[10] = if record.keyframe { FLAG_KEYFRAME } else { 0 };
        head[11] = record.codec;
        head[16..24].copy_from_slice(&record.capture_us.to_le_bytes());
        head[24..32].copy_from_slice(&record.encode_start_us.to_le_bytes());
        head[32..40].copy_from_slice(&record.encode_end_us.to_le_bytes());
        unsafe {
            std::ptr::copy_nonoverlapping(head.as_ptr(), data.add(offset), RECORD_HEADER_LEN);
            std::ptr::copy_nonoverlapping(
                record.data.as_ptr(),
                data.add(offset + RECORD_HEADER_LEN),
                record.data.len(),
            );
        }
        header.write.store(write + total as u64, Ordering::Release);
        Ok(())
    }
}

struct Mapping {
    handle: HANDLE,
    view: MEMORY_MAPPED_VIEW_ADDRESS,
    event: HANDLE,
    memory: RingMemory,
}

// The mapping is shared memory accessed through atomics and the SPSC protocol.
unsafe impl Send for Mapping {}

impl Drop for Mapping {
    fn drop(&mut self) {
        unsafe {
            let _ = UnmapViewOfFile(self.view);
            let _ = CloseHandle(self.handle);
            let _ = CloseHandle(self.event);
        }
    }
}

/// The service's end. It creates the ring and reads records.
pub struct RingConsumer {
    mapping: Mapping,
}

impl RingConsumer {
    pub fn create(suffix: &str, capacity: usize, security: &SecurityDescriptor) -> Result<RingConsumer, IpcError> {
        let capacity = capacity & !7;
        let (name, event_name) = ring_names(suffix);
        let size = HEADER_SIZE + capacity;
        unsafe {
            let handle = CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                Some(security.attributes()),
                PAGE_READWRITE,
                (size as u64 >> 32) as u32,
                size as u32,
                &HSTRING::from(name.as_str()),
            )?;
            let view = MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, size);
            if view.Value.is_null() {
                let error = windows::core::Error::from_win32();
                let _ = CloseHandle(handle);
                return Err(error.into());
            }
            let event = CreateEventW(Some(security.attributes()), false, false, &HSTRING::from(event_name.as_str()))?;
            let memory = RingMemory::new(view.Value as *mut u8, capacity);
            memory.initialize();
            let mapping = Mapping { handle, view, event, memory };
            Ok(RingConsumer { mapping })
        }
    }

    /// Waits up to `timeout_ms` for the producer to signal new records.
    pub fn wait(&self, timeout_ms: u32) -> bool {
        unsafe { WaitForSingleObject(self.mapping.event, timeout_ms) == WAIT_OBJECT_0 }
    }

    /// Takes the next record, if any.
    pub fn pop(&mut self) -> Option<FrameRecord> {
        self.mapping.memory.pop()
    }
}

/// The agent's end. It opens the ring and writes records.
pub struct RingProducer {
    mapping: Mapping,
}

impl RingProducer {
    pub fn open(suffix: &str) -> Result<RingProducer, IpcError> {
        let (name, event_name) = ring_names(suffix);
        unsafe {
            let handle = OpenFileMappingW(FILE_MAP_ALL_ACCESS.0, false, &HSTRING::from(name.as_str()))?;
            let view = MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, 0);
            if view.Value.is_null() {
                let error = windows::core::Error::from_win32();
                let _ = CloseHandle(handle);
                return Err(error.into());
            }
            let event = OpenEventW(
                EVENT_MODIFY_STATE | SYNCHRONIZATION_SYNCHRONIZE,
                false,
                &HSTRING::from(event_name.as_str()),
            )?;
            let header = &*(view.Value as *const RingHeader);
            if header.magic.load(Ordering::Acquire) != MAGIC {
                let _ = UnmapViewOfFile(view);
                let _ = CloseHandle(handle);
                let _ = CloseHandle(event);
                return Err(IpcError::BadRing);
            }
            let capacity = header.capacity.load(Ordering::Relaxed) as usize;
            let memory = RingMemory::new(view.Value as *mut u8, capacity);
            Ok(RingProducer { mapping: Mapping { handle, view, event, memory } })
        }
    }

    /// Writes a record and wakes the service. A full ring returns
    /// [`IpcError::Full`], and the agent drops the frame and sends a keyframe next.
    pub fn push(&mut self, record: &FrameRecord) -> Result<(), IpcError> {
        self.mapping.memory.push(record)?;
        unsafe { SetEvent(self.mapping.event)? };
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use std::alloc::{Layout, alloc_zeroed, dealloc};

    use super::*;

    /// A ring in heap memory with the layout of the file mapping.
    struct HeapRing {
        layout: Layout,
        memory: RingMemory,
    }

    impl HeapRing {
        fn new(capacity: usize) -> HeapRing {
            let layout = Layout::from_size_align(HEADER_SIZE + capacity, 64).expect("valid layout");
            let base = unsafe { alloc_zeroed(layout) };
            let memory = unsafe { RingMemory::new(base, capacity) };
            memory.initialize();
            HeapRing { layout, memory }
        }
    }

    impl Drop for HeapRing {
        fn drop(&mut self) {
            unsafe { dealloc(self.memory.base, self.layout) };
        }
    }

    fn record(sequence: u64, payload_len: usize) -> FrameRecord {
        FrameRecord {
            kind: match sequence % 4 {
                0 => RecordKind::Audio,
                1 => RecordKind::AudioFormat,
                _ => RecordKind::Video,
            },
            display: (sequence % 4) as u8,
            keyframe: sequence % 5 == 0,
            codec: (sequence % 3) as u8,
            capture_us: sequence,
            encode_start_us: sequence + 1,
            encode_end_us: sequence + 2,
            data: (0..payload_len).map(|index| (sequence as usize + index) as u8).collect(),
        }
    }

    #[test]
    fn records_survive_wrap_around_with_and_without_a_marker() {
        let ring = HeapRing::new(1024);
        // Payload sizes chosen so the space left before the end is sometimes
        // large enough for a wrap marker and sometimes smaller than a header.
        let sizes = [100, 300, 17, 250, 8, 400, 0, 333, 120, 64];
        let mut wrap_markers = 0;
        let mut silent_skips = 0;
        for sequence in 0..500u64 {
            let payload_len = sizes[sequence as usize % sizes.len()];
            let expected = record(sequence, payload_len);
            let write_before = ring.memory.header().write.load(Ordering::Relaxed);
            ring.memory.push(&expected).expect("one record fits an empty ring");
            let write_after = ring.memory.header().write.load(Ordering::Relaxed);
            let total = (RECORD_HEADER_LEN + payload_len).next_multiple_of(8) as u64;
            let skipped = write_after - write_before - total;
            if skipped >= RECORD_HEADER_LEN as u64 {
                wrap_markers += 1;
            } else if skipped > 0 {
                silent_skips += 1;
            }
            assert_eq!(ring.memory.pop(), Some(expected));
            assert_eq!(ring.memory.pop(), None);
        }
        assert!(wrap_markers > 0, "no record left a wrap marker");
        assert!(silent_skips > 0, "no record skipped a gap smaller than a header");
    }

    #[test]
    fn a_full_ring_refuses_records_until_the_consumer_reads() {
        let ring = HeapRing::new(1024);
        let mut pushed = Vec::new();
        let full = loop {
            let candidate = record(pushed.len() as u64, 150);
            match ring.memory.push(&candidate) {
                Ok(()) => pushed.push(candidate),
                Err(error) => break error,
            }
        };
        assert!(matches!(full, IpcError::Full(192)));
        assert_eq!(pushed.len(), 5);

        assert_eq!(ring.memory.pop().as_ref(), Some(&pushed[0]));
        let after_read = record(pushed.len() as u64, 150);
        ring.memory.push(&after_read).expect("the read freed room for one record");
        pushed.push(after_read);

        for expected in &pushed[1..] {
            assert_eq!(ring.memory.pop().as_ref(), Some(expected));
        }
        assert_eq!(ring.memory.pop(), None);
    }

    #[test]
    fn a_record_above_half_the_ring_is_too_large() {
        let ring = HeapRing::new(1024);
        assert!(matches!(ring.memory.push(&record(0, 600)), Err(IpcError::TooLarge(640))));
        assert!(ring.memory.push(&record(1, 472)).is_ok());
    }
}
