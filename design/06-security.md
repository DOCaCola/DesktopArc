# 06 Security

A remote desktop host hands full control of a computer to whoever authenticates. The Windows host runs with LocalSystem rights and the Mac host with root rights. The design treats the network, the broker, and the relays as untrusted for confidentiality and keeps every sign-in decision on the host.

## Assets and threats

| Asset | Threat | Primary control |
| --- | --- | --- |
| Control of the host | Network attacker, stolen credentials, brute force | Host-side sign-in, rate limiting, device keys |
| Session content | Eavesdropping relay or broker | DTLS-SRTP with fingerprints signed by device keys |
| Host integrity | Malformed network messages | Bounded parsing, fuzz targets and separation of service policy from network processing |
| Display availability on Windows hosts | Local process reconfiguring VDD | Detection and restore, settings directory permissions, upstream fix |
| Privacy permissions on Mac hosts | Another process borrowing DesktopArc's Screen Recording or Accessibility grants | Hardened runtime, library validation, signature checks on every IPC connection |
| People receiving support | Remote support scams | View-only default, visible session indicator, explicit approval before control |
| Update channel | Tampered updates | Signed update manifests |
| Host list on clients | Forged local network advertisements | Pinned host keys and the fingerprint comparison on first use ([15](15-local-discovery.md)) |

## Device identity

Every host and every client device generates an ECDSA P-256 key pair on first start.

| Platform | Key storage |
| --- | --- |
| Windows host | Microsoft Platform Crypto Provider when a TPM 2.0 exists, which supports P-256, and DPAPI in machine scope otherwise |
| Windows client | The same providers in user scope |
| macOS client | Secure Enclave, which supports P-256, with the key's data representation kept in the Keychain |
| macOS host | System keychain. Spike S9 checks whether the root daemon can use a Secure Enclave key |

For each session both peers sign their DTLS certificate fingerprint with the device key and send the signature alongside the SDP. Each peer checks the signature against the key it knows for the other side.

- Direct mode uses trust on first use with a fingerprint comparison, or a launch link that pins the host key.
- Hosts found through local network discovery go through the same checks. mDNS advertisements carry no authentication, and a discovered entry only supplies an address ([15](15-local-discovery.md)).
- Brokered mode registers device public keys with the account. The client warns when a known host's key changes.

## Sign-in on the host

Every session signs in on the host after the encrypted channel opens and before any media flows. The host accepts three methods.

| Method | Use |
| --- | --- |
| Host account credentials | Default. Windows hosts verify them with `LogonUser` and Mac hosts through Open Directory, both over the encrypted control channel, and both refuse accounts with empty passwords |
| Paired device | A client device the host owner approved earlier, proven by a signature over a host challenge, optionally with a PIN |
| Attended approval | The person signed in at the host approves the request in a dialog. Support links start view-only, and a direct request gets the access the person allows |

Failed attempts are rate limited per client key and per source address, and repeated failures lock the method for a cool-down period.

### Asking the person at the host

A client without an account on the host can ask the person signed in there to allow the session, for example to help a family member. The client's sign-in sheet offers it as Ask to Share Screen when the host's hello lists attended approval.

- The request names the asking person, as their client account names them, and asks either to control the host or only to watch it. The host shows a dialog on the console session's desktop with that name, the client's device name from its hello, the short form of the client's key fingerprint, and what the request asks for.
- The person allows or declines. A request for control can also be allowed for watching only. The session gets the controller role or the viewer role, never the owner role, and the method never pairs the device.
- The dialog closes after 60 seconds without an answer, which the client gets as a request that was not answered. The host shows one request at a time and turns others away as busy while one is open. The clients of a shared session ([18](18-shared-sessions.md)) share that one dialog, so a client that asks while the request of another client is open gets the busy answer and asks again later. Clients get a decline, an unanswered request, and a busy answer as separate sign-in failures, so they can word each one.
- No one signed in at the console, or a locked console, ends the request with its own failure, no one present, since there is no one to ask.
- On a Windows host the arc-user helper shows the request as a task dialog on the signed-in user's desktop, on top of other windows, with Decline as the default button and the seconds left in its footer. Escape and the close button decline. The dialog takes focus when it appears, so its buttons accept clicks and keys only after one second, and a key the person was typing in another window cannot answer it. The asking name and the device name come from the client, so the dialog shows each on one line with at most 64 characters. An allowed session signs in as the user of the console session, and the host reads the lock state and that user from the console session's information.
- A decline and an unanswered request count toward the rate limit, so a client cannot keep bringing up the dialog. A busy answer does not count, since the client brought up no dialog. The audit log records each request with the asking name, the device, and the answer.
- The method is a host setting, on by default, because the person at the host decides each request. A resumed session needs no new approval, since the resume token carries the role.

A failed sign-in tells the client why it failed, without revealing anything about the host's accounts. Wrong passwords, unknown user names, and locked, disabled, or restricted accounts all get the same answer, wrong credentials, because the operating system reports these account states whatever the password. An expired password or one that has to be changed first gets its own answer, because Windows reports it only after the password checked out. The other answers are an empty password, too many attempts with the time until the method unlocks, a disabled sign-in method, a device without a pairing or with a failed proof, an expired resume token, and an error on the host. The host log keeps the operating system's detail.

