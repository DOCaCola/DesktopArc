# 10 arc-session

Session state, signaling messages, capability negotiation, the sign-in protocol, paired devices, and resume tokens. Design references are [05](../design/05-connectivity-and-protocol.md) and [06](../design/06-security.md).

## Tasks

- [x] Signaling messages over the TLS WebSocket, with the client's device key and signed DTLS fingerprints
- [x] Bye reasons, so the other side can tell the user what to do next
- [x] A device removes its own pairing, which also drops its resume tokens
- [x] Host log requests for owners, and a not permitted error for other roles
- [x] The host's Wake-on-LAN addresses in a successful sign-in result
- [x] Host instance ID in the hello
- [x] Session state machine from hello to streaming, with roles and input ownership
- [x] Version check that ends a session on a major mismatch and names the side to update
- [x] Codec choice per display from host encoders and client decoders
- [x] AV1 first in the codec preference, then HEVC, then H.264
- [x] Color formats in the client's order, then the codec preference within each format, so a client asking for 4:4:4 gets HEVC 4:4:4 before AV1 4:2:0
- [x] The client's preferred codec from its hello first within each color format, then the codec preference. `HostInfo::host_chooses_codec` ignores it and goes into the host's hello
- [x] Sign-in with host account credentials through an authenticator interface, paired-device challenges, and rate limiting per client key and source address with a cool-down
- [x] A failure reason in every failed sign-in result, with one answer for every account state that the operating system reports whatever the password
- [x] Paired device store
- [x] Resume tokens valid for 60 seconds
- [x] Virtual display mode catalog from the client's screens, with the sizes the client anticipates right after the requested displays

## Later

- [x] Attended approval, design document 06. A sign-in with `SignIn.attended` waits in `AwaitingApproval` while `HostAction::AskApproval` asks the person at the host, and `approval_answered` signs in as a Controller when control was allowed, as a Viewer otherwise, or fails with `Declined`, `NotAnswered`, `Busy`, or `NoOnePresent`. Declined and unanswered requests count toward the rate limit, busy answers do not
- [x] Game controller arrivals and removals from the input owner as `HostAction::GamepadArrived` and `GamepadRemoved`, both refused as invalid for indexes above 3, a `GamepadStatus` refusal from hosts without virtual controllers, and `gamepad_input` in the hello, design document 11
- [x] `ConsoleSignIn` from the input owner as `HostAction::ConsoleSignIn`, refused for other sessions and on hosts whose hello does not offer `console_sign_in`, design document 06
- [ ] Support links that use attended approval, Phase 4
- [x] Brokered signaling, design document 19. `Signal::Candidate` carries trickled candidates, and `HostSession::new` takes the client address as an option, so brokered sessions count sign-in failures by the client key only
- [ ] Optional PIN for paired devices
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
