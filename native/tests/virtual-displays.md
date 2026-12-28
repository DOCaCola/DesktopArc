# Windows virtual display checks

The side-by-side preview keeps virtual displays off. It must leave the installed
host's adapter, settings directory and recovery file alone. The following
automated checks run without changing the desktop.

| CTest | Coverage |
| --- | --- |
| topology | Fake Windows configuration, headless marker, hotplug, boot change, save collision, rejected restore, source selection, sizes, scale and shortcut state |
| virtual_session | Fake driver and console, first offer, recovery, ownership, resume, replacement, cancellation, application modes, refusal and live fit |
| virtual_driver | Read-only adapter lookup, settings publication in a temporary directory and refusal of a directory that everyone can change |
| virtual_driver_directory | Permissions of a new settings directory, read access for the driver account, refusal of a link, a foreign owner and the default rights of the system drive. Requires LocalSystem and works in a temporary directory |
| split_direct | One signaling reader across track offers and idle periods, explicit end, connection loss, socket close, session timeout and bounded service shutdown |
| split_recovery | Console replacement across the service and restricted worker |

## Hardware checks pending

Run only in a dedicated test window with local recovery available. Use a single
host with exclusive access to the adapter. Record the original Windows display
configuration and verify it after each case.

1. Start with two physical displays. Select a virtual-only desktop. Verify the
   physical outputs become inactive and a second client cannot replace the
   active selection. Change size repeatedly and check that the MID and stream
   survive, including a full-screen application changing the mode.
2. End normally, interrupt the network, reconnect within 60 seconds and let a
   second interruption expire. Check adapter state and restoration in each case.
3. With the keep option allowed, leave the session and press the local restore
   shortcut. Check the same shortcut separately at the Windows lock screen.
   The simulated key sequence does not verify delivery across desktops.
4. Restart the console agent during a stream and during a layout change. Test
   external removal, a service stop and a Windows restart. Confirm restoration
   and journal cleanup before starting another test.
5. On a headless machine record the results and path counts of the active and
   all-path queries. Connect, disconnect and repeat with a physical monitor
   attached during the session. A query failure must never create a headless
   marker.
