// SPDX-License-Identifier: MPL-2.0

//! The version of this DesktopArc build and the commit it was built from.

/// The workspace version and the commit, for example `0.1.0 (eaddb2f)`.
/// A build from a working tree whose tracked files differ from the commit
/// says `0.1.0 (eaddb2f, modified)`.
pub const VERSION: &str = concat!(env!("CARGO_PKG_VERSION"), " (", env!("ARC_BUILD_COMMIT"), ")");
