# 15 Local discovery

DesktopArc hosts announce themselves on the local network with multicast DNS (mDNS) and DNS service discovery (DNS-SD), the open protocols that Apple ships as Bonjour. Clients on the same network show these hosts in a list of nearby computers, and the user connects without typing an address. Both clients also connect to any host by IP address or host name. Advertising is on by default on every host and can be turned off in the host settings. Windows hosts register with the DNS Client service and Mac hosts with mDNSResponder. Clients search through the same system services.

## Protocols

mDNS carries DNS queries and answers as multicast UDP on port 5353, sent to 224.0.0.251 for IPv4 and ff02::fb for IPv6, and resolves names in the `.local` domain without a DNS server. DNS-SD describes each service with three records. A PTR record lists the instances of a service type, an SRV record gives an instance's host name and port, and a TXT record holds key-value pairs. Windows 10 discovers devices over mDNS since version 1703 and resolves `.local` host names since version 1903, both through its DNS Client service. ([RFC 6762](https://www.rfc-editor.org/rfc/rfc6762), [RFC 6763](https://www.rfc-editor.org/rfc/rfc6763), [Multicast DNS](https://en.wikipedia.org/wiki/Multicast_DNS))

Clients ask the operating system to browse for the service type. The system sends the queries for all programs, keeps the answers for as long as their records are valid and reports each host that appears, changes or leaves. ([RFC 6762 section 5.2](https://www.rfc-editor.org/rfc/rfc6762#section-5.2))

```mermaid
sequenceDiagram
    participant C as Client
    participant S as mDNS service of the client's system
    participant H as Host
    H->>S: Probe and announce the _desktoparc._tcp instance
    C->>S: Browse for _desktoparc._tcp
    S->>H: PTR, SRV, TXT, A and AAAA queries
    H->>S: Records
    S->>C: Host with its port, attributes and addresses
    C->>H: TLS WebSocket to the SRV port, host key checked
    H->>S: Goodbye when advertising stops
    S->>C: Host removed
```

## Service record

| Record | Content |
| --- | --- |
| Service type | `_desktoparc._tcp` |
| Instance name | The host's display name from the host settings, the computer name by default |
| SRV | The computer’s own DNS host name under `.local.` and the signaling port, TCP 40400 by default ([05](05-connectivity-and-protocol.md)) |
| A and AAAA | Addresses returned by the system responder for the SRV target |
| TXT | The keys in the next table |

| TXT key | Value | Use in the client |
| --- | --- | --- |
| `v` | Protocol major version, `2` | Marks hosts whose protocol version the client lacks and offers an update |
| `id` | The first 16 bytes of the SHA-256 hash of the host's public device key, in base32 | Matches the entry to a saved computer after its name or address changes |
| `os` | `win` or `mac` | Icon in the computer list |
| `mac` | Addresses of the host's connected Ethernet and Wi-Fi adapters, separated by commas | Wake-on-LAN while the host sleeps |

The record holds no secrets, user names, or account details. Every device on the network already sees the adapter addresses in `mac` through ARP and IPv6 neighbor discovery. With up to three adapters the TXT record stays under 100 bytes, which keeps a full answer with the SRV and address records in one packet.

## Hosts

- The setting Advertise on the local network is on by default. The tray app on Windows hosts and the DesktopArc app on Mac hosts show it, the Windows host setup turns it off with `/NOADVERTISE` ([14](14-windows-installers.md)), and organization policies control it from Phase 5.
- The host advertises while its direct-mode listener runs, because the SRV record points at the listener's port. Turning the setting off or stopping the service sends goodbye packets with a TTL of 0, which remove the host from the lists of clients at once. A host that loses power or its network leaves the lists when its address records expire, usually within two minutes.
- Windows hosts advertise on interfaces whose network Windows classes as Private or Domain, the profiles that the firewall rule for TCP 40400 covers ([05](05-connectivity-and-protocol.md)). The host reads each network's category through `INetworkListManager` and follows changes, so a laptop host that joins a network in the Public profile stays silent there (open question 22 in the [README](README.md)).
- Mac hosts advertise on every active interface through mDNSResponder.
- When two computers on a network claim the same instance name, mDNS probing detects the conflict, and the later host advertises under the name with a number appended, such as `Studio PC (2)`. The host settings show the name in use.
- Address changes, sleep and wake require fresh announcements. Check these transitions on each host platform.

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

DesktopArc builds the service records and leaves the mDNS packets to the operating system. Hosts register their service with it, and clients browse through it.

### Windows hosts

The host enumerates Private and Domain networks, then calls [DnsServiceRegister](https://learn.microsoft.com/en-us/windows/win32/api/windns/nf-windns-dnsserviceregister) once per eligible interface. Each [registration request](https://learn.microsoft.com/en-us/windows/win32/api/windns/ns-windns-dns_service_register_request) names a specific nonzero interface index and supplies its preferred IPv4 and IPv6 addresses when available. It uses the computer's DNS host name plus `.local.` as the SRV target. The Windows DNS Client can publish a service pointing at a different name without answering address queries for that name. Changing the display name changes only the instance label.

The service checks for network, address and adapter changes every five seconds and replaces affected registrations. It retains each request and instance through the asynchronous completion callback. On shutdown it calls [DnsServiceDeRegister](https://learn.microsoft.com/en-us/windows/win32/api/windns/nf-windns-dnsservicederegister) and waits up to two seconds for removals.

The system also resolves the computer name independently of DesktopArc. Scoping a service registration to an interface does not guarantee that the system returns only that interface's addresses. Check the addresses received on a second computer, including when a VPN or Public network is active. Windows needs no Apple Bonjour installation.

### Mac hosts

Every Mac already runs mDNSResponder, the mDNS service of macOS, which owns UDP 5353 and answers for all apps. arc-hostd registers the DesktopArc service with it through `DNSServiceRegister` from the `dns_sd` C API in libSystem. The Mac then runs one responder, and mDNSResponder handles probing, name conflicts, interface changes, sleep and wake, and replies to queries. The registration ends when arc-hostd exits, and `DNSServiceRefDeallocate` ends it when the user turns advertising off. ([DNSServiceRegister](https://developer.apple.com/documentation/dnssd/1804733-dnsserviceregister), [DNSServiceRefDeallocate](https://developer.apple.com/documentation/dnssd/dnsservicerefdeallocate(_:)))

### Clients

The [Mac client](../native/client/nearby_system.cpp) browses with `DNSServiceBrowse` while the computer list is visible. For each instance it keeps a query for the SRV and TXT records and one for the addresses of the SRV target open, so changes arrive without another search. A host enters the list once it has a port, its attributes and an address. The Windows client uses [DnsServiceBrowse](https://learn.microsoft.com/en-us/windows/win32/api/windns/nf-windns-dnsservicebrowse) in the same way.

Clients send no mDNS queries from their own sockets. Every program that listens on port 5353 receives a multicast query, and to a network filter each new source port is a new connection for every one of them. A search that opens sockets every few seconds can make such a filter delay all traffic of the computer, including a running session.

If the system blocks the search, users can still connect by saved or manual address.

### Local Network privacy on Macs

macOS 15 added Local Network privacy. An app needs the user's permission before it uses Bonjour or sends to an address on the local network, multicast included. macOS exempts launch daemons and processes running as root, and listening for incoming TCP connections needs no permission.

- The Mac client asks for Local Network access when it first browses, and it needs the same access for direct-mode connections to LAN hosts. Its Info.plist lists the service type under `NSBonjourServices` and carries `NSLocalNetworkUsageDescription`, the text macOS shows in the prompt.
- arc-hostd runs as a root launch daemon, so its registration with mDNSResponder needs no prompt. The host agents leave networking to the daemon ([08](08-macos-host.md)).
- macOS tracks the permission by code signature, so the Developer ID signature keeps it across updates. From macOS 27.2 on, users add and remove apps in the Local Network list.

([TN3179 Understanding local network privacy](https://developer.apple.com/documentation/technotes/tn3179-understanding-local-network-privacy), [Local network privacy is getting better](https://eclecticlight.co/2026/10/22/local-network-privacy-is-getting-better/))

## Firewall

| Computer | Rule | Added by |
| --- | --- | --- |
| Windows host | The system DNS Client handles UDP 5353. The host installer removes the old application rule for that port. | Windows |
| Mac host | No rule. mDNSResponder handles port 5353 for the system | |
| Windows and Mac clients | No rule. The mDNS service of the system receives the answers | |

## Security and privacy

- mDNS has no authentication, and anyone on the network can advertise a computer under any name and `id`. Clients take only the address from a discovered entry, and the host key decides trust, as it does for an address the user types. A forged entry with a saved computer's `id` fails the key check in the TLS handshake and brings up the key change warning ([06](06-security.md)).
- Everyone on the network sees the computer's name, its operating system, its port, and that it runs a DesktopArc host. Windows hosts stay silent on networks in the Public profile, and the setting turns advertising off everywhere.
- The operating system parses the mDNS packets. Clients treat the contents of the SRV and TXT records as untrusted input. Test malformed names and truncated records.
- The host setup's privacy page lists local network advertising next to the broker, the relays, and update checks, with its own checkbox ([14](14-windows-installers.md)).

## Validation

Test each client against both host platforms. Include Windows without third-party responders, multiple interfaces, name conflicts, network profile changes, address changes, macOS Local Network permission, a blocked multicast path, and removal on shutdown. Confirm separately that saved and manual connections work with advertising disabled.
