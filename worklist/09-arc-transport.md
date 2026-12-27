# 09 Transport and channels

The transport uses the prepared libdatachannel, libjuice and usrsctp sources. ICE nominates a working route while checks continue. ChannelWriter serves interactive messages and bounds pending file data.

See [native/core/channels.hpp](../native/core/channels.hpp).

## Work and verification

- [ ] Test a silent route, a later direct route, consent expiry, loss during nomination and network changes. Verify relay preference and reconnect across interfaces.
- [ ] Exercise concurrent files, cancellation, recovery and input latency on slow links. Keep the two percent reserve and measure the 45 Mb/s utilization goal separately from the regression guard.
- [ ] Fuzz the signaling and transport parsers and check clean shutdown with work outstanding.
