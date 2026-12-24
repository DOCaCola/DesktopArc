# DesktopArc for Mac

The macOS client uses Swift 6, SwiftUI, AppKit and Metal. The app compiles the [Swift interfaces](../../native/client) and imports the [C API](../../native/client/desktoparc.h) through its bridging header. The ArcClientCore target builds a static C++20 library with CMake and Ninja.

## Requirements

- macOS 15 or later with Xcode 26 and its Metal toolchain (`xcodebuild -downloadComponent MetalToolchain`)
- XcodeGen, CMake 3.24 or newer and Ninja
- Git, Bash, curl, Perl, make, patch, tar, sha256sum and shasum

## Build

```sh
cd apps/macos-client
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
Scripts/prepare-dependencies.sh
xcodegen generate
xcodebuild -project DesktopArc.xcodeproj -scheme DesktopArc -configuration Debug ONLY_ACTIVE_ARCH=YES build
```

[Dependency preparation](Scripts/prepare-dependencies.sh) builds Protobuf 3.21.12, OpenSSL 3.5.10 and Opus 1.6.1 for Intel and Apple Silicon. It builds the matching `protoc` for the build Mac, installs Boost 1.92.0 and nlohmann-json 3.11.3 headers, and exports libdatachannel with its submodules and pugixml. The initial fetch requires network access. The script checks downloaded archives and records installed file hashes. Repeating the command verifies an existing installation. Use a fresh directory when changing the recipe or building on a different architecture.

The source cache defaults to `target/native-apple-sources` under the repository root and the installed libraries to `target/native-apple-deps`. Override them with absolute paths in `ARC_SOURCE_CACHE` and `ARC_APPLE_DEPS`. The scripts look for build tools in `ARC_TOOL_DIR`, which defaults to `/opt/homebrew/bin`, followed by system directories. Pass any overrides to Xcode as build settings as well. Swift Package Manager resolves Sparkle 2.10.1 separately.

For a universal build use `ARCHS="arm64 x86_64" ONLY_ACTIVE_ARCH=NO`. The [core script](Scripts/build-core.sh) can also build the library alone. It defaults to Release and the current architecture and checks the requested slices before replacing `Build/Native/<configuration>/libDesktopArcCore.a`. Development builds can use preinstalled static libraries through `ARC_PREFIX_ARM64` and `ARC_PREFIX_X86_64`, each a semicolon-separated list of installation roots. Supply a matching host `ARC_PROTOC` when cross-compiling with those prefixes. The two source exports are still required.

## Local package

```sh
Scripts/package.sh 0.1.0 1
```

[Packaging](Scripts/package.sh) prepares the pinned dependencies, generates notices, archives both architectures and creates the application and symbol ZIPs under `Build/Packages`. It extracts them and checks signatures, both executable slices, symbol UUIDs, microphone access, version settings, the Metal library, notices, update settings and dynamic linkage. The default signature is ad hoc for local testing. The script makes no notarization submission and does not publish updates.

For a signed build set `ARC_SIGNING_IDENTITY` to the Developer ID Application identity, `ARC_TEAM_ID` to the signing team and `ARC_SOURCE_URL` to the tagged source including changes to dependencies. Set both `UPDATE_FEED_URL` and `UPDATE_PUBLIC_KEY` to enable updates. Notarization, stapling, rebuilding the distribution ZIP after stapling, release verification and feed publication remain separate steps.

## Stream captures

File > Play Stream Capture plays an H.264 or HEVC file in Annex B format through the decoding and presentation path of a session, so decoding can be tested without a host. FFmpeg creates such files.

```sh
ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 5 -c:v libx264 -bf 0 -bsf:v h264_mp4toannexb -f h264 test.h264
ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 5 -c:v libx265 -x265-params bframes=0 -f hevc test.h265
```

## Links and computer files

Links with the `desktoparc` scheme connect to the address they name, with the port optional as in the Connect to Address sheet. A link to the address of a saved computer opens that computer.

```sh
open desktoparc://studio-pc.local
open 'desktoparc://[2001:db8::20]:40410'
```

File > Export Computers saves the computer list as JSON, and File > Import Computers adds the computers from such a file. The file keeps names, addresses, pinned host keys, user names, and keyboard settings. Passwords stay in the keychain, and pairings stay with the Mac that paired, so another Mac signs in with a password first.

File > Import Computers from URL downloads such a file from a web address, so a team can share one computer list.

## Logs

The app writes to the unified log under `org.desktoparc.client`. The `core` category contains libdatachannel messages with private text. Set `DESKTOPARC_LOG` to `off`, `error`, `warn`, `info`, `debug` or `trace` to change the transport filter. It defaults to `info`.

```sh
log show --info --last 10m --predicate 'subsystem == "org.desktoparc.client"'
```

## Updates

The app updates itself through Sparkle 2 when the build names a release feed and the public key that signs it, in the build settings `UPDATE_FEED_URL` and `UPDATE_PUBLIC_KEY`. Both are empty by default, and such builds say in Settings > General that they do not update themselves. Sparkle checks the EdDSA signature of the feed and of each archive and delta before it extracts an update. On the second launch it asks whether to check automatically, and Settings > General changes that answer, turns on automatic installation, and adds beta versions. An update installed from the update window during a session waits until the last session ends ([14 Windows installers](../../design/14-windows-installers.md) sets the same rule for Windows clients).

Sparkle's tools come with the Swift package, in `SourcePackages/artifacts/sparkle/Sparkle/bin` of the derived data folder. A release follows these steps.

1. Create the key pair once on the release Mac with `generate_keys`, which prints the public key and keeps the private key in the login keychain. `generate_keys -x release-key.txt` exports the private key for offline storage, as [06 Security](../../design/06-security.md) requires.
2. Set the Developer ID and tagged source variables above. Build with the feed and public key.

   ```sh
   UPDATE_FEED_URL=https://example.org/desktoparc/appcast.xml UPDATE_PUBLIC_KEY="$PUBLIC_KEY" Scripts/package.sh 0.2.0 2
   ```

3. Notarize the signed app, staple its ticket and verify it. Put the stapled app as a zip archive into the folder that keeps the earlier archives and `appcast.xml`.

   ```sh
   ditto -c -k --keepParent DesktopArc.app releases/DesktopArc-0.2.0.zip
   generate_appcast --ed-key-file release-key.txt --download-url-prefix https://example.org/desktoparc/ releases
   ```

   `generate_appcast` adds the new version, creates deltas from earlier versions, and signs the archives and the feed. `--channel beta` puts the new version into the beta channel, which only Macs with beta versions turned on receive.
4. Upload `appcast.xml`, the archive, and the deltas to the feed's address.

A feed on `http://localhost` works for trying updates with two builds of different versions and a key made for the test.
