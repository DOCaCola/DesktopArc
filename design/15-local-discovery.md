# 15 Local discovery

DesktopArc hosts announce themselves on the local network with multicast DNS (mDNS) and DNS service discovery (DNS-SD), the open protocols that Apple ships as Bonjour. Clients on the same network show these hosts in a list of nearby computers, and the user connects without typing an address. Both clients also connect to any host by IP address or host name. Advertising is on by default on every host and can be turned off in the host settings. Windows hosts and both clients use mDNS code from the Rust core, so Windows computers need no Bonjour installation. Mac hosts register with mDNSResponder, the mDNS service built into macOS.

The research for this document was checked on 5 December 2026.

## Protocols

mDNS carries DNS queries and answers as multicast UDP on port 5353, sent to 224.0.0.251 for IPv4 and ff02::fb for IPv6, and resolves names in the `.local` domain without a DNS server. DNS-SD describes each service with three records. A PTR record lists the instances of a service type, an SRV record gives an instance's host name and port, and a TXT record holds key-value pairs. Windows 10 discovers devices over mDNS since version 1703 and resolves `.local` host names since version 1903, both through its DNS Client service. ([RFC 6762](https://www.rfc-editor.org/rfc/rfc6762), [RFC 6763](https://www.rfc-editor.org/rfc/rfc6763), [Multicast DNS](https://en.wikipedia.org/wiki/Multicast_DNS))

