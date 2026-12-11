# 20 arc-credprov

The credential provider that signs accounts in at a Windows host's sign-in and lock screens for sessions. Design reference is [06](../design/06-security.md).

## Tasks

- [x] COM in-process server with `DllGetClassObject` and `DllCanUnloadNow`, a class factory, and the class ID shared with arc-host in `arc_ipc_win::console`
- [x] Provider for the sign-in and lock screens, with one field and no credential while no request waits, and one credential that signs in on its own while one does
- [x] Connection thread with overlapped pipe I/O to the service, which names the Windows session, offers each account through LogonUI's events interface held as an agile reference, waits up to 50 seconds for LogonUI's result, and ends on every wait when LogonUI releases the provider
- [x] The account packed as `KERB_INTERACTIVE_UNLOCK_LOGON` for the Negotiate package, as an interactive logon at the sign-in screen and as a workstation unlock at the lock screen. `DOMAIN\name` names the domain, `name@domain` leaves it to Windows, and a plain name is a local account
- [x] Windows' reason for a failed sign-in in the result
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test at the sign-in screen and the lock screen of a Windows host, with a wrong password, and with the provider registered while no session runs

## Later

- [ ] Entry in the host setup script once `installers/windows` exists, with the option to register the provider
- [ ] Microsoft accounts, whose user names may need the `MicrosoftAccount\` domain
