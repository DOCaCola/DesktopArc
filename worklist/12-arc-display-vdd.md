# 12 arc-display-vdd

VDD control and the display topology. Design reference is [03 Virtual display driver](../design/03-virtual-display-driver.md).

## Tasks

- [x] `vdd_settings.xml` writer with monitor count, mode catalog, render GPU, and options
- [x] Device node lookup by `Root\MttVDD`, enable and disable through SetupAPI
- [x] Device node creation and driver package installation, and removal. The package goes into the driver store through `SetupCopyOEMInfW`, which does what the design's `pnputil /add-driver` does without starting a separate process
- [x] Driver update on an existing device node for package upgrades
- [x] Named pipe client for `PING` and `RELOAD_DRIVER`
- [x] Monitor enumeration with size, refresh rate, position, primary flag, and scale
- [x] Topology save to `display-restore.json` and restore, with the database configuration after a reboot
- [x] Virtual displays only topology, modes, positions, and primary display
- [x] Scale factor per display through the display configuration calls
- [x] Identification of VDD outputs by their adapter

## Later

- [ ] Spike S0 checks the settings file format, the pipe's text encoding, and the timings
- [ ] Host and virtual displays mode, Phase 2
- [ ] Shared VDD installations, open question 6
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
