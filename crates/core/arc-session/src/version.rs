// SPDX-License-Identifier: MPL-2.0

use arc_proto::v1::{ErrorCode, ErrorReport};

/// Checks the peer's protocol version. A different major version ends the
/// session with a report that names the side with the older version, which
/// is the side to update.
pub fn check(peer_major: u32, peer_minor: u32) -> Result<(), ErrorReport> {
    if peer_major == arc_proto::PROTOCOL_MAJOR {
        return Ok(());
    }
    let update_side = if peer_major < arc_proto::PROTOCOL_MAJOR { "client" } else { "host" };
    Err(ErrorReport {
        code: ErrorCode::VersionMismatch as i32,
        message: format!(
            "protocol {peer_major}.{peer_minor} does not match the host's {}.{}",
            arc_proto::PROTOCOL_MAJOR,
            arc_proto::PROTOCOL_MINOR
        ),
        update_side: update_side.to_string(),
        displays: Vec::new(),
    })
}
