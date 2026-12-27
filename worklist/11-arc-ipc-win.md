# 11 Windows process boundaries

AgentListener and AgentLink bind commands, events and a media ring to an agent launch. WorkerProcess needs a service-logon token and the expected account SID.

See [native/ipc/agent.hpp](../native/ipc/agent.hpp).

## Work and verification

- [ ] Provision the restricted worker account. Check endpoint ACLs, peer identity, handle inheritance and user-session isolation.
- [ ] Test crash, blocked I/O, ring overflow, cancellation, session switch and restart. Revoke a stopped agent’s feeds before accepting the next launch.
