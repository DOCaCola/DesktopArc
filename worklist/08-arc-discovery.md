# 08 arc-discovery

Local network advertising of `_desktoparc._tcp`. Design reference is [15 Local discovery](../design/15-local-discovery.md).

## Tasks

- [x] Service record with instance name, port, and the TXT keys `v`, `id`, and `os`
- [x] Advertiser on mdns-sd for Windows hosts
- [x] Restriction to a given set of interface addresses, which arc-host takes from the Private and Domain network profiles
- [x] Rename and goodbye on stop

## Later

- [ ] One-shot query browser for both clients, Phase 1 Mac client and Phase 2 Windows client
- [ ] Registration through mDNSResponder for Mac hosts, Phase 3
- [ ] Windows DNS-SD API as the alternative responder, decided in spike S15
- [ ] Fuzz target for TXT parsing
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
