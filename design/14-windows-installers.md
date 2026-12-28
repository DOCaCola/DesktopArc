# 14 Windows installers

DesktopArc installs on Windows with setup programs built by Inno Setup, for the host and for the client. Inno Setup is an open source installation builder that Visual Studio Code and Git for Windows also use. It builds 64-bit installers for x64 and Arm64, supports installations with and without administrator rights, and signs Setup, the uninstaller, and chosen files during compilation. Inno Setup 7.1.1 is the current release. ([Inno Setup](https://jrsoftware.org/isinfo.php), [Inno Setup 7 revision history](https://jrsoftware.org/files/is7-whatsnew.htm))

## Setup programs

| Setup program | Installs | Rights | Architectures | Phase |
| --- | --- | --- | --- | --- |
| DesktopArc Host Setup | arc-host service, arc-agent, arc-user, the host's tray app, VDD as an optional component | Administrator, for all users | x64, Arm64 once VDD's Arm64 package passes testing | 1 |
| DesktopArc Client Setup | The Windows client with its Rust render engine | Without administrator rights for the current user, or with them for all users | x64 and Arm64 in one setup program | 2 |

Host and client ship as separate setup programs, because the host needs administrator rights and the client does not. A computer that is host and client runs both. The two scripts live in `installers/windows` and share include files for version information, branding, signing, and translations.

## Host setup

### Components and wizard

| Component | Selected by default | Contents |
| --- | --- | --- |
| Host service | Yes, fixed | arc-host, arc-agent, arc-user, the tray app, the firewall rules, the software SAS generation policy |
| Virtual displays | Yes | VDD's signed driver-only package ([03](03-virtual-display-driver.md)) |

- A wizard page lists every system change before Setup applies it, which covers the service, the restricted network account, VDD, the firewall rules, the SAS policy and optional console sign-in, as SignPath Foundation's conditions require ([10](10-licensing.md)).
- A wizard page shows the privacy policy for the broker, the relays, and update checks, and offers direct mode only, with all three off ([10](10-licensing.md)).
- The same page lists advertising on the local network with its own checkbox, selected by default ([15](15-local-discovery.md)).
- A last page shows the host's pairing code or opens the tray app for sign-in to an account.

### System changes through arc-host

Inno Setup copies files and writes registry entries itself, and has no built-in steps for Windows services, device nodes, or firewall rules. Setup therefore runs `arc-host.exe install` after copying the files, with the selected components as arguments, and the uninstaller runs `arc-host.exe uninstall` before it removes files.

| Step | Done by `arc-host install` |
| --- | --- |
| Service | Registers arc-host as an automatic service under LocalSystem with recovery actions, and starts it at the end |
| VDD | Verifies the package hash, stages it with [`SetupCopyOEMInfW`](https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupcopyoeminfw), creates the `Root\MttVDD` device node through SetupAPI, leaves the device disabled, and records whether VDD was present before ([03](03-virtual-display-driver.md)) |
| Firewall | Adds inbound rules for arc-network on UDP 40401 to 40499 and arc-host on TCP 40400. Removes the old application rule for UDP 5353 ([05](05-connectivity-and-protocol.md), [15](15-local-discovery.md)) |
| SAS policy | Enables software SAS generation for services ([06](06-security.md)) |
| Console sign-in | Registers the optional DesktopArc credential provider and COM server |

### Host command line

The C++ host implements these operations in [installation.cpp](../native/host/installation.cpp). The first install has no `host.toml`. It must choose whether to include virtual displays. On upgrade, omitting a choice keeps the existing setting. Setup passes only choices the user changed. It rejects conflicting options and incomplete package arguments before changing the system.

| Choice | Enable | Disable | First install default |
| --- | --- | --- | --- |
| Virtual displays | `--vdd-package DIR --vdd-sha256 HASH` | `--no-vdd` | Explicit choice required |
| Local advertising | `--advertise` | `--no-advertise` | On |
| Windows console sign-in | `--console-sign-in` | `--no-console-sign-in` | Off |

Console sign-in requires `arc_credprov.dll` next to the host. Setup checks for the DLL before writing anything. When no choice is supplied on upgrade, the actual Credential Providers entry determines whether to refresh the COM server path. A stale record alone cannot enable sign-in. Disabling sign-in removes both the provider and its COM class.

The settings commands `arc-host vdd add --package DIR --sha256 HASH` and `arc-host vdd remove` use the same driver steps as Setup. The pin covers the flat package in filename order. For each file the SHA-256 input includes the UTF-8 name, one zero byte, its length as an unsigned 64-bit little-endian integer and its contents. Setup checks a private copy and requires a single INF. Existing third-party devices and pre-existing packages remain outside DesktopArc ownership.

On the first install Setup starts the service with a one-time argument. LocalSystem opens any existing identity first. Only if the key, pairings and audit log are absent can the first start create a key. The host prefers the TPM and records the reason when it uses DPAPI. An unreadable key stops startup. Setup waits up to 30 seconds for the service to report Running. A stopped service reports its exit code and the host log location immediately.

The protected host directory contains `install-state.json`. It records the firewall rule names, original SAS policy if changed, ownership of the virtual adapter, published INF and package hash, service registration and provider registration. The worker account has its own identity record. Each step logs its progress. A failed install unwinds newly acquired resources, restores edited settings and restarts a service that it stopped. Uninstall attempts all removal steps, reports failures together and retains failed steps for a retry. It removes all three DesktopArc firewall names, including the obsolete discovery rule. It keeps host settings, keys and pairings.

### First install and service startup tests

- Install on a clean Windows machine with a working TPM. Check the real service log for the TPM store and verify the same fingerprint after a restart and an upgrade.
- Repeat on a clean machine without a TPM. Verify that the log names DPAPI and explains the provider failure. Check that the fingerprint survives both a restart and an upgrade.
- Observe Setup waiting for the real service to reach Running on first install and upgrade. On a disposable snapshot, check that an unreadable key stops startup without replacement and that Setup reports the exit code and dated log path. Check the 30-second limit with a delayed start.

### Driver trust and removal tests

Run these checks on a clean Windows test machine with a known recovery path. Record the Windows version, package version, actual catalog signer, SetupAPI error codes and relevant entries from `%SystemRoot%\inf\setupapi.dev.log`.

- With a publisher of unknown trust, run interactive Setup as an administrator. Test accepting and declining the Windows prompt on separate clean snapshots. [Windows checks the signature and publisher](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/signature-categories-and-driver-installation) before staging. [SetupCopyOEMInf stages the package](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/preinstalling-driver-packages). Check for UI at staging and again when binding to the new device. Do not assume the first call is the only one that can prompt.
- Repeat with a trusted publisher, then repeat both cases with unattended Setup. Verify an unattended run cannot hang behind a prompt. Inno Setup's silent switches alone do not control Windows driver UI. [INSTALLFLAG_NONINTERACTIVE](https://learn.microsoft.com/en-us/windows/win32/api/newdev/nf-newdev-updatedriverforplugandplaydevicesw) covers only the update call and may leave an indeterminate device state when UI is required. The interactive host leaves that flag off so Windows can prompt at either step. The future Setup program must decide how to handle publisher trust and non-interactive operation across both calls, including refusal and cleanup. This remains open.
- Check removal with another installed device using the package, including a disconnected device. [SetupUninstallOEMInf](https://learn.microsoft.com/en-us/windows/win32/api/setupapi/nf-setupapi-setupuninstalloeminfw) checks non-present devices too. Never force deletion. Preserve the published INF name in the install record and report that another display device still uses the driver. Setup must still remove the program files after the service has been removed. Keep the record for a later cleanup retry. Verify that unrelated packages and devices survive.

### Upgrades

- Every release keeps the same `AppId`, so a new Setup upgrades in place and keeps settings, device keys, and pairings, which live under `ProgramData`.
- In its `PrepareToInstall` step, Setup ends active sessions with a notice to connected clients and runs `arc-host stop` before replacing files. The command succeeds if the service is absent or stopped. Otherwise it requests a normal stop and waits up to 30 seconds. Install and uninstall use that same stop operation. The service keeps its 30-second preshutdown budget and restart delays of 3, 15 and 30 seconds.
- `arc-host install` runs again after the upgrade and changes only what differs, such as a newer VDD package.

## Client setup

- By default Setup installs for the current user under `%LOCALAPPDATA%\Programs\DesktopArc` without administrator rights. With `PrivilegesRequiredOverridesAllowed`, users and administrators can choose an installation for all users under `Program Files`.
- The client ships self-contained, with .NET 10 and the Windows App SDK inside the application folder, so Setup installs no runtime and needs no download ([09](09-languages.md)). Spike S6 checks that the self-contained WinUI 3 build runs on a clean Windows installation.
- Setup registers the `desktoparc:` URL scheme for share links and adds Start menu entries. It closes running clients through the Restart Manager before an upgrade.

## Silent installation

Both setup programs accept Inno Setup's standard parameters, such as `/VERYSILENT`, `/SUPPRESSMSGBOXES`, `/NORESTART`, `/COMPONENTS`, `/TASKS`, `/DIR`, and `/LOG`. The host setup adds parameters of its own.

| Parameter | Effect |
| --- | --- |
| `/DIRECTONLY` | Direct mode only, with broker, relays, and update checks off |
| `/ENROLL=token` | Enrolls the host in an account or organization with a token from the broker, Phase 2 |
| `/NOVDD` | Leaves out the virtual display component, the same as deselecting it |
| `/NOADVERTISE` | Turns off advertising on the local network, the same as clearing its checkbox |

Organizations deploy both setup programs as Win32 apps through Intune or other software distribution tools with these parameters. Whether DesktopArc also needs an MSI package for Group Policy deployment stays open until Phase 5 (open question 20 in the [README](README.md)).

## Updates

The updater downloads the next setup program, checks the signed update manifest and the file hash ([06](06-security.md)), and runs Setup with `/VERYSILENT /SUPPRESSMSGBOXES /NORESTART`. On a host the service starts Setup as a separate process, so the update continues while Setup stops the service. On a client the update waits until no session is open.

## Signing

Setup signs during compilation through Inno Setup's `SignTool` directive. Setup, the uninstaller, Setup's temporary self-copies, and DesktopArc's own files marked with the `sign` flag carry signatures that way. Inno Setup's documentation warns that signing Setup only after compilation leaves those temporary self-copies unsigned, which security software such as Microsoft Defender's attack surface reduction rules can block. ([SignTool directive](https://jrsoftware.org/ishelp/topic_setup_signtool.htm))

- With an Authenticode certificate of its own, the `SignTool` command calls `signtool.exe` with the certificate and a timestamp server (open question 2 in the [README](README.md)).
- With SignPath Foundation, each signing request needs a manual approval ([10](10-licensing.md)). The release build therefore signs every DesktopArc binary in one request before compiling, and the `SignTool` command submits Setup and the uninstaller with SignPath's command-line client. The first signed release finds how many approvals one compile needs.
- VDD keeps its upstream signature, and Setup copies its package unchanged.
