// SPDX-License-Identifier: MPL-2.0

//! The C callback that receives video, declared in `include/arc_client.h`.
//!
//! Access units go to the client without a copy through UniFFI. The session
//! thread calls the callback while it holds its session's sink lock, so once
//! `arc_client_set_video_sink` returns, the previous sink receives no more
//! frames. The registry lock only covers finding a session's sink, so a
//! slow sink delays no other session. The callback must not call
//! `arc_client_set_video_sink` itself.

use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::{Arc, LazyLock, Mutex, PoisonError};

/// Receives one access unit in Annex B for H.264, `codec` 1, and HEVC,
/// `codec` 2, or one temporal unit of OBUs with their sizes for AV1,
/// `codec` 3. `capture_us` is the host's capture time in microseconds.
/// `data` is valid only during the call.
pub type VideoCallback = unsafe extern "C" fn(
    context: *mut c_void,
    display: u32,
    codec: u32,
    keyframe: bool,
    capture_us: u64,
    data: *const u8,
    len: usize,
);

struct Sink {
    callback: VideoCallback,
    context: *mut c_void,
}

// The client hands over the context for use on the session thread when it registers the sink.
unsafe impl Send for Sink {}

/// The sink of one session, locked for each call of its callback.
type SessionSink = Arc<Mutex<Option<Sink>>>;

static SINKS: LazyLock<Mutex<HashMap<u64, SessionSink>>> = LazyLock::new(|| Mutex::new(HashMap::new()));

/// Sets the video sink of a session, or removes it when `callback` is null.
/// A session removes its sink when it closes, before it reports the closed state.
#[unsafe(no_mangle)]
pub extern "C" fn arc_client_set_video_sink(session_id: u64, callback: Option<VideoCallback>, context: *mut c_void) {
    let session_sink = {
        let mut sinks = SINKS.lock().unwrap_or_else(PoisonError::into_inner);
        match callback {
            Some(_) => sinks.entry(session_id).or_default().clone(),
            None => match sinks.remove(&session_id) {
                Some(session_sink) => session_sink,
                None => return,
            },
        }
    };
    // Waits for a call of the previous sink to end.
    *session_sink.lock().unwrap_or_else(PoisonError::into_inner) = callback.map(|callback| Sink { callback, context });
}

/// One access unit for the sink.
pub(crate) struct Frame<'a> {
    pub display: u32,
    /// Value of the protocol's `Codec` enum.
    pub codec: u32,
    pub keyframe: bool,
    pub capture_us: u64,
    pub data: &'a [u8],
}

pub(crate) fn deliver(session_id: u64, frame: Frame<'_>) {
    let Some(session_sink) = SINKS.lock().unwrap_or_else(PoisonError::into_inner).get(&session_id).cloned() else {
        return;
    };
    let sink = session_sink.lock().unwrap_or_else(PoisonError::into_inner);
    if let Some(sink) = sink.as_ref() {
        // The client promised that the callback and its context stay valid until it removes the sink.
        unsafe {
            (sink.callback)(
                sink.context,
                frame.display,
                frame.codec,
                frame.keyframe,
                frame.capture_us,
                frame.data.as_ptr(),
                frame.data.len(),
            )
        }
    }
}

pub(crate) fn remove_sink(session_id: u64) {
    arc_client_set_video_sink(session_id, None, std::ptr::null_mut());
}
