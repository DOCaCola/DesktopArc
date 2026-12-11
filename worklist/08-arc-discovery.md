# 08 arc-discovery

Local network advertising of `_desktoparc._tcp`. Design reference is [15 Local discovery](../design/15-local-discovery.md).

## Tasks

- [x] Service record with instance name, port, and the TXT keys `v`, `id`, `os`, and `mac`
- [x] Advertiser on mdns-sd for Windows hosts
- [x] Restriction to a given set of interface addresses, which arc-host takes from the Private and Domain network profiles
- [x] Rename and goodbye on stop
- [x] Wake-on-LAN magic packets through `wake`, sent as a UDP broadcast to port 9 on every IPv4 interface with a broadcast address. Tested from the Mac with a listener on port 9, which received one 102-byte packet on each interface

## Later

- [x] One-shot query browser `OneShotBrowser` on simple-dns, with follow-up queries for missing records, addresses on the client's own subnets first, and hosts dropped after three missed rounds. Found the Windows host from the same computer
- [x] SRV host name with the suffix `-desktoparc`, apart from the computer's own `.local` name that the Windows DNS Client service answers for, and name changes after conflicts in the host log
- [x] The advertiser behind the feature `advertiser`, so clients link without mdns-sd
- [ ] Test the browser from the Mac client and against a Mac host
- [ ] Registration through mDNSResponder for Mac hosts, Phase 3
- [ ] Windows DNS-SD API as the alternative responder, decided in spike S15
- [ ] Fuzz target for TXT parsing
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
