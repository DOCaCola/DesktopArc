# 19 User helper

The helper runs under the signed-in user's token. It shows approval requests, transfers files, provides pasted files to Explorer and maintains the Send to entries.

See [native/user/session_windows.cpp](../native/user/session_windows.cpp) and [native/user/user_files.hpp](../native/user/user_files.hpp).

## Work and verification

- [ ] Keep the helper running when another program holds the clipboard or a pasted path is too long.
- [ ] Test on-demand Explorer paste, interruption, cache removal, Send to entries and sign-out on an installed host. Reject requests from another account.
