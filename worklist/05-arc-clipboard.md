# 05 arc-clipboard

Clipboard offers and transfers with delayed rendering, size limits, directions, and CF_HTML conversion. Design reference is [12 Clipboard](../design/12-clipboard.md).

## Tasks

- [x] Sync state machine with sequence numbers that suppress echoes
- [x] Offers that leave out formats above the size limit and respect the direction setting
- [x] Requests for every offered format, 64 KB chunks, and reassembly with size checks
- [x] A newer offer cancels unfinished transfers
- [x] Waiting for a format that is still in transfer, for delayed rendering on paste
- [x] Line ending conversion between CRLF and LF
- [x] CF_HTML header parsing and building
- [x] Local copies of content the remote clipboard already holds are not offered again, which stops loops with another clipboard tool that copies between the same two computers. On-demand offers carry no content to compare, so such a loop stays possible with them

## Later

- [x] Images, HTML, and RTF on Windows hosts, Phase 2. Written ahead of the phase in arc-agent, which converts DIB and PNG through WIC
- [ ] Pacing below the bandwidth estimate, which the transport provides once spike S3 picks the estimator
- [x] Tests for CF_HTML offsets with multi-byte characters
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
