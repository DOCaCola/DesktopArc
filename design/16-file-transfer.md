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

## Files on the clipboard

Copied files cross as a list, and only the entries an app reads travel.

```mermaid
sequenceDiagram
    participant S as Side that copied
    participant T as Side that pastes
    S->>T: clipboard offer with application/x-desktoparc-file-list
    S-->>T: list 4 with its entries, on the clipboard channel
    Note over T: An app pastes or reads a file
    T->>S: request 9, list 4, entries 1 and 3
    S->>T: offer 12 for request 9, the two entries
    S-->>T: chunks and hashes as in any transfer
    T->>S: complete 12
```

- The side whose user copied files lists them as a transfer would, with portable names and symbolic links inside folders left behind. The list has a number and travels encoded as the clipboard format `application/x-desktoparc-file-list`, next to the files' names as text. Each new list replaces the side's previous one.
- The other side asks for entries by their index in the list, with a request number and a folder of its choice. The lister answers with an ordinary transfer whose offer names the request, or with an unavailable message when the list was replaced or names no such entry.
- A requested transfer keeps the entries' paths in the requester's folder. Its top items keep their names, so requests for single files of one list land in one tree, and its files replace files of the same name there. The receiver creates the folders above each entry.
- Requested transfers wait in line with the other transfers. Settings and permissions are those of file transfer, and the clipboard direction applies as well, so files cross on the clipboard only when both settings allow the direction.
- On a Windows host the arc-user helper watches the clipboard for copied files. File Explorer puts them there through OLE, and the agent, which runs as SYSTEM, sees only the OLE data object, while a process of the signed-in user sees `CF_HDROP` with the paths. The helper reports each copy with its clipboard sequence number, lists the files, and serves the client's requests. The agent offers the list with the copy's other formats while the clipboard's sequence number still matches, so a list never joins a later copy.
- Windows apps read the client's files as virtual files through `FileGroupDescriptorW` and `FileContents`. The agent passes the client's file list to the host as soon as it has it, asking the client for it when the offer named the format only, and the host hands the list to the arc-user helper. The helper puts an OLE data object with the list on the clipboard. When an app opens the stream of a file, the helper requests that entry, waits until it arrived in `%LOCALAPPDATA%\DesktopArc\Clipboard`, and returns a stream on the received file. The helper empties that folder when it starts and before it places the next list.
- The helper owns the data object because it receives the files with the signed-in user's token, and because apps of that user reach the object through COM, which the default COM security allows within one user. A thread that pastes must have called `OleInitialize`, since without it Windows reads the plain clipboard, which carries the list but no single file.
- The helper takes the files off the clipboard when the session ends and when the client may no longer send files, as long as the clipboard sequence number still shows its own placement, so a later copy of the user stays. The data object holds no text, so the agent finds nothing in it to offer back to the client.
- The Finder pastes only file URLs. The Mac client puts one pasteboard item per copied item on the pasteboard and provides its file URL when an app reads it. A list within the clipboard size limit arrives in the background right after the copy. A larger one arrives when an app reads it, and the paste waits up to a minute for it. The files land in a folder of the client's caches, which the client empties when it starts and when the host's next offer replaces the list.

## Paths

The receiver checks every path before it writes anything. It refuses absolute paths, drive letters, empty components, `.` and `..`, components that Windows reserves such as CON, NUL, COM1, and LPT1, names that end in a dot or a space, and characters that Windows forbids in names. Both sides apply the Windows rules, so a transfer between two Macs behaves the same as one to Windows.

The sender makes names portable before it offers them, because Mac names often hold a colon, a question mark, or a trailing dot. Each forbidden character becomes an underscore, trailing dots and spaces go, and a reserved name such as CON.txt becomes CON_.txt. Names that then repeat in a folder, ignoring case as Windows does, get a number. Symbolic links inside folders stay behind, so a link loop cannot make a transfer endless and no file outside the chosen folders travels, and the sender's app lists them. A link the user chose directly brings the file or folder it points to.

## Host side

- On Windows hosts the arc-user helper writes and reads files with the signed-in user's token, so transfers respect that user's permissions ([04](04-architecture.md)). The service passes chunks to it and never opens user files itself.
- While no user is signed in at the console, no helper runs and the host refuses transfers with the reason that it has no destination.
- Pasting files on the host uses `FileGroupDescriptorW` and `FileContents` from the arc-user helper, whose streams ask the client for the data while the pasting app reads it.
- The Send to entry in File Explorer comes from the helper while a client that may receive files is connected. It is a shortcut named after the client that starts `arc-user send` with the helper's process ID, and File Explorer adds the chosen files to its arguments. That process hands the paths to the running helper on a pipe that admits only the signed-in user and SYSTEM, after it checks that the pipe's server is the helper, and shows a message when the transfer cannot start. The helper removes the entry when the client may no longer receive files, at session end, and at its next start after a crash.
- The host's size limit applies to files the client sends. The client's own settings limit what it receives.

## Permissions

- Only the client that owns input transfers files, as with the clipboard ([06](06-security.md)). Viewers and observers send and receive none. A side that sees the client lose input cancels the running transfers, and a lost connection fails them on both sides, since a resumed session starts with no transfers.
- The host settings have file transfer directions of Off, Client to host, Host to client, or Both, with Both as the default, and a size limit per transfer.
- The client settings have the same directions per computer, and the stricter setting wins.
- The host's audit log records each transfer with its direction, the number of files, and the total size, without names or content.

## Implementation

| Part | Owner | Content |
| --- | --- | --- |
| `arc-files` library | Core | Entries from local files and folders, chunking with the send window, the receive side with path checks, partial files, hashes, and unique names |
| `arc-proto` | Core | The `files` channel and its messages |
| `arc-client` | Core | Sending paths, receiving into a folder, progress and results for the app |
| arc-host service and arc-user helper | Windows host | Accepting transfers, writing and reading with the user's token, the Send to entry, virtual files for pasting, the host settings, the audit log |
| arc-agent | Windows host | The client's file list for pasting, taken from its clipboard offer |
| Mac client | Client | Send Files…, dropping on the session window, the transfers window, file URLs for pasting that it fetches on demand |
