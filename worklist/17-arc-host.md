# 17 Windows service

The service owns settings, machine identity, access policy, participant state and supervision. Network parsing belongs in the restricted worker.

See [native/host/main.cpp](../native/host/main.cpp) and [native/core/direct_service.hpp](../native/core/direct_service.hpp).

## Work and verification

- [ ] Provide a setup program around `arc-host install`. Run the checks for a first installation, driver trust and removal in [design/14-windows-installers.md](../design/14-windows-installers.md) on a clean machine.
- [ ] Log a failure that ends a thread of the host, the agent or the user helper, and the Windows error of a refused account sign-in.
- [ ] Exercise supervision through crashes, sign-out, session changes and reboot, and virtual display recovery, on an installed host.
- [ ] Provide a local session indicator, settings and organization policies.
