# 19 User helper

UserFiles applies transfer policy and tracks local paste requests. The helper runs file operations under the signed-in user’s token.

See [native/user/user_files.hpp](../native/user/user_files.hpp).

## Work and verification

- [ ] Wire approval prompts, private pipes, download location and cleanup. Reject requests from another account.
- [ ] Handle copied file lists, on-demand Explorer paste, interruption and cache removal. Create and withdraw per-client Send to entries. Test installation and sign-out.
