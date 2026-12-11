// SPDX-License-Identifier: MPL-2.0

//! Generates the Swift bindings of arc-client, for example with
//! `cargo run -p uniffi-bindgen -- generate --library <libarc_client> --language swift --out-dir <dir>`.

fn main() {
    uniffi::uniffi_bindgen_main()
}
