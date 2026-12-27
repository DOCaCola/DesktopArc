# 21 Broker and accounts

The broker serves accounts, device enrollment and presence, and arranges sessions. The service example and container tools live under native.

See [native/broker/main.cpp](../native/broker/main.cpp).

## Work and verification

- [ ] Verify configuration and certificate loading, enrollment, removal, reconnect, relays and proxy selection with disposable accounts.
- [ ] Run the image check and confirm that data survives restart and revoked devices cannot reconnect.
