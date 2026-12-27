# 12 Virtual displays

Virtual display control spans the service, the console agent and the signed driver. The physical layout must be recoverable locally.

See [design/03-virtual-display-driver.md](../design/03-virtual-display-driver.md).

## Work and verification

- [ ] Check the driver package, device identity, settings format and control pipe. Support add, remove, reload and explicit layout restoration.
- [ ] Save the active layout with its boot identity. Apply virtual modes, native dimensions and scaling, then recover after disconnect, crash and reboot.
- [ ] Exercise physical and virtual displays together. Define ownership when another installation uses the same driver.
