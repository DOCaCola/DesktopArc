# 01 Build and dependencies

The native targets share C++20, generated protobuf types and the dependency exports in native/tools. The Mac app links the client archive through its C interface.

See [native/CMakeLists.txt](../native/CMakeLists.txt).

## Work and verification

- [ ] Run the Linux release suite and dependency audit, the Mac tests and both Windows cross builds on clean inputs in CI.
- [ ] Check pinned archives, patches, licenses and imported libraries whenever a dependency changes. Run parser fuzz tests separately.
