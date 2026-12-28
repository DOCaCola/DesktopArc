# 10 Access and sessions

DirectService, sign-in state, participants and session limits handle policy decisions. On Windows the service verifies accounts, saves paired devices and asks the signed-in person through the user helper.

See [native/core/signin.hpp](../native/core/signin.hpp) and [native/host/auth.cpp](../native/host/auth.cpp).

## Work and verification

- [ ] Exercise real Windows accounts, local-use refusal, timeout, controller transfer and participant removal on an installed host.
- [ ] Verify reconnection and token expiry. Define the scope of attended support links and optional paired-device PINs.
