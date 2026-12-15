# 12 arc-display-vdd

VDD control and the display topology. Design reference is [03 Virtual display driver](../design/03-virtual-display-driver.md).

## Tasks

- [x] `vdd_settings.xml` writer with monitor count, mode catalog, render GPU, and options
- [x] Device node lookup by `Root\MttVDD`, enable and disable through SetupAPI
- [x] Device node creation and driver package installation, and removal. The package goes into the driver store through `SetupCopyOEMInfW`, which does what the design's `pnputil /add-driver` does without starting a separate process
- [x] Driver update on an existing device node for package upgrades
- [x] Named pipe client for `PING` and `RELOAD_DRIVER`
- [x] Monitor enumeration with size, refresh rate, position, primary flag, and scale
- [x] Topology save to `display-restore.json` and restore, with the database configuration after a reboot. The save takes the display database's configuration for the connected monitors (`QDC_DATABASE_CURRENT`), which leaves out a temporary mode that a game set with `CDS_FULLSCREEN`. The database query is checked on a Windows host, the save during a game is untested
- [x] Virtual displays only topology, modes, positions, and primary display. The paths go to `SetDisplayConfig` in the virtual mode aware layout with `SDC_USE_SUPPLIED_DISPLAY_CONFIG` and `SDC_ALLOW_CHANGES`, because `SDC_TOPOLOGY_SUPPLIED` fails with `ERROR_GEN_FAILURE` for a topology the display database never saw. A second `SetDisplayConfig` call sets each source's size and position and the target refresh rate, and saves the result to the display database. The GDI mode calls (`ChangeDisplaySettingsEx` with `CDS_UPDATEREGISTRY`) reapplied the GDI registry settings, which still listed the physical monitors as attached, and turned them back on next to the virtual display. Tested with one display at 1920x1080@60 and with 1920x1080 plus 2560x1440. A topology that another program sets back before the call returns ends in `TopologyReverted`
- [x] Scale factor per display through the display configuration calls
- [x] Mode change of the running virtual monitors for window resizes. The second `SetDisplayConfig` call of the virtual only topology runs alone on the active VDD paths, so the physical monitors stay off and the adapter keeps running. Untested
- [x] Identification of VDD outputs by their adapter

## Later

- [ ] Spike S0 checks the settings file format, the pipe's text encoding, and the timings
- [ ] Host and virtual displays mode, Phase 2
- [ ] Shared VDD installations, open question 6
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [x] The monitor list has one entry per desktop source, so monitors that clone one desktop count once under the first one's name. Listing each connection streamed one output twice, which Desktop Duplication refuses, and the stream start never finished. Tested with two cloned monitors, where the host offered one monitor and refused a request for a second
- [x] Test. On a Windows 11 host with VDD 26.12.3, one and two VDD monitors become the only active displays, the physical monitors stay off for the session, and the restore brings the earlier topology back 60 seconds after the session. A kept display stays past that delay, a later session with another size replaces it, two kept displays become one for a one display session, the host refuses five displays with the limit of four, and with `keep_virtual_displays = false` the host offers no keeping and restores after the delay. A host process killed while a kept display runs gets the earlier topology back when the service restarts. The local restore shortcut needs a physical key press, since the hook ignores injected keys, and is untested
