# 12 Clipboard

Clipboard sharing copies text, rich text, and images between client and host in both directions. Text arrives in Phase 1, images, HTML, and RTF in Phase 2, and files with file transfer in Phase 4.

## Formats

Clipboard data travels as MIME types, and each side converts between them and its native formats.

| MIME type | Windows formats | macOS pasteboard types | Phase |
| --- | --- | --- | --- |
| `text/plain` in UTF-8 | `CF_UNICODETEXT` | `public.utf8-plain-text` | 1 |
| `text/html` | `HTML Format`, the CF_HTML format with its header of offsets | `public.html` | 2 |
| `text/rtf` | `Rich Text Format` | `public.rtf` | 2 |
| `image/png` | `PNG` when an app offers it, otherwise `CF_DIBV5` or `CF_DIB` encoded to PNG with WIC | `public.png`, otherwise `public.tiff` converted with ImageIO | 2 |
| Files as `application/x-desktoparc-file-list` | `CF_HDROP`, and virtual files through `FileGroupDescriptorW` and `FileContents` | File URLs | 4 |

- Text converts line endings, CRLF on Windows and LF on macOS.
- Images travel as PNG, which keeps alpha. Windows hosts and clients offer received images as `PNG` and `CF_DIBV5`, and Windows derives `CF_DIB` and `CF_BITMAP` from `CF_DIBV5` for older apps. Macs offer them as `public.png` and `public.tiff`, because some Mac apps read only TIFF. Color profiles embedded in the source image stay in the PNG.
- The core converts CF_HTML to plain HTML and back, so both clients and both hosts share one implementation.
- Files travel as a list of their entries, whose data follows on the files channel when an app reads them ([16](16-file-transfer.md)).

Sources are Microsoft's [Clipboard formats](https://learn.microsoft.com/en-us/windows/win32/dataxchg/clipboard-formats) and [HTML clipboard format](https://learn.microsoft.com/en-us/windows/win32/dataxchg/html-clipboard-format).

## Transfer

A copy on one side becomes an offer on the other side, and the data follows in the background or on demand.

```mermaid
sequenceDiagram
    participant S as Source side
    participant T as Target side
    S->>T: offer, sequence 7, text/plain 2 KB, image/png 3 MB
    T->>T: Place delayed formats on the clipboard
    T->>S: request 7, text/plain and image/png
    S-->>T: data chunks of 64 KB
    Note over T: A paste before the last chunk waits for the rest
```

- When the clipboard changes, the source side sends an offer with a sequence number and the MIME types it can provide, each with its size. Both sides remember the sequence number of the last change they applied, so neither echoes a change back.
- The target side places the offered formats on its clipboard as delayed formats. Windows apps receive them through `SetClipboardData` with a null handle and `WM_RENDERFORMAT`, and Mac apps through an `NSPasteboardItemDataProvider`. The target's own apps see the new content at once.
- The target then requests every offered format up to the size limit in the background. A paste that comes before the data arrives waits for the rest, and a paste after it returns at once.
- Data travels in 64 KB chunks on the `clipboard` channel, paced below the bandwidth estimate. The transport serves the control and input channels first, so a large image never delays a key press ([05](05-connectivity-and-protocol.md)).
- A newer offer cancels any unfinished transfer.
- The client shows a banner over the video for a transfer that carries an image or at least 1 MB, with its progress while it runs and a short note when it finished. Progress from the host counts the bytes that arrived, and progress to the host counts the bytes the host acknowledged on the `clipboard` channel.
- The size limit applies per format, with 32 MB as the default and a setting per computer. Formats above the limit are left out of the offer, so a huge image still leaves its text and HTML formats.

## Sensitive content

Password managers mark copied secrets. On macOS they add the `org.nspasteboard.ConcealedType` and `org.nspasteboard.TransientType` types, and on Windows they add `ExcludeClipboardContentFromMonitorProcessing`, or set `CanIncludeInClipboardHistory` and `CanUploadToCloudClipboard` to 0. ([nspasteboard.org](http://nspasteboard.org/), [Cloud clipboard and clipboard history formats](https://learn.microsoft.com/en-us/windows/win32/dataxchg/clipboard-formats#cloud-clipboard-and-clipboard-history-formats))

- An offer carries a sensitive flag when the source has any of these markers.
- The target side adds the matching markers of its own platform, so the secret stays out of clipboard history, cloud clipboard, and clipboard managers on that side too.
- A setting per computer, Sync sensitive content, decides whether such content crosses at all. Open question 17 in the [README](README.md) decides its default.

## Direction and permissions

- Each computer has a clipboard setting of Off, Client to host, Host to client, or Both, with Both as the default. The host owner can restrict the directions in the host settings, and the stricter setting wins.
- Only the client that owns input exchanges clipboard data. Observers and viewers get none, and support links start with clipboard sharing off ([06](06-security.md)).
- The agent pauses clipboard sharing while the input desktop is the secure desktop, the lock screen, or the sign-in screen.
- The host's audit log records each transfer with its direction, MIME types, and sizes, without content.

## macOS pasteboard privacy

macOS 15.4 added `NSPasteboard.accessBehavior`, which reports whether an app may read the general pasteboard by program. Its values are default, ask, always allow, and always deny, and apps can read it but not change it. Under the ask behavior, reading the pasteboard without a paste action from the user brings up an alert, and Allow in that alert covers one read. New detect methods tell an app which kinds of data the pasteboard holds without the alert. Users set the behavior per app under Privacy & Security, in the setting Paste from Other Apps. Apple's documentation still describes the alert as upcoming. ([Michael Tsai on pasteboard privacy](https://mjtsai.com/blog/2025/05/12/pasteboard-privacy-preview-in-macos-15-4/), [9to5Mac](https://9to5mac.com/2025/05/12/macos-16-clipboard-privacy-protection/))

The Mac client and the Mac host agent read the pasteboard by program, because a copy in another app is never a paste into DesktopArc.

- Both watch `changeCount` and learn the available types through the detect methods, which needs no permission.
- With always allow, they read the content at once and the transfer runs in the background as above.
- With default or ask, they send an offer with types only and read the content when the other side requests it, which happens when someone pastes there. The alert then appears at the moment the user pastes on the remote computer, which ties it to the user's own action.
- With always deny, the direction from that Mac is off, and the session menu says why.
- The client settings and the host setup assistant show the current behavior and open the matching settings pane. An unattended Mac host needs always allow, because no one is there to answer the alert.
- Writing to the pasteboard needs no permission, so the direction toward a Mac always works.

Spike S13 checks the alert on the current macOS release, whether reading `changeCount` and the detect methods stays free of it, and how macOS treats the launch agent of the Mac host.
