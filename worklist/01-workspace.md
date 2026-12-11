# 01 Cargo workspace and toolchain

Design references are [04 Architecture](../design/04-architecture.md) for the repository layout and [09 Languages](../design/09-languages.md) for Rust 2024.

## Tasks

- [x] Workspace `Cargo.toml` with every host crate as a member and shared dependency versions
- [x] `rust-toolchain.toml` that pins a stable toolchain with the 2024 edition
- [x] MPL 2.0 `LICENSE` file at the repository root
- [x] Release profile with LTO and debug symbols kept in separate PDB files
- [x] `rustfmt.toml` with 120 columns, the width the code is written in

## Later

- [x] Build the workspace for x86_64-pc-windows-msvc and fix compile errors
- [ ] CI workflow for build, clippy, tests, and fuzz targets
- [ ] Update dependency versions after the first build, since the code targets the versions named in the workspace file

## Changes from the first build

- `opus` moved from 0.3 to 0.4. Version 0.3 builds libopus through `audiopus_sys` 0.2.2, whose CMake files CMake 4 refuses. Version 0.4 builds on the maintained `opusic-sys`.
- `rustls` and `tokio-rustls` use the aws-lc-rs provider with post-quantum key exchange preferred. rustls 0.23.48 deprecates its ring provider for lacking post-quantum algorithms. The `aws_lc_rs` feature uses prebuilt NASM objects, so x64 Windows builds need no NASM.
- The `windows` features gained `Win32_System_IO`, which `ConnectNamedPipe` needs.
- Every crate inherits `repository` from the workspace.
