# 07 Timing and reports

Clock probes, frame reports and delivery counters support per-session and per-display diagnostics. The link simulator reports controlled runs.

See [native/core/stats.hpp](../native/core/stats.hpp).

## Work and verification

- [ ] Verify units, clock offsets and partial reporting windows. Export measurements with their scenario, direction, phase and sample count.
- [ ] Compare input tails, control round trips, picture age, freezes and file delivery at native resolution on real devices.
