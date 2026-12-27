# 19 Broker and accounts

The broker lets clients reach hosts outside the local network. Hosts and clients sign in to an account once, the client lists the account's hosts with their presence, and the broker forwards signaling between the two sides and hands out relay credentials. Session content never passes through the broker, and every sign-in decision stays on the host ([06](06-security.md)). The broker arrives in Phase 2.

The broker is a C++ service in [native/broker](../native/broker) that anyone can run. Open question 4 asks whether DesktopArc also runs a hosted broker, and open question 13 asks whether the broker uses AGPL-3.0. The protocol in this document serves either answer.

## What users do

- On the Mac, Settings > Account shows Sign In. The client shows a short code with a QR code and a button that opens the sign-in page in the browser. The user signs in there or on a phone, checks the device name and code, and approves. The Mac then belongs to the account, and its computer list adds the account's hosts.
- On a Windows host, the setup's enrollment page or `arc-host enroll` shows the same kind of code. `arc-host enroll` runs elevated, signs with the key of the host service, and writes the device ID and the broker address to the host's configuration, and the running service connects to the broker without a restart. A silent installation takes an enrollment token from `/ENROLL=token` instead, which the account's web page creates ([14](14-windows-installers.md)).
- The computer list shows each host of the account as online or offline, when it was last seen, and the people connected to it, by name or as a number when the host keeps names to itself. Connecting to an online host works from any network.
- Settings > Network holds the broker address, the connection mode, and the proxy.
- The account's web page lists its devices and removes them. Signing out on the Mac removes the Mac from the account.

## Accounts

An account has an email address, a display name, and a password that the broker stores as an Argon2id hash. A self-hosted broker creates accounts with `arc-broker account add`, and its configuration can open registration on the sign-in page. The display name is what hosts show as the asking person for Ask to Share Screen and as the participant name ([18](18-shared-sessions.md)). Organizations, single sign-on, and passkeys follow in Phase 5.

Sign-in attempts on the web page are rate limited per address and per email address, with the same cool-down as host sign-in ([06](06-security.md)).

## Devices

Every device in an account is a client or a host with the device key it already has ([06](06-security.md)). The broker keeps a record per device.

| Field | Content |
| --- | --- |
| `device_id` | Random 128-bit ID that the broker assigns at enrollment |
| `key` | The device's P-256 public key as an uncompressed SEC1 point, which never changes for a record |
| `role` | `host` or `client` |
| `name`, `platform` | From the device, updated at each connection. The platform is `windows` or `macos` |
| `last_seen` | The end of the device's last broker connection |

A host whose key changes, after a reinstall that lost the key, enrolls as a new device, and the user removes the old record. The broker never replaces the key of a record. A client pins each host's key by its device ID, and a key that differs from the pin ends the connection with the host key warning that direct mode shows ([05](05-connectivity-and-protocol.md)). A broker that hands out a different key for a known host therefore cannot go unnoticed.

A device's identity is the fingerprint of its key, the SHA-256 of the SEC1 point, which direct mode pins as well ([06](06-security.md)). The client merges a nearby computer, a computer added by address, and a host of the account into one entry when their fingerprints match, so the computer keeps its settings and its pairing however the client reaches it.

### Enrolling a device

