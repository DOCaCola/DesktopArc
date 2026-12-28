# 08 Local discovery

The client browses for hosts, reads service records and can wake a known computer. The Windows host registers through the DNS Client service on private and domain networks, includes its wake addresses and withdraws the records at shutdown.

See [native/core/discovery.hpp](../native/core/discovery.hpp) and [native/host/advertise.cpp](../native/host/advertise.cpp).

## Work and verification

- [ ] Check the registration, a network change and the withdrawal on a real Windows host.
- [ ] Check DNS-SD service conflicts, IPv6 scopes and malformed TXT data. Exercise the Mac browser and the platform responder for each host.
