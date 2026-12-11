# 07 arc-stats

Frame timing and clock sync. Design references are [04](../design/04-architecture.md) and [07](../design/07-roadmap-and-spikes.md).

## Tasks

- [x] NTP-style clock offset estimation from probes, filtered by the lowest round trip
- [x] Per-frame timeline from capture to present with stage durations
- [x] Rolling summaries with percentiles for the statistics overlay

## Later

- [ ] Export of measurements for the spike reports
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
