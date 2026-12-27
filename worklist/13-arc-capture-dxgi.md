# 13 Desktop capture

Desktop Duplication provides frames, output geometry and pointer metadata. The capture thread attaches to the active input desktop.

See [native/capture/duplication.hpp](../native/capture/duplication.hpp).

## Work and verification

- [ ] Check display loss, rotation, multiple adapters, secure desktop changes, cursor inversion and HDR on real outputs.
- [ ] Measure capture time and texture handoff during motion and static refinement without resizing the source to meet a target.
