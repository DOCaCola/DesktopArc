// SPDX-License-Identifier: MPL-2.0

//! Line endings. Windows uses CRLF, macOS and the wire format use LF.

/// Converts any line endings to LF, the form text travels in.
pub fn to_wire(text: &str) -> String {
    text.replace("\r\n", "\n").replace('\r', "\n")
}

/// Converts wire text to CRLF for the Windows clipboard.
pub fn to_crlf(text: &str) -> String {
    to_wire(text).replace('\n', "\r\n")
}
