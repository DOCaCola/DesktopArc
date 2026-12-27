# 08 Local discovery

The client browses for hosts, reads service records and can wake a known computer.

See [native/core/discovery.hpp](../native/core/discovery.hpp).

## Work and verification

- [ ] Publish the configured host on eligible private interfaces only, including wake addresses. Withdraw records when interfaces or settings change.
- [ ] Check DNS-SD service conflicts, IPv6 scopes and malformed TXT data. Exercise the Mac browser and the platform responder for each host.
