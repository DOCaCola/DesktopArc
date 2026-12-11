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
- [x] Send to entry in File Explorer that names the connected client while host-to-client transfers are allowed, removed when they no longer are, at session end, and when a helper starts after a crash
- [x] `arc-user send`, which the entry starts, hands the chosen files to the helper on a request pipe for the signed-in user and SYSTEM, checks the helper's process ID, and shows a message box when the transfer cannot start
- [x] Sending tested with arc-probe receiving a 30 MiB file, an empty file, and a subfolder, all with matching hashes. The message box path is untested
- [x] Clipboard watcher on a message-only window that reads `CF_HDROP` and reports each copy once with its clipboard sequence number
- [x] Host copies of files listed for the agent's clipboard offer and served to the client's requests, and no longer served once the client may not receive files
- [x] Host copies tested with arc-probe `--paste-files` and `Set-Clipboard -Path` with a 30 MiB file and a subfolder, all with matching hashes
- [x] Dialog for attended requests, design document 06. A task dialog on its own thread, topmost, with Allow, Allow view only for requests for control, and Decline as the default, a countdown in the footer, and client text shown on one line with at most 64 characters. The host closes it without a reply. An embedded application manifest selects Common Controls 6 and per-monitor DPI awareness
- [x] The dialog's buttons accept clicks and keys one second after it appears, after a request from the Mac client was declined half a second after the dialog took focus
- [x] Client copies of files pasted on the host as virtual files, design document 16. A paste thread with OLE puts a data object with `FileGroupDescriptorW`, a `FileContents` stream per file, and a copy drop effect on the clipboard, requests each entry from the client when an app opens its stream, and takes the files off the clipboard at session end and when the client may no longer send files, while the clipboard still holds that placement
- [x] Client copies tested with arc-probe `--copy` and a File Explorer paste of a 30 MiB file, an empty file, and a subfolder, all with matching hashes and write times, and no offer back to the client
- [x] Both directions tested with the Mac client. A folder copied in the Finder pasted in File Explorer, and a folder copied on the host pasted the way the Finder pastes, each with a file over 10 MiB, an empty file, and a subfolder, all with matching hashes

## Later

- [ ] Entry in the host setup script once `installers/windows` exists
- [ ] Test the Send to entry with the Mac client

## Notes

- A paste waits on the paste thread while its file transfers, so a second paste of the client's files waits for the first file to arrive.
- A test script that pastes or reads `FileContents` must call `OleInitialize` first. PowerShell's STA thread only initializes COM, so its clipboard calls read the plain clipboard, where File Explorer's paste creates the folders from the list and then stops without an error.
