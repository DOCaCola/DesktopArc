# 10 Licensing

DesktopArc is open source under the Mozilla Public License 2.0, MPL 2.0 for short (D13). The license covers the core, the Windows and Mac hosts, both clients, the broker, and the build scripts, which share one repository ([04 Architecture](04-architecture.md)). The Open Source Initiative approves MPL 2.0, so DesktopArc can apply for free Windows code signing through SignPath Foundation (open question 1 in the [README](README.md)). ([MPL 2.0](https://www.mozilla.org/en-US/MPL/2.0/), [OSI entry for MPL 2.0](https://opensource.org/license/mpl-2-0))

## Obligations

- The copyleft applies per file. Whoever distributes a changed DesktopArc file publishes the source of that file under MPL 2.0. New files without DesktopArc code can carry any license, even when they are compiled into the same program. ([MPL 2.0 FAQ](https://www.mozilla.org/en-US/MPL/2.0/FAQ/))
- Every binary release tells its recipients where to get the source, as section 3.2 requires. The installers, the About windows, and the release pages link to the tagged source of each release.
- Binaries may carry other terms, such as the Mac App Store license, as long as those terms leave the recipients' rights to the source intact (section 3.2). Firefox for iOS ships through the App Store under MPL 2.0. ([firefox-ios](https://github.com/mozilla-mobile/firefox-ios))
- Each source file starts with the comment `SPDX-License-Identifier: MPL-2.0`, the header the MPL FAQ recommends, and the repository root holds the license text in `LICENSE`. Exhibit A of the license lets the `LICENSE` file cover files that cannot hold a comment. ([MPL 2.0 FAQ](https://www.mozilla.org/en-US/MPL/2.0/FAQ/))
- DesktopArc leaves out the Exhibit B notice "Incompatible With Secondary Licenses". Section 3.3 then lets projects under the GPL, LGPL, or AGPL combine DesktopArc code with their own.
- Each contributor grants a patent license for their contributions, and anyone who sues over those patents loses the rights the license grants (sections 2.1 and 5.2). Patent licensing for H.264, HEVC, and AV1 stays a separate matter ([02 Streaming options](02-streaming-options.md)).
- The license grants no trademark rights (section 2.3), so the DesktopArc name and logo get their own trademark policy.
- Recipients may also use DesktopArc under any later MPL version that Mozilla publishes (section 10.2).
- Contributions come in under MPL 2.0 with a Developer Certificate of Origin sign-off on each commit. Relicensing DesktopArc under other terms later needs the consent of every contributor whose code remains. ([Developer Certificate of Origin](https://developercertificate.org/))

## What MPL 2.0 permits others

- A company can ship a closed product that contains DesktopArc files. It publishes its changes to those files and can keep its own new files closed.
- Anyone can run a modified broker as an online service and keep the changes private, because the MPL's conditions apply when software is distributed. AGPL-3.0 adds a condition for software that users reach over a network, and open question 13 asks whether the broker should use it. ([GNU AGPL-3.0](https://www.gnu.org/licenses/agpl-3.0.html))

## Dependencies

New libraries need a permissive license or MPL 2.0. Platform frameworks and runtimes from Apple and Microsoft are the exception. GPL code stays out, because a release that contains it can only be distributed under the GPL as a whole.

| Component | License | Use in DesktopArc |
| --- | --- | --- |
| VDD | MIT | Bundled as the signed upstream release |
| str0m | MIT or Apache-2.0 | WebRTC transport in the core |
| libwebrtc through LiveKit's Rust SDK | BSD-3-Clause and Apache-2.0 | Alternative transport if spike S3 rules out str0m |
| UniFFI and uniffi-bindgen-cs | MPL-2.0 | Bindings from Rust to Swift and C# |
| windows-rs | MIT or Apache-2.0 | Windows APIs from Rust |
| objc2 | MIT | Apple frameworks from Rust |
| C#/WinRT | MIT | Windows Runtime projections for the Windows client |
| .NET 10 | MIT for the source, .NET Library License for Microsoft's Windows builds | Windows client |
| Windows App SDK with WinUI 3 | MIT for the source, Microsoft Software License Terms for the NuGet package and the runtime | Windows client interface |
| `nvEncodeAPI.h` | MIT | NVENC interface. The encoder ships with the NVIDIA driver |
| AMF headers | MIT | AMF interface. The encoder ships with the AMD driver |
| Intel VPL headers | MIT | Intel VPL interface. The runtime ships with the Intel driver |
| OpenH264 | BSD-2-Clause | Software encoder, used as the binary downloaded from Cisco, which carries Cisco's patent coverage |
| Inno Setup | Inno Setup License, a permissive license that allows commercial use | Builds the Windows setup programs and ships inside them as Setup's runtime ([14](14-windows-installers.md)) |
| libopus | BSD-3-Clause | Audio encoding and decoding |
| mdns-sd | Apache-2.0 or MIT | mDNS responder on Windows hosts ([15](15-local-discovery.md)) |
| simple-dns | MIT | One-shot mDNS queries from both clients |
| vigem-client | MIT | Virtual game controllers on Windows hosts through a ViGEmBus driver that the user installed ([11](11-keyboard-cursor-and-game-mode.md)) |
| Sparkle | MIT, with parts under BSD-2-Clause, MIT, and zlib licenses | Updates of the Mac client |
| coturn | BSD-3-Clause | Runs on DesktopArc's relay servers and ships to no user |
| screen-relay | Apache-2.0, with an engine that links x264 under GPL-2.0-or-later | Measurement baseline in spike S1, its engine code stays out |
| OpenRDP | Apache-2.0 and MIT | Reference for the Mac host |
| Sunshine, Moonlight | GPL-3.0 | Design reference only |

Licenses come from each project's repository, crates.io entry, or NuGet package, checked on 3 December 2026, for mdns-sd and simple-dns on 5 December 2026, and for Sparkle on 11 December 2026. ([.NET license information](https://github.com/dotnet/core/blob/main/license-information.md), [Windows App SDK package license](https://www.nuget.org/packages/Microsoft.WindowsAppSDK/2.7.0/license))

Inno Setup's license allows use for any purpose and asks redistributions to keep its copyright notice and web addresses, for example in About boxes. Its authors ask commercial users to buy a commercial license and state that it is not strictly required. They count for-profit organizations and individuals with more than USD 5000 in annual revenue as commercial users, donations to open source projects included, and count each CI machine that runs the compiler as one user. DesktopArc buys a license once its income passes that threshold (open question 21 in the [README](README.md)). The Inno Setup License is not on the Open Source Initiative's list, so SignPath confirms that Inno Setup's runtime inside the setup programs is acceptable, together with the Microsoft runtimes. ([Inno Setup License](https://jrsoftware.org/files/is/license.txt), [Inno Setup commercial licenses](https://jrsoftware.org/isorder.php))

## Code signing through SignPath Foundation

SignPath Foundation signs Windows releases of open source projects at no cost. The certificate is issued to SignPath Foundation, which makes SignPath Foundation the publisher Windows shows for DesktopArc's installers and executables. Open source remote desktop projects such as CrossDesk and BMuster sign their Windows releases this way, and NETworkManager shows that SignPath signs C# apps on .NET. macOS releases still need Developer ID signing through Apple (open question 3 in the [README](README.md)). ([SignPath Foundation conditions](https://signpath.org/terms.html), [CrossDesk](https://github.com/kunkundi/crossdesk), [BMuster](https://bmuster.com/), [NETworkManager](https://github.com/BornToBeRoot/NETworkManager))

| SignPath Foundation condition | Consequence for DesktopArc |
| --- | --- |
| An OSI-approved license for every component, no commercial dual licensing, and no proprietary component apart from system libraries | Every part of the signed packages is open source, the apps have no closed edition, and the broker stays in the open repository. SignPath confirms before the application that Microsoft's Windows builds of .NET and the Windows App SDK runtime are acceptable in the Windows client |
| A released project whose download page describes its functionality | The first public Windows release ships unsigned with a download page that describes the host and the clients, and DesktopArc applies afterwards |
| Binaries built from the repository in a verifiable way, and a manual approval for every release | Release builds run in CI from tagged commits, and an approver releases each signing request |
| Signing only binaries built from the project's own source | DesktopArc signs its own executables and installers. VDD ships with its upstream signature. A DesktopArc fork of VDD can be signed as a visible fork based on signed upstream branches, with every change reviewed |
| Multi-factor authentication and named authors, reviewers, and approvers | The team uses multi-factor authentication on GitHub and SignPath and names its roles in the code signing policy |
| A privacy policy for data sent to systems the user did not specify, shown during installation, with an installation option to turn that off | The installer shows the privacy policy for the broker, the relays, and update checks, and offers a direct-mode-only installation with all three off |
| Warnings before system changes, and an uninstaller | The installer lists the service, VDD, the firewall rules, and the SAS policy before it applies them, and the uninstaller removes all of them |
| A "Code signing policy" section on the home page and the release pages | The section credits SignPath, names the team roles, and links the privacy policy |

## Alternatives

| License | Closed products built on DesktopArc | Modified broker run as a service | SignPath Foundation | Code from GPL projects such as Sunshine |
| --- | --- | --- | --- | --- |
| MPL 2.0 | Allowed, with changes to DesktopArc files published | Changes may stay private | Eligible | Excluded |
| Apache-2.0 or MIT | Allowed, and changes may stay private | Changes may stay private | Eligible | Excluded |
| GPL-3.0 | Only as GPL-3.0 software | Changes may stay private | Eligible | Usable |
| AGPL-3.0 | Only as AGPL-3.0 software | Changes go to the service's users | Eligible | Usable |
| Proprietary license | Only with a license from DesktopArc | Only with a license from DesktopArc | Not eligible | Excluded |

In 2010 the Free Software Foundation found the App Store's usage rules in conflict with the GPL, which makes a Mac App Store release of the client uncertain under GPL-3.0 and AGPL-3.0. ([More about the App Store GPL enforcement](https://www.fsf.org/blogs/licensing/more-about-the-app-store-gpl-enforcement))

MPL 2.0 keeps changes to DesktopArc's own files open in every product built on them, lets companies combine DesktopArc with their own code, allows a Mac App Store release of the client, and matches the license of UniFFI, which DesktopArc already uses.
