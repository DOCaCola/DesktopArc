# 19 arc-user

The Windows helper that runs with the token of the user signed in at the console. Design references are [04](../design/04-architecture.md), [14](../design/14-windows-installers.md), and [16](../design/16-file-transfer.md).

## Tasks

- [x] Connection to the service's command and event pipes, which admit SYSTEM and the signed-in user
- [x] Received files in the user's Downloads folder, in a DesktopArc folder, found with `SHGetKnownFolderPath`
- [x] Receiving through `arc-files` with the policy the service sends, refusing every transfer until the first policy arrives
- [x] Files channel messages passed through the service in both directions, and a report at each transfer start and end for the audit log
- [x] Cancelling the running transfers on command, and failing them when the session ends
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [x] Receiving tested with arc-probe

## Later

- [ ] Send to entry in File Explorer that names the connected client, for sending host files to the client
- [ ] Files on the clipboard, with the agent's virtual files for pasting
- [ ] Entry in the host setup script once `installers/windows` exists
- [ ] Test sending to a client
