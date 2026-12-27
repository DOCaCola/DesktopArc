# 20 Credential provider

The credential provider is a separate Windows DLL. It joins the console sign-in and unlock flow through a session-specific service request.

See [design/06-security.md](../design/06-security.md).

## Work and verification

- [ ] Implement COM activation and unloading, registration and removal, the service pipe, credential serialization, withdrawal, timeout and Windows result delivery.
- [ ] Test sign-in and unlock, bad passwords, cancel, account formats including Microsoft accounts and provider absence. Preserve local sign-in and verify rollback.
