# 20 Credential provider

The credential provider is a separate Windows DLL. It joins the console sign-in and unlock flow through a session-specific service request.

See [design/06-security.md](../design/06-security.md) and [native/credprov/provider.cpp](../native/credprov/provider.cpp) and [native/host/console_sign_in.cpp](../native/host/console_sign_in.cpp).

## Work and verification

- [ ] Register and remove the provider with the installation.
- [ ] Test sign-in and unlock, bad passwords, cancel, account formats including Microsoft accounts and provider absence at the real sign-in screen. Preserve local sign-in and verify rollback.
