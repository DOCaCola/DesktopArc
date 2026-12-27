# 10 Access and sessions

DirectService, sign-in state, participants and session limits handle policy decisions. The service supplies account verification and the local approval interface.

See [native/core/signin.hpp](../native/core/signin.hpp).

## Work and verification

- [ ] Connect real Windows account checks, atomic pairing storage on disk and authorization changes. Exercise local-use refusal, timeout, controller transfer and participant removal.
- [ ] Verify reconnection and token expiry. Define the scope of attended support links and optional paired-device PINs.
