# Component worklist

The [design](../design/README.md) defines the requirements. The [native guide](../native/README.md) gives build and test commands. Each page names its implementation or design reference and the checks still needed.

Buildable covers project setup and dependencies. Portable means the component has a native test path. Platform checks need real devices. Integration means the component needs a caller or platform work. Required marks a Windows feature with no complete implementation here. Cross-linking alone cannot establish that a feature works.

| Component | State |
| --- | --- |
| [01 Build and dependencies](01-workspace.md) | Buildable |
| [02 Protocol and records](02-arc-proto.md) | Portable |
| [03 Device identity](03-arc-identity.md) | Platform checks |
| [04 Keyboard translation](04-arc-keymap.md) | Portable |
| [05 Clipboard](05-arc-clipboard.md) | Integration |
| [06 Audio and microphone](06-arc-audio.md) | Platform checks |
| [07 Timing and reports](07-arc-stats.md) | Portable |
| [08 Local discovery](08-arc-discovery.md) | Integration |
| [09 Transport and channels](09-arc-transport.md) | Portable |
| [10 Access and sessions](10-arc-session.md) | Integration |
| [11 Windows process boundaries](11-arc-ipc-win.md) | Integration |
| [12 Virtual displays](12-arc-display-vdd.md) | Required |
| [13 Desktop capture](13-arc-capture-dxgi.md) | Platform checks |
| [14 Windows encoders](14-arc-encode-win.md) | Integration |
| [15 Windows input](15-arc-input-win.md) | Platform checks |
| [16 Console agent](16-arc-agent.md) | Integration |
| [17 Windows service](17-arc-host.md) | Integration |
| [18 Mac client and probe](18-arc-client.md) | Platform checks |
| [19 User helper](19-arc-user.md) | Integration |
| [20 Credential provider](20-arc-credprov.md) | Required |
| [21 Broker and accounts](21-broker.md) | Portable |