A query sent from a port other than 5353 marks a simple one-shot querier. Responders answer such a query by unicast to its source address and port, with TTLs of at most 10 seconds. The Windows client builds on this behavior. ([RFC 6762 section 6.7](https://www.rfc-editor.org/rfc/rfc6762#section-6.7))

```mermaid
sequenceDiagram
    participant C as Client
    participant N as Local network
    participant H as Host
    H->>N: Probe and announce the _desktoparc._tcp instance
    C->>N: PTR query for _desktoparc._tcp.local
    H->>C: PTR, SRV, TXT, A and AAAA records
    C->>H: TLS WebSocket to the SRV port, host key checked
```

## Service record

| Record | Content |
| --- | --- |
| Service type | `_desktoparc._tcp` |
| Instance name | The host's display name from the host settings, the computer name by default |
| SRV | A `.local` host name and the signaling port, TCP 40400 by default ([05](05-connectivity-and-protocol.md)). Mac hosts use the computer's own name. Windows hosts use the computer name with the suffix `-desktoparc`, such as `studio-pc-desktoparc.local`, because the DNS Client service already answers for the computer's own `.local` name with the addresses of every adapter, and the responder would detect that as a name conflict |
| A and AAAA | The addresses of every interface the host advertises on |
| TXT | The keys in the next table |

| TXT key | Value | Use in the client |
| --- | --- | --- |
| `v` | Protocol version, `1` | Marks hosts whose protocol version the client lacks and offers an update |
| `id` | The first 16 bytes of the SHA-256 hash of the host's public device key, in base32 | Matches the entry to a saved computer after its name or address changes |
| `os` | `win` or `mac` | Icon in the computer list |
| `mac` | Addresses of the host's connected Ethernet and Wi-Fi adapters, separated by commas | Wake-on-LAN while the host sleeps |

The record holds no secrets, user names, or account details. Every device on the network already sees the adapter addresses in `mac` through ARP and IPv6 neighbor discovery. With up to three adapters the TXT record stays under 100 bytes, which keeps a full answer with the SRV and address records in one packet.

## Hosts

- The setting Advertise on the local network is on by default. The tray app on Windows hosts and the DesktopArc app on Mac hosts show it, the Windows host setup turns it off with `/NOADVERTISE` ([14](14-windows-installers.md)), and organization policies control it from Phase 5.
- The host advertises while its direct-mode listener runs, because the SRV record points at the listener's port. Turning the setting off or stopping the service sends goodbye packets with a TTL of 0, which other mDNS browsers on the network act on at once. DesktopArc clients drop the host after three missed answers.
- Windows hosts advertise on interfaces whose network Windows classes as Private or Domain, the profiles that the firewall rule for TCP 40400 covers ([05](05-connectivity-and-protocol.md)). The host reads each network's category through `INetworkListManager` and follows changes, so a laptop host that joins a network in the Public profile stays silent there (open question 22 in the [README](README.md)).
- Mac hosts advertise on every active interface through mDNSResponder.
- When two computers on a network claim the same instance name, mDNS probing detects the conflict, and the later host advertises under the name with a number appended, such as `Studio PC (2)`. The host settings show the name in use.
- Address changes, sleep, and wake trigger new announcements. Spike S15 checks this for mdns-sd on Windows hosts.

## Clients

### Nearby computers

- The setting Show computers on the local network is on by default in both clients.
- The computer list has a Nearby section that lists every discovered host with its name, an icon for its operating system, and its address. Entries appear and disappear as hosts start, stop, or turn advertising off.
- A discovered host whose `id` matches a saved computer appears as that computer with its current address and a nearby marker, so the Nearby section lists only hosts the client has yet to save.
- Selecting a nearby host opens a direct-mode connection to the advertised address and port. The first connection shows the host key fingerprint for comparison with the one the host displays, and saving the computer pins the key ([06](06-security.md)).

### Manual connections

- Both clients connect to a host by IP address or host name. The user types the address into the search field of the computer list or into the Connect dialog, which the menu and the shortcut Cmd+K on the Mac client and Ctrl+K on the Windows client open.
- The address takes IPv4, IPv6, and host names, with an optional port. Examples are `192.168.1.20`, `studio-pc.local`, `workstation.example.com:40410`, and `[2001:db8::20]:40400`. Without a port the client uses TCP 40400.
- Manual connections use direct mode and work with discovery turned off. They reach hosts where multicast stops, such as across routed subnets, between VLANs, on guest Wi-Fi with client isolation, through a VPN, or through ports forwarded on a router ([05](05-connectivity-and-protocol.md)).
- The first connection runs the same fingerprint comparison as a nearby host. Saving the computer keeps the address, the pinned key, and the key profile, and the client lists recent addresses for the next connection.
- A saved computer that also advertises keeps its manual address and connects to its advertised address when the manual one fails.

Brokered sessions from Phase 2 on find LAN paths through ICE host candidates, whether discovery is on or off ([05](05-connectivity-and-protocol.md)).

### Wake-on-LAN

- Hosts report the addresses of their connected Ethernet and Wi-Fi adapters in the TXT key `mac` and in the sign-in result. Windows hosts leave out virtual switches, VPN adapters, and filter drivers, because a magic packet to them wakes nothing.
- Clients save the addresses with the computer. When a saved computer neither advertises nor accepts a connection, the client offers to wake it and sends a magic packet for each saved address as a UDP broadcast to port 9 on every local interface.
- A magic packet reaches only the host's own network segment, so waking works when the client is on the same network as the host. The host's firmware and adapter driver need Wake-on-LAN turned on.

## Implementation

The core crate `arc-discovery` builds the service record and TXT keys for every host, sends the queries of both clients, and matches answers to saved computers. Hosts answer queries and clients send them, the two roles of any mDNS deployment. Each host platform answers through one responder, the one macOS includes on Mac hosts and mdns-sd on Windows hosts.

| Component | Phase | Role |
| --- | --- | --- |
| Windows host, inside the arc-host service | 1 | mdns-sd responder |
| macOS client | 1 | One-shot queries |
| Windows client | 2 | One-shot queries |
| Mac host, inside arc-hostd | 3 | Registration with the system's mDNSResponder |

### Windows hosts

Windows hosts need a responder that answers queries for the DesktopArc service, probes for its name, and announces changes. Apple's Bonjour for Windows needs a separate installation, so DesktopArc chooses between three options without it.

| Option | Requirements | Assessment |
| --- | --- | --- |
| mdns-sd crate | None beyond the host, which contains it | Querier and responder in safe Rust with a small set of dependencies, on Windows, macOS, and Linux, IPv4 and IPv6, a daemon thread without an async runtime, probing, conflict resolution, goodbye packets, known-answer suppression, and unicast replies to one-shot queriers. Its authors tested it against Avahi, macOS `dns-sd`, and Bonjour on iOS. Its README calls it beta, and it lacks unicast responses to queries that ask for them |
| Windows DNS-SD API, `DnsServiceRegister` and `DnsServiceBrowse` in dnsapi.dll | Windows 10 or later, desktop apps | Runs on the DNS Client service's own mDNS stack and needs no socket on port 5353. A registration ends with the process that made it. Its behavior in session 0 and its reliability across Windows releases are unknown |
| DesktopArc's own responder | None | Full control, at the cost of rebuilding probing, conflict resolution, and cache handling, which mdns-sd already provides |

DesktopArc uses mdns-sd on Windows hosts, version 0.22.1 under Apache-2.0 or MIT, which depends on fastrand, flume, if-addrs, mio, socket2, and socket-pktinfo. Spike S15 tests the Windows DNS-SD API as the alternative on Windows hosts. The license of mdns-sd also lets DesktopArc fork the crate into its own repository if upstream development stops. ([mdns-sd](https://github.com/keepsimple1/mdns-sd), [mdns-sd Cargo.toml](https://raw.githubusercontent.com/keepsimple1/mdns-sd/main/Cargo.toml), [DnsServiceRegister](https://learn.microsoft.com/en-us/windows/win32/api/windns/nf-windns-dnsserviceregister), [DnsServiceBrowse](https://learn.microsoft.com/en-us/windows/win32/api/windns/nf-windns-dnsservicebrowse), [DNS_SERVICE_REGISTER_REQUEST](https://learn.microsoft.com/en-us/windows/win32/api/windns/ns-windns-dns_service_register_request))

The DNS Client service binds UDP 5353 for Windows' own name resolution, and other projects report mdns-sd sharing the port with it. A fix in NVIDIA's Personal AI Router reports that Windows refuses to send from a receive socket bound to the multicast group, and sends from a separate socket. Spike S15 confirms that mdns-sd receives and sends beside the DNS Client service on every supported Windows release. If the Windows DNS-SD API proves reliable there, Windows hosts register with the DNS Client service the way Mac hosts register with mDNSResponder, and mdns-sd leaves the product. ([dstack issue 444](https://github.com/zbynekdrlik/dstack/issues/444), [Personal AI Router pull request 70](https://github.com/NVIDIA/Personal-AI-Router/pull/70))

### Mac hosts

Every Mac already runs mDNSResponder, the mDNS service of macOS, which owns UDP 5353 and answers for all apps. arc-hostd registers the DesktopArc service with it through `DNSServiceRegister` from the `dns_sd` C API in libSystem, which `arc-discovery` calls through FFI. The Mac then runs one responder, and mDNSResponder handles probing, name conflicts, interface changes, sleep and wake, and replies to one-shot queries. The registration ends when arc-hostd exits, and `DNSServiceRefDeallocate` ends it when the user turns advertising off. ([DNSServiceRegister](https://developer.apple.com/documentation/dnssd/1804733-dnsserviceregister), [DNSServiceRefDeallocate](https://developer.apple.com/documentation/dnssd/dnsservicerefdeallocate(_:)))

### Queries

A full mDNS querier listens on port 5353 for multicast answers. On Windows that needs an inbound firewall rule, which the client's default installation per user without administrator rights cannot add ([14](14-windows-installers.md)). One-shot queries belong to the mDNS standard, every responder answers them by unicast, and both clients use them through one code path.

- The client sends one-shot PTR queries for `_desktoparc._tcp.local` from an ephemeral port on each interface, and hosts answer by unicast with the PTR, SRV, TXT, and address records. The client sends follow-up queries for any record an answer lacks.
- Windows Firewall admits unicast responses to the computer's own multicast traffic for 3 seconds by default, through the setting Allow unicast response, so the answers arrive without a rule. Spike S15 checks the Windows client with the setting on and off.
- The client queries when the computer list opens and every 5 seconds while it stays visible, and removes a host that misses three answers in a row. A host that stops advertising therefore leaves the list within 15 seconds, because its goodbye packets reach only full mDNS queriers.
- simple-dns, version 0.13.1 under MIT with bitflags as its only dependency, writes and parses the packets.

([RFC 6762 section 5.1](https://www.rfc-editor.org/rfc/rfc6762#section-5.1), [INetFwPolicy2::put_UnicastResponsesToMulticastBroadcastDisabled](https://learn.microsoft.com/en-us/windows/win32/api/netfw/nf-netfw-inetfwpolicy2-put_unicastresponsestomulticastbroadcastdisabled), [simple-dns](https://github.com/balliegojr/simple-dns))

### Local Network privacy on Macs

macOS 15 added Local Network privacy. An app needs the user's permission before it uses Bonjour or sends to an address on the local network, multicast included. macOS exempts launch daemons and processes running as root, and listening for incoming TCP connections needs no permission.

- The Mac client asks for Local Network access when it first sends a query, and it needs the same access for direct-mode connections to LAN hosts. Its Info.plist carries `NSLocalNetworkUsageDescription`, the text macOS shows in the prompt.
- arc-hostd runs as a root launch daemon, so its registration with mDNSResponder needs no prompt. The host agents leave networking to the daemon ([08](08-macos-host.md)).
- macOS tracks the permission by code signature, so the Developer ID signature keeps it across updates. From macOS 27.2 on, users add and remove apps in the Local Network list.

([TN3179 Understanding local network privacy](https://developer.apple.com/documentation/technotes/tn3179-understanding-local-network-privacy), [Local network privacy is getting better](https://eclecticlight.co/2026/10/22/local-network-privacy-is-getting-better/))

## Firewall

| Computer | Rule | Added by |
| --- | --- | --- |
| Windows host | Inbound UDP 5353 for arc-host on the Private and Domain profiles | `arc-host install` ([14](14-windows-installers.md)) |
| Mac host | No rule. mDNSResponder handles port 5353 for the system | |
| Windows and Mac clients | No rule. Answers arrive as unicast responses to the client's own queries | |

## Security and privacy

- mDNS has no authentication, and anyone on the network can advertise a computer under any name and `id`. Clients take only the address from a discovered entry, and the host key decides trust, as it does for an address the user types. A forged entry with a saved computer's `id` fails the key check in the TLS handshake and brings up the key change warning ([06](06-security.md)).
- Everyone on the network sees the computer's name, its operating system, its port, and that it runs a DesktopArc host. Windows hosts stay silent on networks in the Public profile, and the setting turns advertising off everywhere.
- arc-host parses mDNS packets from the local network inside a LocalSystem service. mdns-sd is safe Rust, `arc-discovery` gets a fuzz target for its packet and TXT parsing, and the responder moves with the WebRTC transport into the restricted process in Phase 5 ([06](06-security.md)).
- The host setup's privacy page lists local network advertising next to the broker, the relays, and update checks, with its own checkbox ([14](14-windows-installers.md)).

## Validation

Spike S15 runs before Phase 1. It tests mdns-sd beside the DNS Client service, registration through mDNSResponder, network profile changes, discovery from macOS `dns-sd` and Avahi, one-shot queries from both clients, the Local Network prompt on the Mac client, and name conflicts. [07 Roadmap and spikes](07-roadmap-and-spikes.md) lists its method and exit criteria.
