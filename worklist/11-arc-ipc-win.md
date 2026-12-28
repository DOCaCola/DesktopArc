# 11 Windows process boundaries

AgentListener and AgentLink bind commands, events and a media ring to an agent launch. WorkerProcess starts the network worker with the restricted account that the installer creates.

See [native/ipc/agent.hpp](../native/ipc/agent.hpp) and [native/host/account.cpp](../native/host/account.cpp).

## Work and verification

- [ ] Run the LocalSystem tests after each change. They check endpoint ACLs, peer identity, handle inheritance and token restrictions.
- [ ] Test crash, blocked I/O, ring overflow, cancellation, session switch and restart on an installed host.
