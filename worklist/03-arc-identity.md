# 03 arc-identity

Device keys behind a key store interface, fingerprints, DTLS fingerprint signatures, and the TLS certificate for direct mode. Design reference is [06 Security](../design/06-security.md).

## Tasks

- [x] `DeviceKey` trait with ECDSA P-256 signing and the public key
- [x] Software key implementation for key stores that hold the key material, such as DPAPI
- [x] SHA-256 fingerprint with a display form for comparison and the 16-byte base32 short ID for the mDNS TXT record
- [x] Signatures over the DTLS fingerprint with a domain separation prefix, and verification
- [x] Challenge signatures for paired-device sign-in
- [x] Self-signed TLS certificate whose key is the device key, through an rcgen remote key pair, and a rustls signing key that signs with the device key

## Later

- [ ] Tests with known vectors
- [x] macOS client key store with the Secure Enclave, through `PlatformKey` in the client core. Tested against the Windows host up to the paired-device sign-in, which needs the user to pair the new key
- [ ] Mac host key store, Phase 3
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
