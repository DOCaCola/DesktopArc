# 12 Virtual displays

Virtual display control spans the service, the console agent and the signed driver. The service writes the driver settings and enables its device. The agent applies the layout and restores the saved one.

See [design/03-virtual-display-driver.md](../design/03-virtual-display-driver.md) and [native/host/virtual_driver.cpp](../native/host/virtual_driver.cpp) and [native/display/configuration.cpp](../native/display/configuration.cpp).

## Work and verification

- [ ] Verify, install, upgrade and remove the driver package and its device.
- [ ] Recover the layout after disconnect, crash and reboot on real monitors.
- [ ] Exercise physical and virtual displays together. Define ownership when another installation uses the same driver.
