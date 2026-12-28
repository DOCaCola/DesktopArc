# 17 Windows service

The service owns settings, machine identity, access policy, participant state and supervision. Network parsing belongs in the restricted worker.

See [native/host/main.cpp](../native/host/main.cpp) and [native/core/direct_service.hpp](../native/core/direct_service.hpp).

## Work and verification

- [ ] Save the state of an installation and roll it back on failure. Set the secure attention policy, register the credential provider on request, and offer the advertising option.
- [ ] Create the device key during a new installation. Update a running service in place. Stop the service on removal and complete every removal step after an error.
- [ ] Add commands to add and remove the virtual display driver. Set the log level through an environment variable and log unhandled failures.
- [ ] Exercise supervision through crashes, sign-out, session changes and reboot, and virtual display recovery, on an installed host.
- [ ] Provide a local session indicator, settings and organization policies.