On a Windows host, the network process terminates DTLS and decrypts both host account and console sign-in passwords. It passes them to the service over the local worker pipe. The network process is therefore trusted with both passwords. Keeping both secret from that process would require a separate client-to-service protection layer.

The Windows service and network process clear their password fields and the control and IPC buffers they own after use. This does not guarantee erasure of internal copies made by DTLS, SCTP, protobuf or other libraries.

### Signing in at the host's sign-in screen

A session that reaches a Windows host at its sign-in screen or lock screen can sign an account in there without typing the password into the remote desktop. The client sends the account and its password, and a DesktopArc credential provider on the host submits them the way a person at the console would.

- The credential provider is a user-mode COM DLL, `arc_credprov.dll`, that LogonUI loads at the sign-in and lock screens. `arc-host install --console-sign-in` registers it. An update without the option keeps the registration, and `--no-console-sign-in` removes it. The host's hello offers the feature only when the provider is registered and the service has opened its listener.
- The provider shows no tile of its own. It connects to the service over a pipe that admits SYSTEM only, the account of both LogonUI and the service, and names the Windows session of its LogonUI process. The service claims the first pipe instance, rejects remote pipe clients and checks the reported session against the session Windows identifies for that connection.
- The client that owns input sends `ConsoleSignIn` with a user name and a password, over the encrypted control channel like a host account sign-in. Viewers and clients without input get refused. The Mac client asks for both in a sheet and fills in the computer's user name and its password from the Keychain when one is saved. Names follow the host's account sign-in, where `DOMAIN\name` names a domain, `name@domain` is a user principal name, a plain name is a local account, and a Microsoft account is `MicrosoftAccount\` followed by its email address.
- The service passes the account to the provider of the console's Windows session. Without one, neither screen shows, and the client hears so. One request runs at a time across the host. A second request gets a busy response. Disconnecting after submission leaves the slot occupied until the result or the deadline. The service records the result and delivers it only if the original connection still exists.
- The provider offers one credential that signs in on its own, packed for the Negotiate package as an interactive logon at the sign-in screen or as an unlock at the lock screen. LogonUI submits it and reports the result, which goes back to the client in `ConsoleSignInResult` with Windows' reason when it failed. The service allows 5 seconds for the initial ready message and 5 seconds for a write. The overall request deadline is 60 seconds. A timeout closes the provider connection so a late reply cannot answer the next request.
- Windows checks the password and applies its own account lockout policy, so the host's sign-in rate limit does not count these attempts. The session already signed in with one of the three methods, and only a client that owns input could type the password into the sign-in screen anyway.
- The audit log records each request with the device and the account name, and each result.
- The service clears its JSON write buffer on completion or failure. It retains only requester and account metadata while waiting for the result. Neither the service nor the provider persists the password.
- A failure inside LogonUI could keep people from signing in at the console, so the provider passes no exception into LogonUI, ends its pipe thread on every wait when LogonUI releases it, and does nothing while no request waits.

## Session limits

Three host settings limit sessions, and all three start turned off.

| Setting | Effect |
| --- | --- |
| Idle timeout in minutes | Ends a session that sent no keyboard, mouse, or controller input for that long. Sessions that may not control the host, such as viewers, have none |
| Time limit in minutes | Ends a session that long after its sign-in. A session that resumes after a dropped connection keeps the time of its first sign-in, because the resume token carries it |
| Refusal while in use, in seconds | Refuses new sign-ins while someone used the host computer's own keyboard or mouse within that time. A session that resumes is not refused |

- A minute before the idle timeout or the time limit ends a session, the host sends the client a warning with the reason and the seconds left. Input after an idle warning withdraws it. The session then ends with its own end reason, and the audit log records it.
- The refusal answers with its own sign-in failure, computer in use, which does not count toward the rate limit. It comes before the credentials are checked, so it reveals nothing about the accounts.
- On Windows hosts the agent reads the console session's last input time with `GetLastInputInfo` and reports new local input to the service at most once a second. Windows keeps one last input time for the session, so the agent ignores input within 250 ms after its own injection, and local input just before an injection goes unseen.

## Authorization

Each session carries a role of owner, controller, or viewer. Share-link grants have a scope of watch or control, a lifetime, and an optional single-connection limit, and revoking a grant ends its connections. One client owns input at a time.

| Capability | Owner | Controller | Viewer | Support links |
| --- | --- | --- | --- | --- |
| Keyboard, mouse, game controllers | While owning input | While owning input | No | Only after the person at the host grants control |
| Clipboard | While owning input, in the directions both sides allow | While owning input, in the directions both sides allow | No | Off until the person at the host turns it on |
| Microphone to the host | While owning input | While owning input | No | Off until the person at the host turns it on |
| Host sound | Yes | Yes | Yes | Yes |
| End of the host logs, for problem reports | Yes, with an audit entry | No | No | No |

Clipboard sharing pauses on the secure desktop, the lock screen, and the sign-in screen, and the audit log records each transfer without its content. Content that password managers mark as sensitive keeps that marking on the other side ([12](12-clipboard.md)).

## Visibility on the host

An active session shows an indicator in the Windows notification area or the macOS menu bar, and a notification with the remote user's name and device. Support sessions on the host's own displays also draw a border around the shared screens. macOS adds its own screen recording indicator to the menu bar while the agent captures.

In host displays mode and in host and virtual displays mode, anyone at the host sees what the session shows on the host's monitors. Virtual displays only mode turns those monitors off, and a local shortcut at the host's keyboard turns them back on and moves the session to host displays mode ([03](03-virtual-display-driver.md)), so a person at the host can always get the screen back.

## Privilege separation

### Windows host

| Process | Privileges | Exposure |
| --- | --- | --- |
| arc-host service | LocalSystem | Accepts TLS, validates identity and owns authorization |
| Transport worker | Restricted token | WebSocket and WebRTC, bounded IPC with the service |
| arc-agent | LocalSystem token in the console session | Local IPC only |
| arc-user helper, Phase 4 | The signed-in user's token | Local IPC only |

The frame ring and the control pipe carry access control lists that admit SYSTEM only. The agent accepts commands from the service alone and validates every message.

### Mac host

| Process | Privileges | Exposure |
| --- | --- | --- |
| arc-hostd launch daemon | root | Network-facing in Phases 3 and 4 |
| DesktopArc Agent | The signed-in user, holder of the privacy permissions | Local IPC only |
| Login-window agent | root in the login window session | Local IPC only |

The daemon's socket admits only processes signed by DesktopArc's Developer ID team with the agent's bundle identifier, checked against the audit token of each connection. The agents check the daemon the same way. The hardened runtime with library validation keeps foreign code out of the processes that hold the privacy permissions.

### Both hosts

The Windows [service boundary](../native/README.md#service-boundary) ties each worker connection to its launch generation. Service code checks commands and limits which records each viewer receives. The [LocalSystem tests](../native/README.md#required-windows-localsystem-tests) run under the service accounts. They check the worker's restricted token, the console resources it cannot open, the handles and environment it inherits, the identity of pipe peers, the access list of the host key, and the restart after a worker ends.

The [native tests](../native/tests) exercise framing, signaling, transport feedback and media reassembly. Fuzz targets cover protocol and discovery inputs.

## VDD exposure

VDD's named pipe grants full access to every local user, so any process can change the monitor count or the render GPU, or reload the adapter, during a session ([03](03-virtual-display-driver.md)). The pipe carries no screen content, so the exposure concerns availability and display configuration. DesktopArc detects unexpected monitor departures, restores the session layout, logs the event, restricts write access to the settings directory, and proposes an upstream change that limits the pipe to Administrators and SYSTEM.

## macOS signing and permissions

- The macOS client, the agent, and the daemon are signed with Developer ID, run with the hardened runtime, and are notarized by Apple. A signed and notarized installer package delivers the Mac host.
- macOS records privacy permissions against the app's bundle identifier and code signature. A stable Developer ID identity keeps the Screen Recording and Accessibility grants across updates (open question 3 in the [README](README.md)).
- The Mac client asks for Accessibility only when the user turns on system shortcuts, a session starts with them on, or game mode first captures the mouse, and for the Microphone permission only when the user first turns the microphone on.
- On macOS 15.4 and later, the Mac client and the Mac host agent read the pasteboard only as the pasteboard access behavior allows ([12](12-clipboard.md)).
- [08 macOS host](08-macos-host.md) covers the Mac host's permissions, the Remote Desktop permission, and the Persistent Content Capture entitlement.

## Policy changes on Windows hosts

Ctrl+Alt+Del through `SendSAS` requires the software SAS generation policy. The installer enables it for services only and lists the change in its summary.

## Updates and installers

Windows hosts and clients install and update through setup programs built with Inno Setup ([14](14-windows-installers.md)). Update manifests are signed with an offline key, and the updater verifies the manifest signature and every file hash before installing. The bundled VDD package is verified against a pinned hash. Authenticode signing of DesktopArc's Windows binaries depends on open questions 1 and 2 and Apple signing on open question 3 in the [README](README.md), and [10 Licensing](10-licensing.md) lists SignPath Foundation's conditions. Unsigned Windows builds trigger SmartScreen warnings on download and make antivirus detections of a remote access service more likely.

The Mac client updates through Sparkle 2. Each release carries the address of its feed and the public EdDSA key of the offline release key. Sparkle rejects a feed without a valid signature, and it checks the signature of each archive and delta before it extracts the update. Update checks start only after the user agrees, which Sparkle asks on the second launch, and a setting adds the beta channel of the feed. An update the user installs during a session waits until the last session ends, and an automatic update installs when the app quits.

## Audit

The host keeps a local log of connection attempts, sign-in results, role changes, and session start and end. Brokered mode mirrors connection events to the account's activity log.