Enrollment follows the OAuth 2.0 device authorization grant ([RFC 8628](https://www.rfc-editor.org/rfc/rfc8628)), with the device key bound to the request.

1. The device posts its key, role, name, and platform to `/v1/device/authorize` and gets a device code, a user code such as `WDJB-MJHT`, the verification address with and without the user code, the polling interval, and the expiry after 10 minutes.
2. The device shows the user code and the full verification address as a QR code and as a link.
3. The user signs in on the verification page, which shows the device's name, role, platform, and the short form of its key fingerprint, and approves or declines.
4. The device polls `/v1/device/token` with the device code and a signature over it from its device key, every 5 seconds. The answers are pending, slow down, declined, expired, or the device ID with the account's email address and display name.

The signature at polling keeps a device code that leaks from adding another key, since the key is fixed in step 1. An enrollment token from the account's web page replaces steps 2 to 4 for silent host installations. It is valid for 24 hours and for one device, and the host posts it with its key to `/v1/device/enroll`.

## Broker connection

Every enrolled device keeps a TLS WebSocket to `/v1/connect` while it runs. Hosts keep it open all the time for presence and incoming sessions, and clients while their app runs. Messages are JSON objects with a `type` field, like the direct-mode signals ([05](05-connectivity-and-protocol.md)).

### Authentication

1. The broker sends `challenge` with a random 32-byte nonce.
2. The device answers `authenticate` with its public key as an uncompressed SEC1 point in base64, the format of keys in every broker message, its name, its platform, the protocol major version, and a signature over the context `DesktopArc broker v1`, the broker's origin, and the nonce.
3. The broker answers `welcome` with the device ID, the account's email address and display name, and the relay settings, or `unknown_device` when no record has the key, after which the device enrolls again.

Binding the origin keeps a hostile broker from replaying a device's answer to another broker. The broker closes connections that do not authenticate within 10 seconds. Hosts send a WebSocket ping every 25 seconds and reconnect with backoff from 1 to 60 seconds, so presence follows within a minute of a network change.

### Reconnecting

Sessions run on their ICE paths when a broker connection drops, but they still need signaling for renegotiations, such as a changed display or a client that joins a shared session. The broker therefore keeps a session for 2 minutes after one side's connection drops and holds up to 64 signals for that side. A device that connects again sends `resume` with its session IDs after `welcome` and receives the held signals. A session whose side does not return within 2 minutes ends, and the other side gets `session_ended`.

### Presence

A client gets `hosts` with every host of the account after `welcome` and `host_changed` for each later change.

| Field | Content |
| --- | --- |
| `device_id`, `name`, `platform` | From the host's record |
| `key` | The host's public key in base64 |
| `online` | Whether the host's broker connection is open |
| `last_seen` | When the host's last connection ended, for offline hosts |
| `users` | The names of the people in the host's session, empty when the host keeps them to itself |
| `user_count` | The number of people in the host's session |

A host reports its session's people with `presence` whenever its participant list changes and an empty list when the session ends. A host setting, on by default, includes the names. With it off the host reports only their number, so people who share an account do not see who works on which computer. A removed host disappears with `host_removed`.

### Sessions

A client starts a session with `connect` and the host's device ID. The broker checks that the host belongs to the client's account and is online, picks a random session ID, and sends `incoming` to the host with the session ID and the client's device ID, key, name, and account display name, and the client gets `session` with the session ID. Both messages carry fresh relay credentials, which replace those from `welcome` for the session, so a host whose broker connection has lasted longer than their 24 hours still gets valid ones. In Phase 2 an account holds only its own devices, so `incoming` only reaches hosts of the client's own account. Otherwise the client gets `connect_failed` with one of these reasons.

| Reason | Sent when |
| --- | --- |
| `offline` | The host has no broker connection |
| `unknown_host` | No host of the client's account has the device ID |
| `rate_limited` | The client device or its account opened too many sessions, with the seconds until the next try |
| `version` | The host's protocol major version differs from the client's, with the side to update |

A host that serves another client and does not let others join answers with the `busy` bye of direct mode ([05](05-connectivity-and-protocol.md)).

After that, both sides wrap direct-mode signals in `signal` messages with the session ID, and the broker forwards them unchanged. The client's `hello` carries the same key that the broker named in `incoming`, and the host ends a session where they differ. The host checks the client's signatures over its descriptions with that key, and the client checks the host's with the key from `hosts`, so the broker cannot take part in the DTLS handshake ([06](06-security.md)).

Brokered sessions add one direct-mode signal. `candidate` carries one ICE candidate line or the end of candidates, so each side sends its offer or answer right away and its server-reflexive, port-mapped, and relayed candidates as it finds them ([05](05-connectivity-and-protocol.md)). A `bye` ends the session as in direct mode, and the broker forgets the session ID after the bye or when either side's broker connection drops.

Several clients can open sessions to the same host at once for a shared session ([18](18-shared-sessions.md)). Each has its own session ID, and the host runs each one as it runs a direct-mode connection.

Signals through the broker carry no address of the client, so the host rate-limits the sign-ins of brokered sessions by the client key from `incoming` ([06](06-security.md)). The broker allows each client device 10 `connect` requests per minute and each account 30, so one account cannot flood a host with sessions.

### Connection modes

| Mode | Candidates each side uses |
| --- | --- |
| Automatic | Host, server-reflexive, port-mapped, and relayed |
| Direct only | Host, server-reflexive, and port-mapped |
| Relay only | Relayed |

The client's mode is a setting in Settings > Network, and the client sends it in `connect`. The host follows it for the session and adds its own setting, so a host set to relay only never offers its addresses.

## Relays

The broker hands out credentials for coturn's shared-secret scheme. The user name is the expiry time in Unix seconds and the device ID, joined by a colon, and the password is the base64 HMAC-SHA1 of the user name under the secret that the broker and coturn share. Credentials stay valid for 24 hours, because coturn checks them again on every allocation refresh and sessions can last a working day.

The relay settings in `welcome` and `session` list STUN and TURN addresses such as `stun:turn.example.com:3478`, `turn:turn.example.com:3478?transport=udp`, `turn:turn.example.com:3478?transport=tcp`, and `turns:turn.example.com:443?transport=tcp`, with the user name and password. A broker without relays sends an empty list, and sessions then connect only where a direct path exists.

## Proxies

Clients and hosts reach the broker and TURN over TLS through an HTTP proxy when one is set ([05](05-connectivity-and-protocol.md)). They open an HTTP CONNECT tunnel to the target and run TLS inside it.

- The Mac client asks the system proxy settings which proxy reaches the broker, running a PAC file from the settings or from WPAD where one is set, and asks again when the settings change. TURN over TCP and TLS takes the same proxy. Settings > Network offers a proxy URL such as `http://proxy.example.com:8080` that replaces it. A proxy that asks for a user name and password gets the ones in the URL.
- Windows hosts run as a service that does not see the signed-in user's proxy settings. They use the WinHTTP proxy settings, find a proxy through WPAD with `WinHttpGetProxyForUrl`, and take a proxy URL in their configuration.
- UDP never goes through the proxy. A network that sends everything through a proxy reaches the host over TURN on TLS.

## Running a broker

`arc-broker` is one binary with a TOML configuration and an SQLite database.

| Setting | Content |
| --- | --- |
| `listen` | Address and port, such as `0.0.0.0:443` |
| `public_url` | The address devices use, such as `https://broker.example.com`, which is also the origin in the challenge |
| `tls` | Certificate and key files, or none behind a TLS front end |
| `database` | Path of the SQLite file |
| `registration` | `closed` or `open` |
| `trusted_proxies` | Addresses of reverse proxies whose `X-Forwarded-For` names the client for sign-in rate limits |
| `relays` | STUN and TURN addresses and the shared secret |

Devices check the broker's certificate against the system's trusted roots. A self-hosted broker on a local network without a public certificate can use a self-signed one, and the broker address then carries the certificate's SHA-256 fingerprint, as in `https://broker.example.com/#sha256=…`, which the broker prints at start. The fingerprint pins the certificate in place of the system's roots.

`arc-broker account add` creates an account and asks for its password without showing it, `arc-broker account list` lists accounts and their devices, and `arc-broker device remove` removes a device. The command records the removal in the database, and a running broker applies it within 5 seconds like a removal on the web page. A container image follows with the first release.

## Security

- The broker sees which devices belong to which account, when they are online, the names of the people in host sessions that share them, and the session descriptions with their candidates, which contain the devices' addresses. It never sees passwords for hosts, keys, or session content.
- A compromised broker can refuse service and show false presence. It cannot sign in to a host, because the host still asks for its own sign-in ([06](06-security.md)), and it cannot read sessions, because the device keys sign the DTLS fingerprints.
- Removing a device on the web page closes its broker connection and refuses its key from then on.
- The broker refuses form posts whose `Origin` header names another site, which stops cross-site request forgery of every form, sign-in included. Its cookie is also `SameSite=Lax`.
- The broker keeps no logs of signaling content. It logs connections, enrollments, and session starts and ends with device IDs for the account's activity log ([06](06-security.md)).
