// SPDX-License-Identifier: MPL-2.0

// Compiles the shared Protocol Buffers schema. protox parses the schema in
// Rust, so building DesktopArc needs no protoc installation.

fn main() {
    let schema = "proto/desktoparc.proto";
    println!("cargo:rerun-if-changed={schema}");
    let descriptors = protox::compile([schema], ["proto"]).expect("the DesktopArc schema to compile");
    prost_build::Config::new().compile_fds(descriptors).expect("Rust code to be generated from the DesktopArc schema");
}
