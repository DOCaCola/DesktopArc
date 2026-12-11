# 16 File transfer

File transfer copies files and folders between client and host. It covers sending files to the host from a menu or by dragging them onto the session window, receiving files the host sends, and files on the clipboard in both directions ([12](12-clipboard.md)). It arrives in Phase 4.

## What users do

| Action | Client side | Host side |
| --- | --- | --- |
| Send files to the host | Session > Send Files…, or files and folders dragged onto the session window | The files land in the signed-in user's Downloads folder, in a DesktopArc folder |
| Send files to the client | The host user's Send to menu in File Explorer names the connected client | The files land in the client's Downloads folder, or a folder the client settings name |
| Copy and paste files | Files copied in the Finder or File Explorer paste on the other side | The pasting app receives the files as virtual files and reads them on demand |

- A transfers window on the client lists running and finished transfers with their progress, speed, and time left, and cancels them. A finished transfer shows its files in the Finder.
- Names that already exist get a number, such as Report (2).pdf, so a transfer never overwrites a file.
- Dragging onto the session window shows the copy cursor while the session owns input and the host accepts files.

## Protocol

Transfers travel on one reliable, ordered `files` data channel, so the transport keeps its fixed set of channels and a transfer never delays control messages, input, or the clipboard. Transfers run one at a time in the order they started, and each message names its transfer.

```mermaid
sequenceDiagram
    participant S as Sender
    participant R as Receiver
    S->>R: offer 3, two files and a folder, 2.1 GB
    R->>S: accept 3
    S-->>R: chunks of 64 KB, at most 8 MB ahead of the last acknowledgment
    R->>S: acknowledgment every 1 MB
    S->>R: entry done with SHA-256, per file
    R->>S: complete 3
```

- The offer lists every entry with its relative path, size, modification time, and whether it is a folder, and the total size. Paths use forward slashes and never leave the transfer's folder.
- The receiver accepts or refuses the offer. A refusal carries a reason, such as file transfer off on the host, a client that does not own input, no user signed in on the host, too little free space, or a transfer above the size limit.
- Chunks carry the entry index, the offset, and up to 64 KB of data. The sender keeps at most 8 MB unacknowledged, and the receiver acknowledges every 1 MB it wrote. This paces the transfer by what the receiver writes and what the network carries, without filling the transport's buffers.
- After the last chunk of a file, the sender sends the file's SHA-256. The receiver writes each file to a partial file next to its destination, compares the hash, and renames it on success. A mismatch fails the transfer.
- Either side cancels a running transfer. The receiver deletes its partial files, and files it finished stay.
- Files on the clipboard use the same entries in an offer that waits for requests. The receiver asks for an entry when an app reads it, and only those entries travel.

## Paths

The receiver checks every path before it writes anything. It refuses absolute paths, drive letters, empty components, `.` and `..`, components that Windows reserves such as CON, NUL, COM1, and LPT1, names that end in a dot or a space, and characters that Windows forbids in names. Both sides apply the Windows rules, so a transfer between two Macs behaves the same as one to Windows.

The sender makes names portable before it offers them, because Mac names often hold a colon, a question mark, or a trailing dot. Each forbidden character becomes an underscore, trailing dots and spaces go, and a reserved name such as CON.txt becomes CON_.txt. Names that then repeat in a folder, ignoring case as Windows does, get a number. Symbolic links inside folders stay behind, so a link loop cannot make a transfer endless and no file outside the chosen folders travels, and the sender's app lists them. A link the user chose directly brings the file or folder it points to.

## Host side

- On Windows hosts the arc-user helper writes and reads files with the signed-in user's token, so transfers respect that user's permissions ([04](04-architecture.md)). The service passes chunks to it and never opens user files itself.
- While no user is signed in at the console, no helper runs and the host refuses transfers with the reason that it has no destination.
- Pasting files on the host uses `FileGroupDescriptorW` and `FileContents` from the agent, whose streams ask the client for the data while the pasting app reads it.
- The Send to entry in File Explorer comes from the helper while a client is connected.

## Permissions

- Only the client that owns input transfers files, as with the clipboard ([06](06-security.md)). Viewers and observers send and receive none. A side that sees the client lose input cancels the running transfers, and a lost connection fails them on both sides, since a resumed session starts with no transfers.
- The host settings have file transfer directions of Off, Client to host, Host to client, or Both, with Both as the default, and a size limit per transfer.
- The client settings have the same directions per computer, and the stricter setting wins.
- The host's audit log records each transfer with its direction, the number of files, and the total size, without names or content.

## Implementation

| Part | Owner | Content |
| --- | --- | --- |
| `arc-files` crate | Core | Entries from local files and folders, chunking with the send window, the receive side with path checks, partial files, hashes, and unique names |
| `arc-proto` | Core | The `files` channel and its messages |
| `arc-client` | Core | Sending paths, receiving into a folder, progress and results for the app |
| arc-host service and arc-user helper | Windows host | Accepting transfers, writing and reading with the user's token, the Send to entry, the host settings, the audit log |
| arc-agent | Windows host | Virtual files for pasting |
| Mac client | Client | Send Files…, dropping on the session window, the transfers window, file promises for pasting |

