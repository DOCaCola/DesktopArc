// SPDX-License-Identifier: MPL-2.0

//! Keeps the COM entry points out of the import library, which is how the
//! linker expects COM servers to export them.

fn main() {
    let manifest = std::env::var("CARGO_MANIFEST_DIR").expect("cargo sets CARGO_MANIFEST_DIR");
    println!("cargo:rerun-if-changed=exports.def");
    println!("cargo:rustc-cdylib-link-arg=/DEF:{manifest}/exports.def");
}
