# 03 Device identity

The core signs protocol messages and derives device fingerprints. The Windows store opens or provisions device keys. The two operations have distinct callers.

See [native/core/identity.hpp](../native/core/identity.hpp).

## Work and verification

- [ ] Verify the signature vectors, trust prompts and changed-key rejection. Test a real service restart with existing keys and pairing records.
- [ ] Check key access under the installed service identity and evaluate hardware-backed storage on Mac without losing existing trust.
