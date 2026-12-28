<!-- SPDX-License-Identifier: MPL-2.0 -->
# DesktopArc native components

[CMake](CMakeLists.txt) builds the C++20 core, client, broker, simulator and Windows host programs. It compiles the [shared protocol](proto/desktoparc.proto) and private [worker messages](core/worker.proto) with protoc. The [Mac application](../apps/macos-client/README.md) compiles Swift wrappers, imports the [client API](client/desktoparc.h) and links the [static client archive](cmake/AppleClient.cmake). The [worklist](../worklist/README.md) tracks missing functions and hardware validation.

## Windows x64

Run `bash native/tools/windows.sh` from the repository root in MSYS2 UCRT64. Put Git, curl, Perl, make, GNU patch, tar, Ninja, Windows CMake and Windows Python 3 on PATH. Use the MSYS2 patch package so it resolves the same temporary directory as Bash.

The script downloads LLVM MinGW UCRT and pinned dependencies, builds the native targets and lists the tests. Set `ARC_WINDOWS_BUILD` and `ARC_SOURCE_CACHE` to choose output and source directories, and `ARC_JOBS` to limit parallel builds. With the default paths, run the ordinary tests with

```sh
ctest --test-dir target/native-windows/build-x86_64 --output-on-failure -E '^(screen_capture|encoders)$'
```

Reserve `screen_capture` for an idle desktop because it moves the pointer. The `encoders` test exercises the GPU. The process isolation tests require a separate LocalSystem runner.

### Windows HEVC 4:4:4

The Windows build scripts verify the [NVENC and Intel VPL headers](tools/encode-headers.sh) before compiling. The GPU driver supplies each runtime. For a manual CMake build, run `bash native/tools/encode-headers.sh "$cache/video"` and pass `-DARC_VIDEO_HEADERS="$cache/video"`.

The [encoder catalog](encode/encoders.cpp) probes the capture adapter for HEVC Range Extensions at 8 and 10 bits. [NVENC](encode/nvenc.cpp) uses CUDA to copy the three full-size planes produced by the [shader](encode/yuv444.hlsl). [Intel VPL](encode/vpl.cpp) takes AYUV from the video processor or 10-bit Y410 from the shader. SDR uses BT.709 and HDR uses BT.2020 with PQ. The host offers 4:2:0 through Media Foundation independently of either driver API.

Run `encoders-test.exe --444` to exercise only the available 4:4:4 encoders. Exit code 77 means none were available. The [test](tests/encoders_windows.cpp) draws synthetic pictures, checks random access with repeated parameter sets, changes bitrate and requests a refinement. A 10-bit encoder also gets an HDR test pattern. Set `ARC_HEVC_SAMPLES` to an existing scratch directory to write the last keyframe for each adapter, depth and dynamic range. Inspect the files with `ffprobe -show_streams`. The [concurrent copy test](tests/encoder_overlap.py) submits capture copies on the immediate context while the hardware worker encodes. With FFmpeg on PATH, it decodes every output frame and compares the color bars to the input. The [VPL parameter test](tests/vpl_parameters.cpp) runs without an Intel GPU and checks the requested profile, geometry, rate scaling and rejection of substituted formats.

### Windows credential provider

The [credential provider](credprov) builds as `credprov/arc_credprov.dll`. The COM class is registered with the Apartment threading model. Enable it with the optional `--console-sign-in` host installation choice.

Run `ctest --test-dir <build> -R '^credential_provider(_timeout)?$' --output-on-failure` as an ordinary user. The [test](tests/credential_provider.cpp) loads the production DLL by path, asks its COM factory for a provider and inspects the idle state. Only the fixture DLL receives `Advise`. It differs in the pipe name alone. The stand-ins use a process-specific pipe, synthetic credentials and a COM-only wait. They neither register the class nor submit a real logon. The timeout test exercises the full 50-second deadline twice, including a stalled COM apartment. For an idle COM check alone, run `credential-provider-test.exe <absolute path to the production DLL>`.

The service and provider use the same Windows account. The provider verifies that account on the server end before sending `ready`. Each offer owns a separate credential. The provider clears its input, decoded fields and account on use or withdrawal. Temporary copies inside the JSON parser are not cleared. A successful serialization writes directly into a COM allocation whose ownership passes to LogonUI. The test caller clears this allocation before freeing it.

The advising apartment detaches the event sink on shutdown and signals the worker without joining it. The DLL stays loaded for the life of the process. A worker sends the result before requesting a refresh and waits at most two seconds for the write. A subsequent worker waits for earlier workers to exit before sending `ready`.

### Required Windows LocalSystem tests

Run the following tests on an isolated Windows runner after each change to the host, agent, worker or their dependencies. An administrator session still skips these tests. Exit code 77 means skipped. Require every test in the table to pass.

| CTest name | Executable relative to the build directory |
| --- | --- |
| `virtual_driver_directory` | `virtual-driver-test.exe --service` |
| `host_dial_service` | `host-dial-test.exe --service` |
| `console_sign_in_service` | `console-sign-in-test.exe --service` |
| `routed_session_service` | `routed-session-test.exe --service` |
| `worker_process` | `ipc/worker-process-test.exe` |
| `worker_bridge` | `worker-bridge-test.exe` |
| `split_direct` | `split-direct-test.exe` |
| `split_media` | `split-media-test.exe` |
| `agent_ipc` | `ipc/agent-ipc-test.exe` |
| `console_commands` | `console-commands-test.exe` |
| `host_store` | `identity/host-store-test.exe` |
| `user_session_service` | `user-session-test.exe --service` |
| `user_helper` | `user-helper-test.exe --service <path to arc-user.exe>` |

The [console sign-in test](tests/console_sign_in.cpp) runs a stand-in provider on an isolated pipe. The [routed session test](tests/routed_session.cpp) needs `arc-network.exe` beside it. Both launch a restricted worker with the installed DesktopArcNetwork account. Neither contacts LogonUI.

The [host dial test](tests/host_dial.cpp) needs an installed DesktopArcNetwork account for its service variant. Stage the test executable in a protected directory readable by that account. The test launches a separate restricted worker using the installed account through the normal host launcher. It reads the machine proxy setting, serves a local PAC file through loopback and uses an isolated certificate chain engine. It makes no WPAD request and changes no trust store, proxy setting or enrollment. Run `host-dial-test.exe` without arguments for the same checks as the current user.

The [helper test](tests/user_helper.cpp) starts the built `arc-user.exe` through the supervisor of the host and waits for its greeting. Someone must be signed in at the console, otherwise it is skipped. The helper runs in that session as a new standard account named `DesktopArcHelper`, because it clears its Send To entries and paste directory at startup. The test removes the account and its profile afterwards. It stops if the account already exists. After an interrupted run, delete the account and its profile by hand. The directory of `arc-user.exe` must be readable by Users.

For a local run, stage the reviewed executables and `arc-user.exe` together in an administrator-controlled directory readable by LocalService and Users. Start a demand-start test service as LocalSystem through the Service Control Manager. The test service launches each executable with the arguments in the table in session zero, waits for completion and records stdout, stderr and the exit code. Fail the run on a missing executable, timeout or any nonzero exit. Remove the test service and staging directory afterwards. Keep the installation and its keys out of the test directory.

On a dedicated CI runner whose agent service already runs as LocalSystem, use a protected build tree and run the same set directly.

```sh
ctest --test-dir target/native-windows/build-x86_64 --output-on-failure --no-tests=error -L localsystem
```

Check the test count and the skipped section even when CTest exits successfully.

## Linux

Run these commands from the repository root with Git, Bash and Docker installed.

```sh
bash native/tools/linux.sh release
bash native/tools/linux.sh sanitize
bash native/tools/timing.sh
bash native/tools/path-tests.sh
```

The runner downloads Boost 1.83 and toml++ 3.4 headers using the image package index and extracts them without installation. The first invocation builds the [test image](linksim/Dockerfile) and records its local image ID. [Preparation](tools/prepare.sh) exports the pinned libdatachannel tree and its libjuice, libsrtp, plog and usrsctp submodules. It applies the relay policy, [numeric ICE address](cmake/numeric-ice.patch) and [host interface](cmake/host-candidates.patch) changes from `cmake/`. The [XML export](tools/xml.sh) fetches only the pinned pugixml 1.16 implementation, headers and MIT license for the IGD client. The build verifies the exported file hashes. Configuration and compilation run offline. The build mounts the native sources and schema read-only. CTest uses a temporary internal bridge. The sanitizer build instruments the project code with AddressSanitizer and UndefinedBehaviorSanitizer.

Outputs are under `target/native-linux`. Set `ARC_BUILD` to an absolute directory to choose a different build root. Use a new directory when changing the image, pins or patches. Keep the image ID and package versions with performance measurements. The base images are pinned. The package repositories can change over time.

- Each build records compiler, CMake and protoc versions in `release.versions` or `sanitize.versions`. The corresponding `.linkage` file contains executable hashes and dynamic library dependencies.
- The [timing harness](tools/timing.sh) correlates pacer release, track submission, queue acceptance, UDP send or stream write and arrival using transport sequence numbers. Each mode sends 1,000 paced packets then an intentionally overloaded burst of 600. Only the diagnostic binary wraps the socket and TLS calls.
- The [path harness](tools/path-tests.sh) uses disposable Linux containers with an internal network and NET_ADMIN in their network namespaces. Run the wrapper from the repository root. The inner scripts change firewall rules in those containers. They exercise retransmission, forced relay paths, candidate publication during renegotiation, invalid credentials and certificates, fresh peers after tunnel loss and consent expiry. A separate network namespace with no external interfaces exercises dual-stack host gathering across interface changes, shared IPv6 prefixes and candidate list limits. The optional argument is an absolute path to the instrumented comparison simulator for mixed-peer checks. Its synthetic pictures must begin with a valid first slice, because the receiver looks for the start of a keyframe.
- [Matrix analysis](tools/matrix.py) compares the full standard scene against exact reference means. All profiles have six common requirements for scrolling and six for video. Higher displayed frame rate and useful throughput are better. Lower p99 frame interval, mean age, p95 age and frozen time are better. A deficit anywhere fails the comparison, even if another metric improved. Recheck noisy results on an idle machine before drawing conclusions about the cause.

Save the reference once, using a complete set of 5 LAN, 5 long-path, 20 VPN and 20 competing-download runs. Supply a separate instrumented reference only when the stock executable lacks the frame log. It then provides useful throughput, p99 frame interval and frozen time. Use stock for the other three common metrics. The comparison exits with status 1 for a regression, missing result or invalid run. Keep the summary and raw inputs together.

```sh
python3 native/tools/matrix.py "$STOCK" --payload-reference "$INSTRUMENTED" --freeze reference.json
python3 native/tools/matrix.py "$CANDIDATE" --compare reference.json > comparison.json
python3 native/tools/matrix.py --suite extended --plan
python3 native/tools/matrix.py "$EXTRA_STOCK" --suite extended --payload-reference "$EXTRA_MEASURED" --freeze extended.json
python3 native/tools/matrix.py "$EXTRA_CANDIDATE" --suite extended --compare extended.json > extended-result.json
```

For a controlled recovery diagnostic use `bash native/tools/linksim.sh run fixed-outages standard SEED`. The sender-side filter drops outgoing UDP for half a second at 10, 16, 28 and 34 seconds after the first original video packet. Each completed interval logs the first and last dropped packet times and the first subsequent admitted packet time in microseconds, plus total, primary video and repair counts. The queue and path delay follow this filter. Use the same filter binary with both endpoint combinations. The random downlink outages benchmark remains separate.

For the burst suite use `bash native/tools/linksim.sh run burst-loss standard SEED` with seeds 1–20 for each executable. Select `--suite burst` for both freeze and comparison. Use the same native emulator for all peers. The filter drops 2, 4, 8 and 16 consecutive original video packets at 9, 12, 15 and 18 seconds of media time. It repeats at 27, 30, 33 and 36 seconds. Repairs pass through. The scorer checks all 60 drops including sequence wrap. It measures time from each first drop to the first eligible affected or newer frame in that motion phase before the next burst. The sender log must confirm frame identity, size and timestamp. Each of the four mean recovery times per phase must be at or below its instrumented reference. Missing recovery blocks the comparison. The simulator measures frame eligibility before decoding.

For the [file workload](linksim/competition.cpp), run `bash native/tools/linksim.sh run file-busy standard SEED` with seeds 1–20. Select `--suite files` at freeze and comparison. All endpoints need this mode. The C++ sender divides the path between video and files with the [sharing rule](core/bulk_share.hpp). The simulator sends generated 64 KiB chunks over the reliable files channel, verifies every byte in memory, acknowledges each MiB and cancels in order after 40 seconds. This isolates network competition from filesystem throughput. Video, file data, 800 reliable key events and clock probes at 10 Hz during the transfer and 1 Hz afterwards share one peer connection. Each motion phase requires file throughput at least as high as its reference. Require mean and p99 delays no higher for input from actual submission, input from scheduled time and control round trip. Input arrival is measured when the host application reads the record. The test never injects input into an OS.

The Linux simulator links a [sendto wrapper](linksim/socket_trace.c). For every profile, a failed system call emits `sendto_error` with monotonic nanoseconds, errno, requested bytes, queued bytes and send-buffer capacity. An unavailable socket measurement is -1. A rejected video write emits `rtp_rejected` with monotonic nanoseconds, ICE state, track-open flag, original-packet flag, pacer backlog and estimated kb/s, then ends the attempt. Only the file workload activates successful-packet timing. It uses one monotonic clock for the instant before transport submission and for successful socket writes. It matches each primary frame's 90 kHz timestamp, excluding retransmissions, and records the first and final packet completion. A frame that a keyframe replaced has no final packet, and the scorer accepts it only in front of a keyframe. The measurement includes packetization and queueing. It ends when the kernel accepts the datagram. Both mean and p99 times to each write must match or beat the reference. Failed writes and missing markers, input, replies, or file chunks invalidate the run. Cross-peer input times require the emulator's shared system clock.

For the extended suite use 20 seeds each for Wi-Fi stalls, roaming, power save, uplink loss, outages and competing VPN traffic, plus five for capacity steps. Rotate build order within each seed. Use one lane on a machine free of builds and other benchmarks. Keep the timer probes outside the sessions. Save every attempt. Use `--profile NAME` with the same suite for both freeze and comparison to evaluate one profile independently. All profiles must pass. An incomplete profile blocks acceptance.

The scorer checks a recorded wake after power-save initialization and continuous one-second traffic reports from both ends of a competing download, with nonzero traffic in both motion phases. It takes the longest intervals and the frozen time from the frame logs. A motion phase starts and ends with a wait, so a picture that stays frozen until the end of a phase counts. Frozen time adds up all waits of at least 180 ms. A stock build without frame logs cannot provide these values, so they come from the instrumented reference.

## Standalone link simulator

Build from the repository root with the Linux prerequisites. Recorded profiles also require curl and shasum. Their [checksums](tools/traces.sha256) pin all ten data files. For comparisons use a fresh results directory and supply absolute paths to trusted Linux binaries.

```sh
bash native/tools/linksim.sh build
bash native/tools/linksim.sh profiles
bash native/tools/linksim.sh run wifi-powersave scroll 3
bash native/tools/linksim.sh run cable-busy video 7
bash native/tools/linksim.sh run lte-verizon-short desktop 4
bash native/tools/linksim.sh compare standard "lan long-240" "1 2" native="$PWD/target/native-linux/release/arc-linksim"
bash native/tools/linksim.sh summarize "$PWD/target/native-linux/linksim/results/native"
```

The runner uses the build image with an internal bridge, the TUN device, NET_ADMIN and SYS_ADMIN to create nested network namespaces. Run only trusted builds in a disposable Linux environment. The power-saving model uses the Linux netfilter queue interface directly. The harness waits for queue readiness and checks the traffic generator for busy profiles. Use `LINKSIM_WORK` and `LINKSIM_RESULTS` to change the trace cache and report roots, `LINKSIM_SENDER` and `LINKSIM_RECEIVER` for different peers, and `LINKSIM_JOBS` for independent seed lanes. Use a single lane for measurements.

The [Annex B sender](core/annex_b.cpp) takes H.264 and HEVC access units with three-byte or four-byte start codes, including mixed widths within a frame. The receiver normalizes both to four bytes. Header-only end-of-sequence and end-of-stream units are preserved. It writes each NAL or fragment straight into the RTP packet and reserves space for the transport sequence extension before enqueueing. An invalid unit or a batch that exceeds queue capacity rejects the whole frame. The [packetization test](tests/packetization.cpp) compares complete packets to libdatachannel using the same SSRC, timestamp and initial sequence number, then reassembles them. AV1 continues to use the libdatachannel temporal unit packetizer.

Each sender trace includes a `pacer_backlog` record before an admitted frame. Divide eight times the byte count by the rate in kb/s to obtain the pending send time in milliseconds. This measures the local pacer immediately before admission. It excludes the new frame, kernel queue and network. Capture pauses when its shared send budget exceeds 50 ms of debt and resumes when that debt clears. Idle credit is capped at 100 ms. The backlog trace is diagnostic. Charging it again would count a frame twice.

The [pacer](core/pacer.cpp) repairs lost packets as long as that costs less than a new keyframe. When the repairs that wait for one video source exceed the payload of its last keyframe, or the receiver asks for a packet that is no longer kept, everything that waits for that source is dropped and the caller has to encode a keyframe. A keyframe request does the same, unless the last keyframe is still on its way. The dropped bytes return to the capture budget. Requests for anything before the last keyframe are ignored. Packets get their sequence numbers when they leave, so dropping them leaves no gap. With several displays, the one with the least waiting data goes first, so a small picture never waits behind a large one of another display. The comparison excludes the two-byte original sequence number of a repair, which the shared pacing budget still charges.

Reports about received packets stop when the path stalls. Pictures captured during a stall would wait behind the packets that are stuck, so capture pauses. A report is overdue half a second and the lowest round trip after the oldest packet it should cover, or 100 ms and a round trip after the last report that covered a new packet, whichever is later. From then on the pacer repeats the last packet, every 50 ms at first and less often as the stall lasts. The report about such a probe covers everything before it, and the probe shows the receiver what is missing.

A Wi-Fi adapter in power saving mode may sleep when it hears nothing for some time. The access point then holds the next picture until the adapter wakes for a beacon. While a picture waits for the capture budget and the pacer is empty, call `Reports::keep_awake` before each wait. Once the receiver has got nothing for 20 ms, the next flush sends an empty receiver report of eight bytes. The time counts from the last packet plus the queueing delay in the newest report, so a path that still delivers packets gets no extra ones. With several displays one of their reports is enough. The [simulator's sender](linksim/main.cpp) shows the calls in order.

Video uses 90% of the estimate. This falls to 88% as the queueing delay, averaged over about a second, rises from 5 to 15 ms, so that a queue on the path can drain. `Feedback::reserve` returns the part to leave free. Pass it to `Capture::set_rate` with every new estimate.

The `repair_totals` trace contains the frame ID, cumulative original and retransmitted payload bytes, cumulative discarded repair count and bytes, and currently queued repair payload bytes. Subtract successive cumulative values to measure activity between admissions.

Both peers keep the per-frame trace in memory and write it once the scene and repair period end. The controlled-loss fixture sets ARC_LIVE_FRAME_LOG because it stops the peers before the scene finishes. Each frame_path record gives frame ID, capture stamp, enqueue completion, effective release deadline of the first original packet, first send call and last original send return, in microseconds on the capture timeline. Zero means the event has not happened. Each repair_tx record contains the original frame ID, the original RTP sequence number and the pacer release time in microseconds on the same timeline. The call boundaries measure the application handoff to libdatachannel. Kernel transmit times require a socket trace. Each rate_sample records the controller's update and idle-exit times in milliseconds, sent, acknowledged, fast and capped delivery estimates in bits per second and queue delay in milliseconds.

A `delay_trigger` record identifies each delay cut by update time, scaled trend, adaptive threshold and flags for trend overuse, high queue and a severe delivery gap. The flags can overlap. Trend overuse records the crossing that triggered the decision. Otherwise the values are the latest trend and threshold.

Set `ARC_LINKSIM_LOG=timing` to collect the [sender timing trace](linksim/sender_timing.hpp). It uses microseconds since scene start and writes after the repair period. Each `sender_wait` records the deadline source, entry, deadline, return, queued payload bytes, notification or timeout and next media send call. A final wait with no further send uses -1. Multiple waits can precede one send. Count waits for the pacer that entered before the deadline and ended in timeout when estimating timer overrun. Each `pacer_credit` records the application send time, payload bytes covered by credit and bytes used to shorten the following wait. Each `prepare` records the frame ID, start, payload ready, packetization complete and enqueue complete. The opt-in mode adds timing calls. Use the normal mode for acceptance.

The simulator receiver wakes on packet arrival, a signaling result or the next feedback or repair deadline. It shares the session wakeup and receiver timers with the direct client. The [pacer](core/pacer.cpp) compares original media sent with the bytes a queue would have sent at 1.03 times the estimated rate. The extra 3% lets it drain the capture budget's idle credit and packetization overhead. If the sender wakes late with media waiting and behind schedule, it can enlarge a short burst up to 5 ms of pacing, then use remaining credit to shorten the next wait by at most half. Bursts already at or above 5 ms retain their size. An empty media queue discards unused credit. After a full burst the pacer sets a timer for the moment its whole debt has drained. Feedback and data channels also wake the sender. It then checks `Pacer::ready`, which allows the next packet once the debt is below the burst limit. Repairs share the pacing clock and count only toward transmission cost. A duplicate NACK cannot add a second pending repair. The sender ignores a request once a report shows that the packet or its repair has arrived. Until a report covers the repair, it also ignores repeats for one current round trip, using 100 ms before the first measurement. A repair that a report shows as lost can be repeated at once.

The rate estimator needs at least 40 ms of arrivals. A large keyframe sent in two bursts can arrive just short of that window. The pacer limits large bursts to the greater of 63,000 bytes and 22 ms of the pacing rate, in addition to the estimator's own limit and the 40 ms ceiling. This leaves smaller bursts unchanged. While the path shows no sign of congestion, bursts are limited to 12 KB when both of its last two round trips took 15 ms or longer. A single long one can come from a radio that paused. The [startup tests](tests/contracts.cpp) vary link rate, initial keyframe size and timer delay.

The estimator measures delivery over 350 ms and over 120 ms. A pause in sending says nothing about the path. After one of at least 150 ms both measurements start again with the first packet that arrives from the new motion, and a cut uses only what they show since then. The [estimator test](tests/estimator.cpp) checks the first cut after a short and a long pause on simulated links.

### Power-save queue lifetime

The power-save profile runs the packet filter in the isolated simulator container. Keep both emulated interfaces up after the receiver completes. Once both endpoints exit, the runner requests a drain. The radio processes outstanding packets, waits for their scheduled releases, checks the queue unbind acknowledgement and exits successfully before the link shuts down. A missing filter stops delivery. Any filter error invalidates the run.

The [scorer](tools/matrix.py) requires a ready line, at least one positive wake delay, and matching draining and drained packet counts. The last field on each timed line is elapsed microseconds since the radio started. The [isolated check](tests/radio.py) exercises a packet still asleep at shutdown and unexpected termination of the filter. Run it from the repository root with the Linux simulator image and executable.

```sh
docker run --rm --network none --cap-add=NET_ADMIN \
    -v "$ARC_BUILD/release/arc-linksim:/usr/local/bin/arc-linksim:ro" \
    -v "$PWD/native:/native:ro" "$(cat "$ARC_BUILD/image.id")" \
    timeout 20 python3 -B /native/tests/radio.py
```

### Three displays and two-way audio

[arc-media-load](linksim/media_load.cpp) exercises three simultaneous video tracks and a two-way Opus track. The host shares one pacer across H.264, HEVC and AV1. The viewer runs [the client receiver](client/media_tracks.cpp) with a sink that checks complete encoded units before decoding. It sends a generated microphone stream. No audio devices or physical monitors are opened.

For a local two-second check on macOS, use the Apple build directory from the build instructions below. The Linux runner includes both checks.

```sh
ctest --test-dir target/native-apple --output-on-failure -R '^media_load(_scoring)?$'
```

The [fixture generator](linksim/media_workload.cpp) encodes unique audio packets before the session starts. Each endpoint opens the same input. The [observer](linksim/media_trace.c) uses the machine's monotonic clock, so both processes must run on the same host. Linux also records first and last UDP writes. The [scorer](tools/media_load.py) rejects missing, duplicated, reordered or mismatched samples. The workload repeats complete keyframes at 60 Hz per display with 100 Opus packets per second in each direction. It measures fixed input delivery. Use the link simulator for adaptive capture under congestion.

## Network paths and bulk transfers

[ICE configuration](core/ice.hpp) selects ephemeral client ports and the configured host range, which defaults to 40401–40499. Automatic mode keeps both server types. Direct-only omits TURN. Relay-only requires a TURN server and excludes STUN. For automatic interface selection, [the adapter inventory](core/interfaces.cpp) applies the port mapping eligibility rules to a fresh snapshot of active addresses. The fork uses this list during host gathering, before it creates candidate pairs. Relay-only supplies an empty list. A specific binding limits gathering to that address, including loopback in fixtures. A direct client sends its gathered candidates in its offer. The host can trickle candidates after the signed answer. The broker supports trickle in both directions. The single-session client currently includes gathered candidates in its initial offer. Each side sends the end marker once per ICE generation. Use a new candidate exchange when restarting ICE.

The [loopback test](tests/ice.py) checks IPv4 and IPv6 host ports against the actual source of STUN requests and returns a synthetic mapped address. The [direct probe test](tests/probe.py) also runs a paired-device handshake, an early candidate batch and an IPv6 connection. The [numeric address change](cmake/numeric-ice.patch) allows explicit IPv6 addresses on systems with only loopback IPv6. DNS lookups still use the configured address families.

The [host network session](transport/network_session.cpp) takes its mapping policy from [broker ICE options](broker/broker_ice.cpp). Manual connections, the preview, clients and relay-only sessions leave it off. A brokered host can enable it for direct-only or automatic ICE. The [mapping worker](core/portmap.cpp) resolves the [gateway](core/gateway.cpp) off the session thread and maps the existing IPv4 UDP socket through PCP, NAT-PMP or UPnP IGD. The [IGD adapter](core/igd.cpp) accepts only HTTP resources on the selected IPv4 gateway. The host can exchange candidates while waiting for the router. A mapped address already advertised by STUN is sent only once. If no mapping is available, the host finishes gathering with its other candidates.

The worker renews a timed lease halfway through its lifetime. The host logs endpoint changes and failed renewals. After a failure the worker retries at half the last granted lifetime. ICE and session liveness checks decide whether the selected path still works. The session releases the lease before closing its socket. The [loopback routers](tests/portmap.py) exercise discovery, renewal, remapping, rejection, cancellation and deletion. The host broker link still needs to supply the policy from host settings. Live routers remain untested.

The [SCTP scheduler change](cmake/sctp-message-end.patch) keeps fragments of each DATA message together and releases the stream on its final fragment. The scheduler runs before the completed message leaves the queue. Without this change a backlogged file stream can hold the scheduler across consecutive messages and starve control. The [in-memory regression test](tests/sctp_order.cpp) queues four fragmented file records and one control record before processing acknowledgments. It checks control delivery after one file record and verifies the contents and order of all records. It then repeats the exchange with the stream priorities described below, where control must arrive before the first file record is complete. Another step delivers a message and an acknowledgment in one packet and checks that the application can read the message before the next file packet leaves.

The [retransmission timer change](cmake/sctp-send-timer.patch) corrects three faults in the SCTP library. A write that rearms the timer while its expired callback waits for the association lock was counted as a second timer. After a later timeout that resent nothing, the library relied on that count and left lost data without a timer. It now checks the timers on each path. Retransmission deadlines also started from the last poll of the timer queue, up to 10 ms in the past. An early timeout considered the lost packet too recent, resent nothing and doubled the wait. Deadlines now start from the current monotonic time. Most acknowledgments also left a running timer alone when they covered the oldest record. It expired in steady traffic, resent nothing and doubled its interval, so a record lost at the end of a burst could wait up to about three intervals. Each of these acknowledgments now starts the timer again, as RFC 9260 section 6.3.2 requires. Windows uses its precise clocks for deadlines and packet ages, because the ordinary ones advance in steps of up to 16 ms. The [recovery test](tests/sctp_recovery.cpp) reproduces all three with simulated clocks on Linux.

The [SCTP window patch](cmake/sctp-window.patch) supports a fixed limit, a temporary probe that preserves the congestion state, and a return to SCTP. Resume keeps the existing window, Start bounds it by the previous allowance, and Threshold sets the slow-start threshold. Loss recovery can still reduce the window. Only the controller reads and clears the minimum RTT with `sctpProgress()`. The writer uses `sctpQueue()` to inspect the queue without taking that sample.

[ChannelWriter](core/channels.cpp) stages a framed file chunk or 10 ms of measured delivery, whichever is larger, subject to the existing memory budget. An empty bulk queue can accept one whole offer or clipboard message. The writer hands the next record to SCTP below two windows of pending data, accounting for bytes in flight and the same delivery minimum. When blocked it arms a one-shot notification and checks again. Acknowledgments wake the waiting session through `onSctpWritable` once the queue has room. Files and clipboard keep their order through cancellation.

The [ICE nomination change](cmake/ice-nomination.patch) installs remote candidates from each SDP batch in priority order. The controlling peer nominates the best working pair immediately and keeps checking better routes. A better candidate may also arrive later. The previous nomination carries traffic until a new one succeeds. This departs from the single nomination rule in RFC 8445 section 8.1.1 and relies on both DesktopArc peers accepting a later nomination. The Mac client logs selected routes, outstanding checks at selection and failed checks as private transport diagnostics. When a check discovers a remote endpoint before signaling, [the ordering test](tests/ice_order.c) verifies that its signaled details update every route to that endpoint without replacing an outstanding check or its consent deadline. This updates even a succeeded pair in place. RFC 8838 section 11 limits pruning to waiting and frozen pairs. The [loopback test](tests/nomination.cpp) exchanges data on both routes with delayed and late-added candidates.

The [consent change](cmake/ice-consent.patch) keeps an outstanding ICE transaction for each check in the 30-second consent window. A verified response on the same path can renew consent once, even if a newer request has gone out. The 30-second expiry also covers a selected route while its nomination check is pending. Only established AF_CONN associations rely on ICE for path failure. SCTP still backs off on timeouts. The client warns after two seconds without activity and reconnects after six seconds of host silence without waiting for ICE consent to expire. The Linux [consent test](tests/consent.cpp) delays replies, interrupts application data and checks that duplicate replies cannot renew consent.

The [priority change](cmake/sctp-priority.patch) always sends the waiting messages of the channel with the highest priority first. Files and the clipboard have priority 128 and all other channels keep the normal 256. The peer that accepts a channel takes the priority from its open message, so it applies in both directions. When both peers support message interleaving from RFC 8260, a control message can also pass between the fragments of a file record. Messages below normal priority leave 64 KiB of the send buffer to the others. RFC 8831 treats priorities as weights that share the bandwidth. With this change steady traffic on a normal channel can hold back a transfer for as long as it fills the path.

The [receive path change](cmake/receive-path.patch) hands messages to the application before it sends more of a file. An acknowledgment lets SCTP send again, which can take longer than everything else that the arriving packets need. The library now reads the message of a packet before it sends. A packet with only an acknowledgment waits until no other packet does. At most 32 of them wait. Data channel callbacks run on the thread that receives every packet of the connection, including video and feedback, so they have to be short and must not block. Other connections of the process can open and close while a callback runs. An application that reads with `receive` may take its time. Once 1024 messages wait on a channel, the library stops reading from SCTP and flow control holds back the peer. This pauses received messages on all channels until the application reads again. The change covers the OpenSSL, GnuTLS and MbedTLS versions of the library. The tests here use OpenSSL.

The [SCTP utilization test](tests/sctp_utilization.cpp) measures whole packets on a simulated 50 Mb/s link with a real SCTP pair. It reports file content separately. The pinned picture sequence delivered 44.9011 Mb/s on the original and updated libraries. The regression guard is 44.5 Mb/s. The 45 Mb/s goal remains open. The [sharing test](tests/bulk_share.cpp) separately checks that sharing preserves utilization on that sequence and that video and file transfers recover after competition.

The [channel test](tests/channels.cpp) feeds the sender delivery and delay reports for 10, 50 and 200 Mb/s. It checks the video limits, room for a new picture, loss of feedback, zero delivery, handover to SCTP during competition and recovery when the queue drains. It then checks queue limits, message order and control priority over loopback. Interactive messages have to arrive in the order of their submission, also across channels. A receiver that stops reading has to hold back the sender while messages in the other direction still arrive. The remaining steps need Linux for control over the socket. The test drops an isolated click and measures recovery with a 300 ms minimum retransmission timeout. In each direction it fills SCTP with files while the first packets wait, and checks that later control messages arrive before the first file is complete. It also lets a click wait behind an acknowledgment and checks that no file packet leaves before the click is delivered. It then blocks DTLS application data on the sender socket until a file record waits in libdatachannel. It queues control traffic, verifies a reverse click during the outage and keeps the outage in place for another 400 ms. After delivery resumes it checks that control interrupts the transfer and all 4 MiB arrive in order.

[File and clipboard transfers](core/transfers.cpp) share a priority writer. Process one protocol transition when the pump is ready, stage its replies, call `pump` and flush the writer. Retry pending replies before consuming more input. The pump alternates sources and requests one chunk at a time. Each writer turn sends the waiting interactive messages in the order of their submission, then dispatches one bulk message. Return to input handling before the next turn. Both sources leave 64 KiB of a 1 MiB queue for interactive traffic. The file protocol has a separate 8 MiB unacknowledged window. The SCTP stack tracks unacknowledged data separately.

The [sharing rule](core/bulk_share.hpp) measures video and SCTP delivery together. When a queue persists, it limits file traffic to let the queue drain. If the queue persists despite reduced delivery it can hand control back to SCTP and check again later. A zero delivery sample alone never releases the window. With moving pictures, the steady budget leaves 2% of measured capacity free. The video estimate can use the larger of 70% of the first 10 Mb/s and 50% of those first 10 Mb/s plus 60% of the rest. The encoder aims for 90% of the estimate. Bulk data gets the remaining budget and grows into unused space when the picture is still. The sender periodically tries a higher rate. When the transfer ends, SCTP resumes slow start up to the window for the last measured capacity and the base round trip plus 10 ms. When a later transfer fills this window for a round trip without a queue, the threshold rises by half. A handover to SCTP during competition is separate. If the file ends before a new measurement, the next transfer keeps the last threshold. If the last three outgoing clock messages before a transfer each waited at least 40 ms, the queue was already there. In that case SCTP starts without a slow-start limit from the application and the usual checks decide when to take control again.

Each sender owns a `ChannelWriter` for the lifetime of its peer connection. Call `share_path` with video progress after feedback and at 100 ms intervals while bulk traffic waits without feedback. An upload uses empty video progress. The host passes the returned limit to the video estimator and calls `picture` for each encoded picture. Flushing applies window changes. The client sends one clock probe per second, or ten per second during a file transfer in either direction. A probe echoes the last valid reply's host send time and client receive time in microseconds. Feed the peer timestamp to `received` and the echoed local send time and peer receive time to `arrived`. Only changes in delay matter, so the two clocks can have different origins.

The link simulator exercises both peers. On a Windows host the [network session](transport/network_session.cpp) makes these calls. Deliver input immediately in the channel's `onMessage` callback and read other channels between video packets to avoid waiting for a whole picture.

The [file store](core/file_store.cpp) uses one transfer protocol on Windows, macOS and Linux. It enumerates folders by handle, skips links and Windows reparse points, and checks file identity and size again before reading. The receiver opens each destination component relative to a directory handle. After the protocol verifies the digest, the store flushes and publishes the partial file without replacing an existing name. Cancellation discards the current partial and checks the identity of empty directories created by this transfer before removing them. Files completed earlier in the transfer remain available.

The [user file component](user/user_files.cpp) implements the file commands of the signed-in helper. Give it a local downloads directory, forward file-related service commands on its owner thread and deliver the returned user events in order. Call `produce` only when there is room for the next file record. Paste results belong to the requesting application. The [Windows helper](user/session_windows.cpp) connects it to the service pipes and the shell clipboard.

### Sharing in a paired session

The [client worker](client/sharing.cpp) runs the file and clipboard protocols on a separate thread. It enumerates folders, reads and writes files and checks digests. The session thread owns the channels and callbacks. Between them there is room for one incoming datagram and one batch with at most one outgoing message. The [channel writer](core/channels.cpp) still reserves capacity for interactive input. A newer clipboard change supersedes a pending directory walk. Losing control invalidates work from that grant and discards queued transfer messages. The worker joins before the session reports a disconnect.

[The C API](client/arc_sharing.h) starts with sharing off. Set directions, size and sensitivity limits and the receiving folder. A one-time clipboard command still requires control and the sensitivity check. The client checks a received clipboard file list before exposing its names and verifies that the responding transfer matches the requested entries. A request number of zero means the request was refused locally. A clipboard progress event toward the host measures the local channel drain. File completion requires verification by the receiver.

[Swift](client/Sharing.swift) copies callback data and forwards sharing events to the app’s [clipboard delegate](../apps/macos-client/DesktopArc/Session/ClipboardSharing.swift). A paste can block the main thread, so the session thread resolves pending format and file waits before scheduling window changes. The focused Apple target includes the actual pasteboard provider and transfers list. The [fixture](tests/SharingFixture.swift) uses a private pasteboard. The [paired peer](tests/sharing_peer.hpp) exercises a folder round trip and an interrupted receive over libdatachannel.

### Paired session status

The [status worker](client/session_status.cpp) tracks host activity, matches clock probes and builds per-display reception reports. The [event API](client/arc_stream_events.h) borrows strings and image buffers for one callback. [Swift](client/StreamEvents.swift) makes owned copies before returning. Relay identity is empty when ICE cannot distinguish multiple configured TURN servers.

View-only pointer movement in a shared session uses the presence channel. Leaving a display hides the pointer immediately. Only an owner can request the ends of the host and agent logs. The session accepts one reply per process per request.

The session_status, direct_api, direct_platform and swift_status tests check session reporting.

## Broker on Linux

The [native broker](broker) includes a TLS listener, account forms, device enrollment, presence, session signaling, SQLite persistence and command-line account and device management. The network test creates its own certificate and database in a temporary directory. It obtains tokens from the web form, approves a device, connects two peers and checks reconnect and revocation. Test passwords and identities are synthetic. The [password fixture](tests/fixtures/account.txt) is an Argon2id hash from a disposable test account. See the [example configuration](broker/broker.example.toml). Supply a unique relay secret and service-specific storage paths before deployment.

Generate a fresh self-signed certificate and a matching private key in a private directory. The command prints the SHA-256 pin over the certificate DER and refuses to replace existing files.

```sh
arc-broker certificate --name broker.example.test --name 127.0.0.1 --certificate cert.pem --key key.pem
```

After the release test suite, build and test a local container with these commands.

```sh
bash native/tools/broker-image.sh
bash native/tools/check-broker-image.sh
```

The check uses an isolated network namespace and disposable storage. The image reads `/config/broker.toml`, runs as UID and GID 10001, and needs write access to the configured data directory. The public origin must use HTTPS. Configure `[tls]` to serve TLS directly. When a reverse proxy terminates TLS, omit that section and configure `trusted_proxies` with the proxy addresses. Without that list the HTTP listener accepts only loopback connections on a loopback bind. Keep the upstream connection private. Full installer integration, operational limits and release licensing remain open. Keep live databases and keys outside these tests.

## macOS

Use Apple Clang and Swift, CMake 3.24 or newer, Ninja, matching Protobuf C++ and protoc, nlohmann-json, Boost headers with Beast, toml++ 3.4, SQLite, Argon2, OpenSSL 3 and Opus. The tested versions include Protobuf 3.21.12 and nlohmann-json 3.11.3. Reuse an exported dependency directory from the Linux preparation step, or prepare a separate export with Git, patch, tar and sha256sum. Prepare the [XML export](tools/xml.sh) in a sibling directory named `pugixml` or pass its location as `-DARC_XML_SOURCE=...`. Set the prefixes for the installed packages before configuring.

```sh
cmake -S native -B target/native-apple -G Ninja \
  -DARC_RTC_SOURCE="$PWD/target/native-linux/deps" \
  -DCMAKE_BUILD_TYPE=Release -DProtobuf_USE_STATIC_LIBS=ON \
  -DARC_TOML_HEADERS="$TOML_PREFIX/include" -DARC_BOOST_HEADERS="$BOOST_PREFIX/include" -DOPENSSL_ROOT_DIR="$OPENSSL_PREFIX" \
  -DCMAKE_PREFIX_PATH="$PROTOBUF_PREFIX;$JSON_PREFIX;$OPUS_PREFIX;$ARGON2_PREFIX"
cmake --build target/native-apple
ctest --test-dir target/native-apple --output-on-failure
```

The Swift smoke test imports the C declarations and calls the native media library. It checks callbacks, playback, microphone input and teardown. For video, use full Xcode with the Metal toolchain and add `-DARC_APPLE_VIDEO=ON -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0` to the configure command. A separate Xcode build directory can also use `-G Xcode` with `--config Release --target arc-video-check probe-host-test arc-probe arc-broker` at build time and `-C Release -R '^swift_(video|direct|broker|proxy|nearby)$'` for CTest. This test passes three compressed frames over local peers to the Swift decoder through the existing C sink. It builds the presenter and its Metal library and checks decode and handover timing and dropped frames. It does not show a window, verify hardware acceleration or launch the shipping app.

## Brokered sessions

The [account probe](client/probe_main.cpp) accepts a device ID or unique host name. Use HTTPS with a trusted certificate or an independently verified certificate digest appended as `#sha256=HEX`. The client signs the broker challenge with the device key. If the broker does not recognize the key, approve the user code at the printed address. Account enrollment and the host's paired sign-in are separate. A paired test requires the host to know that client key.

```sh
arc-probe HOST --broker https://broker.example.test --key PATH
arc-probe DEVICE_ID --broker https://broker.example.test --key PATH --pin HEX --paired
arc-probe DEVICE_ID --broker https://broker.example.test --key PATH --pin HEX --video --connection-mode relay
bash native/tools/account-relays.sh release
bash native/tools/account-relays.sh sanitize
```

The account supplies the host signing key. An explicit `--pin` must match its fingerprint. This is separate from the broker certificate. The default `automatic` mode allows direct and relayed ICE. The other modes are `direct` and `relay`. The latter requires a TURN server. Use `--bind IP` for local ICE binding and `--proxy http://HOST:PORT` to tunnel broker requests and TURN over TCP or TLS. UDP does not use HTTP CONNECT.

[BrokerEnrollment](client/BrokerEnrollment.swift) supplies the approval code, browser URL and account details to the Swift delegate. Releasing the enrollment cancels polling. [BrokerAccount](client/BrokerAccount.swift) holds the enrolled device identity and one authenticated WebSocket. The broker replaces a previous link for the same identity, so all streams from that device must share the account. The observer receives status and complete host lists including online state, fingerprints and visible user names. [StreamSession](client/StreamSession.swift) retains its account and requires an exact device ID and confirmed fingerprint.

The [account worker](client/broker_session.cpp) serializes writes and routes connection replies by request ID and signals by session ID. It installs the session queue before waking the caller. A cancelled request that later succeeds gets an explicit Bye. Closing one session leaves the others connected. The worker sends a ping every 25 seconds and uses a 60-second inactivity timeout. On link loss it retries with delays from one to 60 seconds. It verifies the device registration and sends the current session IDs before replaying queued messages. Mode changes affect subsequent sessions. Changing the proxy replaces the signaling link. After a broker restart, a missing session ID can trigger fresh media negotiation with the existing host pin and resume token. A removed device ends the account. Sign-out requests removal and waits for confirmation from the broker.

The [account fixture](tests/account_probe.py) creates a disposable account, host, authenticated CONNECT proxy and client. The [shared session test](tests/account_sessions.cpp) routes two sessions through one link, changes the proxy, closes one session, restarts the broker and checks sign-out. The Swift variant exercises cancellation, refusal, approval, device lookup, presence, two media interruptions, decoding and removal. The Linux [relay wrapper](tools/account-relays.sh) runs isolated containers for TURN over UDP, TCP and TLS with loopback peers. Both selected candidates must be relayed. Use the same `ARC_BUILD` directory as the Linux build. No live accounts or keys are required. The focused target builds the app’s account model and settings view with the native account. It checks explicit proxy precedence, static settings and PAC resolution. Live OS proxy changes need verification on a Mac.

## Direct sessions

The standalone `arc-probe` on macOS and Linux checks a direct endpoint up to the sign-in screen by default. Its default port is 40400. On first contact it prints the observed fingerprint and stops before WebSocket upgrade or creation of a client key. Compare the fingerprint with the one displayed by the host. A pinned run creates or opens a device key, verifies the signed answer and lists the methods the host offers. Add `--paired` to attempt the challenge with a device key already paired to that host. Add `--video` to sign in, request the primary monitor, print metadata for the first complete keyframe and disconnect. The probe never sends input or saves the picture.

```sh
arc-probe HOST --port 40400
arc-probe HOST --pin HEX --key PATH
arc-probe HOST --pin HEX --key PATH --paired
arc-probe HOST --pin HEX --key PATH --video
```

[The loopback test](tests/probe.py) starts its own disposable TLS peer and checks first use, changed keys, the host greeting, paired reconnection, rejection of a wrong signing key, mismatched codec and unavailable host displays. The HEVC fixture sends the status after the compressed frame. H.264 and AV1 send the status before the signed offer.

[StreamSession](client/StreamSession.swift) owns one [native handle](client/arc_stream.h). Install a video sink on its ID, keep the callback context alive through the async run and construct a fresh session after a local stop or terminal error. On transport loss the worker reconnects within a 60-second window using the in-memory token, the same device identity and the confirmed host pin. A changed instance ID stops resumption before token submission. A rejected token ends the session. Previously queued input and sound are cleared. The worker verifies the pin and paired challenge, checks the host signature on media renegotiation and delivers complete frames through the C sink. It accepts key, pointer and button events only after the first frame and a grant of input ownership. Stop can be called from within a frame callback. The worker removes the sink before returning. The [interactive test](tests/direct_api.cpp) exercises input delivery and revocation, stereo Opus playback, cancellation and repeated connections on loopback. The [focused Swift target](tests/video.swift) also uses paired sessions with the existing decoder and Metal presenter. Build both arc-video-check and probe-host-test for the swift_direct test. The shipping Swift client and hardware host have not been tested with this path.

The [paired state stream](client/StreamEvents.swift) receives a sign-in event when the initial display offer arrives. It includes the account role, wake addresses, monitor layout, virtual-display limits or absence and host capabilities. The [native callbacks](client/arc_stream_events.h) borrow the records during delivery. They never expose the resume token. Each accepted display status reports the current tracks, encoder, color format, HDR, resolution source, monitors and notice. A successful resume reports a fresh layout without repeating the sign-in event. The Swift `onState` callback runs synchronously on the stream worker so presenters can reset timing before the next connection delivers a frame. Dispatch UI updates to the main actor. A terminal event follows video sink removal and carries the error on failure. The final event is `.closed(end: SessionEnd, error: String?)`. A changed host key includes the old and new fingerprints. The [session window](../apps/macos-client/DesktopArc/Session/SessionWindowController.swift) checks the source of each event before applying it so a previous session cannot update its replacement.

### Interactive sign-in and display selection

The default `.paired` mode requires a pinned host. With `authentication: .interactive`, a direct connection may start with a nil fingerprint. The client closes the initial TLS connection before the WebSocket upgrade and emits `.compareHostKey`. Compare the displayed groups with the host and call `confirmHostKey` with that exact key, or disconnect. The next connection and all resumes verify the pin. The stream retains it in memory. A broker connection always requires a pin.

On `.awaitingSignIn`, use one of the methods offered by the host. The [Swift interface](client/SignIn.swift) supports an account with optional pairing, a paired device or attended approval. On `.signInFailed`, observe the retry interval before making another choice. After sign-in, `removeMyAccess()` requests revocation of this device’s access.

Set `chooseDisplays: true` to wait after `.signedIn` for `requestHostDisplays` or `requestVirtualDisplays`. Otherwise the client starts with host displays. The stream keeps the selected layout across reconnects and clears the request to fit the running mode on a new stream. These changes await validation.

The [session profile](client/StreamOptions.swift) carries device name, speaker count, screen geometry and decoder capabilities. The focused target uses the app’s VideoToolbox decoder list by default. It offers only supported codec and color combinations, first in the requested color format and then in 4:2:0 8-bit. The codec preference travels separately. The [live settings](client/preferences.hpp) persist across reconnects. Video changes preserve sound configuration and sound changes preserve the requested bandwidth, quality and frame rate. The worker applies sync delay and low-latency playback locally. Host output IDs, names, defaults and microphone cable names arrive on the state stream.

[Feedback counters](client/arc_feedback.h) on the paired stream separate accepted and rejected RTCP writes for NACKs, keyframe requests, transport-wide feedback and other reports. Read them with `arc_stream_feedback_stats` or `StreamSession.feedbackStats`. They accumulate across displays and reconnects. A successful local write cannot establish peer receipt.

### Shared sessions and time limits

[The service](core/participants.cpp) admits up to four signed-in devices. Context.session_joining controls whether other devices can join. A replacement must authenticate before the previous device session loses access. Later clients start without control. A handoff releases the previous controller’s input and virtual devices. The service labels shared pointers with the authenticated participant ID.

The service receives an Approval action with a generation and serial number. Return its ID to DirectService::answer from the approval UI. A response expires after one minute. [Idle and total session limits](core/session_limits.cpp) are in seconds, with zero disabling a limit. The service uses the original sign-in time after resume and counts idle time only for the current controller.

Create [HostChannels](core/host_channels.hpp) before sign-in. Wake the session on data, channel open, buffered-low and closure. Forward control messages through the service, process presence separately, and flush to the two channels from the session thread. The service revokes expired sessions immediately. It leaves the worker a bounded write window for the final Bye.

Set ServiceEvents::log_directory to the service-owned log folder. [Log export](core/host_logs.cpp) raises a LogsRead action for auditing before reading the newest host and agent files. Only owners can request logs. The owner can still read logs after giving up input. The Swift stream reports a command failure during streaming through hostError and keeps the session open.

The worker, split_direct and split_rtc fixtures cover sharing, approval, handoff, expiration, log export and replacement.

### Host sound and microphone return

Create one [AgentCommandQueue](core/agent_commands.hpp) per console launch. Run its [forward loop](core/agent_commands_windows.cpp) on the pipe writer with the accepted AgentLink and a per-write timeout. The queue holds up to 512 commands and 4 MiB of serialized bodies plus one write in flight. On overrun or write failure the supervisor must retire that agent. On normal shutdown release sessions, close the queue and join the writer before closing the link.

Create one [ConsoleAudio](console/console_audio.cpp) with the connected AgentLink, optional configured cable ID, serialized event writer and thread-safe error reporter. Run its [endpoint monitor](console/endpoints.cpp) on the device thread, dispatch AgentCommand messages on the command reader and join both before destroying ConsoleAudio and the link. Its event writer publishes the active devices immediately and checks for changes every two seconds. A configured ID takes priority. Automatic selection needs both sides of a recognized cable. The selected render side stays out of the host sound list.

The service calls DirectService::attach_console with the launch's command queue. Keep the returned ConsoleEvents on the agent event reader and dispatch each parsed AgentEvent. Its destruction withdraws the list on disconnect. The service sends the current list after sign-in and on changes. A different cable or console immediately ends the grant, including when no microphone packets arrive. Restoring a cable requires fresh consent. Reports for a previous launch cannot replace the current endpoints.

The first signed-in listener chooses the output and quality. The service limits the shared capture to the lowest listener channel count. [WASAPI capture](console/sound_windows.cpp) follows the default device or waits for the selected output to become available. The [encoder](console/sound.cpp) converts speaker order and assembles 10 ms Opus packets. A full ring keeps the layout pending until it can be written before the first packet. AgentLink serializes media writers. Muting purges that listener's queued sound and preserves video. A new listener waits for a compatible layout. Peers that advertise zero channels get stereo without a layout message.

Apply HostChannels::negotiate_audio after each answer. Pass audio and layout records to send_audio and flush control after a layout. Sound packets that arrive while the layout is waiting for SCTP are dropped. Drain receive_microphone on audio track availability. The worker filters the negotiated Opus source, payload type and packet order. The service checks each packet against the grant, current cable and input owner. Only a successful start raises MicrophoneStarted for audit. Mute or loss of control removes pending samples and queues a stop for that console.

The [split host test](tests/split_rtc.cpp) streams encoded silence from a simulated endpoint through the ring, service, transport process and libdatachannel to the client playout callback. It exercises a stereo viewer joining a 7.1 session, mute and restart. It compares encoded silence byte for byte after transport and command framing, hands input to a second participant and revokes access. It decodes both owners’ packets through the [console playback module](console/microphone.cpp) into separate test outputs and verifies teardown on handoff. The [Windows pipe fixture](tests/console_commands.cpp) requires an isolated LocalSystem runner. It exchanges a device event and ordered commands and checks rejection after a console process exits. The [endpoint test](tests/endpoints.cpp) also enumerates real Windows devices without opening audio streams. Windows cable playback still needs testing on a console with a device.

ConsoleAudio uses [open_cable](console/cable_windows.cpp) only for the current cable when authorized by the service. Device removal stops playback locally before notifying the service. It decodes mono Opus on its own thread, starts at 20 ms of queued sound, and limits the renderer to 60 ms. Six pending packets can wait for decoding. A full input queue evicts the oldest packet, and the reader discards packets aged 60 ms or more. An output error reports to the agent and retries the same endpoint after one second, discarding packets from the failed attempt. Mute and replacement join the playback thread before returning. The [microphone test](tests/microphone.cpp) exercises this path with an in-memory render endpoint.

### Keyboard and pointing devices

The [Swift keyboard API](client/Keyboard.swift) reads the [native tables](core/key_tables.cpp) for virtual key codes, names, profiles and the Send Keys menu. The focused Apple target compiles the app’s saved keyboard settings and Mac key lookup. Run the swift_keyboard test independently of the Metal presentation test.

The [paired input path](client/direct_input.cpp) retains the keyboard profile across reconnects and remembers each held key’s original binding. It validates Unicode scalars, display numbers and touch contacts before queuing input. Pointer motion can replace older motion. Relative motion uses cumulative coordinates so that loss within a capture does not lose displacement. A touch frame travels as one message, including the final marker. The [service](core/worker.cpp) checks the grant, device capabilities and all contact displays before forwarding the batch.

View-only mode suspends local input immediately. Reacquiring control requires a grant from the host. A pending release survives a rapid switch back to control. The worker withdraws queued input, including secure attention and Caps Lock synchronization on the control channel. Session settings remain queued. Data already submitted to SCTP remains subject to host authorization. The loopback peer checks the wire records. The [console injector](console/injector_windows.cpp) applies them on Windows. Check its effect on a real desktop.

### Game controllers

The [Swift controller interface](client/Gamepad.swift) and [input queue](client/direct_input.cpp) keep the latest sample for each of four slots. The client announces each connected controller after gaining control, repeats state every 100 ms and stops rumble after 250 ms without fresh feedback. Control loss drops pending input and stops the motors. The [loopback peer](tests/probe_host.cpp) exercises two simultaneous controllers and duplicate feedback.

The Windows host advertises controller input when the [bus adapter](core/gamepad_windows.cpp) finds a compatible installed ViGEmBus driver. The preview leaves controller support disabled. A new connection retries discovery if the driver was unavailable. DesktopArc does not install a driver. See the [wire layout license](core/LICENSE-vigem-client.txt).

The [service](core/worker.cpp) checks ownership, creates wired Xbox 360 targets, orders samples per slot and releases devices when control ends. The [network session](transport/network_session.cpp) forwards state between media chunks. The session thread sends the latest motor feedback per slot over the unordered gamepad channel and reports device failures over the reliable control channel. The [loopback test](tests/network_session.cpp) exercises controller arrival, rumble, removal, ownership changes, device failure and teardown using an in-memory controller. The [IPC test](tests/split_direct.cpp) and [split host test](tests/split_rtc.cpp) also use simulated devices.

Run `gamepad-device-test.exe` manually on an isolated Windows test machine with four free slots. It attaches four neutral controllers, releases them and repeats. Exit 77 means no compatible bus was available. Verify real input and feedback separately. The shipping service, physical hardware and end-to-end controller latency remain unverified.

### Monitor selection and microphone

After sign-in, pass up to four distinct monitor indexes from the latest offer or layout to `requestHostDisplays(monitorIndexes:)`. An empty list selects the primary monitor. The session repeats the current selection on resume. Pointer and button input, keyframe requests and frame callbacks use the display numbers assigned in the resulting layout. The [track receiver](client/media_tracks.cpp) drops queued packets when a display leaves the layout. If its negotiated track returns without a new offer, the receiver asks for a fresh keyframe.

The UI must check capture permission before calling `setMicrophone(on: true)`. Start supplying mono samples at 48 kHz through `arc_client_write_microphone` on `microphoneSending(true)` and stop on `microphoneSending(false)`. A complete 480-sample frame wakes the session worker. Partial frames stay in the 200 ms ring until complete. The worker requires input ownership and a negotiated two-way Opus track. It drops buffered microphone samples on mute, loss of control or disconnect. A host device error clears consent and reports `microphoneUnavailable`. The user must enable capture again.

The [paired test](tests/direct_api.cpp) and [fixture host](tests/probe_host.cpp) use generated samples and two display tracks. They check returned Opus audio, refusal and recovery, display changes, discarded pictures and input routing. They do not operate physical capture devices.

## Windows transport and media tests

From macOS, use the same CMake, Ninja, Xcode and source preparation as the Mac application. The [cross-build](tools/windows-cross.sh) fetches a pinned LLVM MinGW UCRT archive and builds static Windows Protobuf, OpenSSL and Opus for x64 and ARM64. The host supplies protoc, Boost and JSON headers. The [libdatachannel export](tools/prepare.sh) scopes the Windows min and max macro setting to C++. On ARM64 the [Opus configuration](cmake/opus/opus-neon.patch) enables compile-time NEON dispatch. Use a fresh output directory when changing the toolchain or patches. The default output is `target/native-windows`. Set `ARC_WINDOWS_BUILD` to an absolute path for another build root.

```sh
bash native/tools/windows-cross.sh
python3 -B native/tools/windows-tests.py target/native-windows/build-x86_64 target/tests-x64.zip
python3 -B native/tools/windows-tests.py target/native-windows/build-aarch64 target/tests-arm64.zip
(cd target/native-windows && shasum -c x86_64.sha256 aarch64.sha256)
```

[The test packager](tools/windows-tests.py) copies registered executables, Python fixtures and data, then verifies that the extracted project registers the same commands, timeouts and skip codes. Give each new archive an unused filename. These local test archives omit the manual controller attachment program. They are separate from host installation packages.

On an isolated Windows runner matching the target architecture, extract the archive to a clean directory. Install CMake 3.24 or newer, Python 3.9 or newer with SSL support and the OpenSSL command-line tools. Run the following in the extracted directory.

```powershell
cmake -S . -B runner
ctest --test-dir runner --output-on-failure --no-tests=error
```

Run the [file tests](tests/files.cpp) with a local NTFS temporary directory. They create temporary directory junctions, exercise Unicode names and verify that transfers reject paths redirected after acceptance. The test removes its own temporary tree.

Record skipped checks separately. The service and agent tests that require LocalSystem need a separate isolated runner with that identity. The [certificate fixture](tests/windows_trust.cpp) creates an in-memory root and leaves the system certificate stores unchanged. The [relay tests](tests/relay_stream.py) exercise loopback TCP, HTTP CONNECT, refusal, TLS and an untrusted issuer. The Windows TLS path checks unpinned server identities through the Windows SSL chain policy using cached revocation information. Network retrieval and stapled revocation evidence still require platform validation.

Both Windows builds disable automatic OpenSSL configuration and put the compiled defaults under `C:/Program Files/DesktopArc/ssl`. The `check-windows-prefix` build target scans the host programs for the former prefix, including in cross builds. The `openssl_config` test uses a temporary file to check that the first TLS context ignores a configured minimum protocol version. A separate process explicitly loads the same file to verify the fixture.

On a disposable Windows runner without DesktopArc installed, run `python native/tests/openssl_config.py <path-to-openssl-config-test.exe> --compiled-path` as administrator to repeat the test at the compiled default location. This check refuses an existing installation. It creates and removes its own directory under Program Files.

## Windows host programs

`arc-host-preview.exe` keeps an in-memory viewer grant and runs in its own directory. `arc-host.exe` is the production entry point. Its `run` and `console` commands require LocalSystem. Both open the existing host key, settings and paired devices under ProgramData and append JSON events to the audit log. A key error stops startup. Only a fresh install passes a one-time service start argument to provision an absent identity. LocalSystem opens an existing key first. With no key, pairings or audit log it tries the platform provider, then seals a software identity with DPAPI if the provider is unavailable or creation fails. A key read error stops startup. Setup waits up to 30 seconds for Running and reports the exit code and host log on failure. Upgrades, console runs and automatic restarts cannot provision an identity.

The Windows host, agent and file helper read `DESKTOPARC_LOG` at startup. Choose `off`, `error`, `warn`, `info` (default), `debug` or `trace`. The console command also writes to standard error. The helper uses the signed-in user's `%LOCALAPPDATA%/DesktopArc/logs` directory.

While a Windows log writer is active, an uncaught thread exception is recorded directly in the daily log before the previous termination handler runs. The entry includes the thread ID and a single-line diagnostic for standard exceptions. The host distinguishes refused sign-ins from errors verifying the account and logs only the Windows error number for each. It records when a virtual display switches between an app's mode and the host's mode, including when the app name becomes known or changes. The file helper logs the Send to failure message without the selection.

The production installer expects all four programs in an administrator-controlled directory readable by the worker and the console user. Setup invokes `stop` before replacing files. The `install` command stops a running service, registers or updates DesktopArcHost, sets service recovery and preshutdown time, provisions the dedicated DesktopArcNetwork account, and scopes UDP media to arc-network.exe and TCP signaling to arc-host.exe. The Windows DNS Client owns local discovery. The installer refuses an unrelated existing account. It binds the generated service credential to the machine with DPAPI and stores it with the account SID under protected host permissions. The launcher checks the SID before granting the worker a restricted service logon. `uninstall` removes those service resources and retains user state and identity. A fresh installation requires either `--no-vdd` or `--vdd-package DIR --vdd-sha256 HASH`. See [Windows installer choices](../design/14-windows-installers.md#host-command-line) for upgrade behavior and sign-in options.

With virtual displays enabled, the host prepares `C:\VirtualDisplayDriver` with the same permissions it uses at runtime. SYSTEM and Administrators have full access and LocalService can read the settings. If another account owns the directory or can change it, the installer renames it to `C:\VirtualDisplayDriver.previous-<timestamp>` and creates a fresh directory. It leaves the old files in the backup. A protected directory stays in place. A file or reparse point at the settings path stops installation.

Do not run installation commands as a build check. The [installation test](tests/installation.cpp) uses a temporary folder, a per-process registry key under the current user, and substitutes for service, driver, worker account and firewall calls. The `host_runtime` test uses a temporary installation, generated in-memory identities and a separate port range. It checks paired sign-in across two starts, an unreadable key, policy limits, firewall specifications and audit content. Installation, worker logon and real machine identity continuity require an approved machine test.

## Windows host identity

[HostIdentity](core/host_identity.hpp) opens the service identity from a protected installation directory. The [Windows store](identity/windows_store.cpp) checks for the existing machine-scope `host-key.dpapi` first. It verifies SYSTEM-only permissions on the open file and refuses damaged or unreadable data. In the absence of that file it opens the named P-256 machine key in the Microsoft Platform Crypto Provider. A [private OpenSSL provider](identity/platform_signer.cpp) uses the platform signer for the certificate, TLS handshakes and device proofs. Only the public point and signature leave the platform key provider.

Only the first service start requested by Setup can create an identity. Under an exclusive lock, `first_start` reuses an existing key and refuses to create one if pairings or an audit log remain. If the platform provider cannot open, the service can seal a new key with DPAPI. If the provider opens, only a missing key permits creation. Any other error reading a key stops startup. New keys are restricted to SYSTEM.

Build the standalone target with C++20 and OpenSSL 3 for the runner architecture.

```powershell
cmake -S native/identity -B target/identity-x64 -A x64 -DOPENSSL_ROOT_DIR="$env:OPENSSL_ROOT_DIR"
cmake --build target/identity-x64 --config Release
ctest --test-dir target/identity-x64 -C Release --output-on-failure
```

Repeat with `-A ARM64` in a separate directory. The [portable test](tests/platform_signer.cpp) uses a software signer behind the same interface. It exercises TLS 1.2 and 1.3, concurrent sessions, refusal to export the private key and loss of the signer. The full native build also exercises direct sessions and reconnects with this signer.

The [Windows store test](tests/host_store.cpp) requires an isolated LocalSystem runner. Other accounts skip it. The default test uses a unique machine key in the software CNG provider and a temporary DPAPI file. Run `host-store-test.exe --tpm` as LocalSystem on a disposable TPM-equipped runner to exercise the hardware provider. Both modes check permissions, proof signatures, TLS, persistence, rejection of damaged files and refusal to replace existing identities. They never use the installed service's key name or directory.

## Windows user helper

The [user helper](user/session_windows.cpp) runs as the person signed in to the console. The [launcher](host/user_process.cpp) uses the user environment, restricts both pipes to that account and SYSTEM, and checks the process and session IDs. The preview leaves it off. A dialog defaults to decline, ignores accidental clicks during its first second, and returns no answer on expiry. The service checks the request number and helper instance before applying an answer.

The [service](core/user_bridge.cpp) grants file access only to the client with input. Changing control ends partial transfers and invalidates the previous grant, including delayed replies and Send to requests. The helper resolves Downloads, reads copied paths and opens the files. A copied list goes through the agent only while its clipboard sequence is current. Pasting a remote file asks for that entry on first use and returns an OLE stream on the verified local copy. The files channel sends one record at a time until the transport acknowledges it.

Run `user_session`, `user_shell`, `user_files` and `worker` for isolated coverage. The tests use temporary folders and in-memory data objects. Live checks still need the console approval dialog, Explorer paste in both directions, a change of input owner during a transfer and sign-out while a transfer is active.

## Windows agent IPC

The [agent link](ipc/agent.cpp) uses a SYSTEM-only pair of local byte pipes, an auto-reset event and the [shared media ring](core/ring.hpp). The service creates these objects before launching the agent. Each process checks the other process ID. The service passes its live agent process handle to the connection wait. Each direction has one thread, one outstanding operation and a deadline for the entire framed message. An interrupted frame closes its direction. Stop using the link after any transfer error. Pipe names, frame lengths, media records and performance counter timestamps follow the existing agent protocol.

Run `AgentLink::forward_media` on a dedicated reader thread with the accepted agent's process handle. Stop and join it before closing either the process handle or the link. Create a fresh [AgentMedia](ipc/agent_media.hpp) per agent generation. On an authorized display change call `attach` with that viewer's display mask and audio permission. The service rechecks these permissions on transfer. Subscribers share immutable encoded data. Each queue is limited to 4 MiB of payload and 512 records, in addition to the worker's in-flight record. Exceeding either limit ends that feed. Audio subscribers receive the most recent layout before new audio packets.

Each picture in the ring carries the number of the start command that produced it. The service starts delivery only when that number matches the current stream of the viewer. It skips pictures that still wait in the ring or in a queue when the viewer moves to another stream. It completes a picture whose first part has already gone to the network process. The [worker test](tests/worker.cpp) covers this for the lead and a follower.

After track negotiation drain `TransportSocket::media` until it returns false. That empty read subscribes to the next arrival. Resume when `HostChannels::take_media_ready()` returns true. The pipe reader only signals the session. Replacing a subscription or ending a worker generation invalidates its outstanding notifications. The [four-reader test](tests/agent_media.cpp) checks concurrent publication, layout ordering, overload and subscriber lifetime.

The standalone target needs a C++20 compiler and the Windows SDK. Configure the architecture for the runner.

```powershell
cmake -S native/ipc -B target/ipc-x64 -A x64
cmake --build target/ipc-x64 --config Release
ctest --test-dir target/ipc-x64 -C Release --output-on-failure
```

Repeat with `-A ARM64` in a separate build directory on ARM64. The [two-process test](tests/agent_ipc.cpp) requires an isolated LocalSystem runner. An ordinary account gets a skipped test. The test exchanges payloads up to 4 MiB, wraps the media ring and exercises incorrect peers, an exited agent and connect, read and write deadlines. It launches only another copy of the test executable. The portable ring test also runs on macOS and Linux. The restricted network worker has its own protocol and never receives either console pipe or the mapping.

## Local discovery

The [Mac search](client/nearby_system.cpp) browses for `_desktoparc._tcp` through the system's DNS-SD service. For each instance it keeps queries for the SRV and TXT records and for the addresses of the SRV target open, and it starts again five seconds after an error. The [directory](client/nearby.cpp) reads the record contents and merges the results of several network interfaces into one computer. A computer needs a port, a text record, a local target and an address. Subnet matches come first. The list excludes IPv6 link-local addresses without an interface scope. Discovery records are hints. Signaling still requires host identity verification.

The [Swift browser](client/NearbyBrowser.swift) copies the borrowed C event before returning and ends the search on stop. The [nearby test](tests/nearby.cpp) covers invalid records, address selection, changes of a computer, the event sequence and the complete UDP payload for two wake addresses. On a Mac it also registers a computer with the system for local programs alone and checks that the search finds it, loses it and finds it again with new details. Actual wake requests validate all saved addresses before sending a packet for each to port 9 on every local broadcast interface. The Apple fixture uses the app’s list model with a scripted source. Physical LAN discovery, host advertisements and hardware wake still need validation.

## Scheduling measurements

The [wait probe](tools/wait_probe.cpp) uses the simulator’s `SessionWake` timeout path. Run `arc-wait-probe baseline` on each machine. On Windows also run `arc-wait-probe timer` and `arc-wait-probe stream`. Each command starts a fresh process. The timer mode requests 1 ms resolution. Stream mode adds the hidden-window timer override and above-normal process and calling-thread priorities, and checks their readback. The process releases its timer request before writing the CSV. All modes leave GPU scheduling alone. Any unsupported setting fails the measurement.

Preserve stdout, stderr, exit status, build hash, OS version, CPU, power plan and background workload per run. Each row gives the request, elapsed time and lateness in microseconds. Report median, p95 and p99 separately for each of the six requested durations. Use identical load and rotate mode order between repetitions. `--smoke` exercises six waits for CTest. A full measurement has 1,000 samples per duration. These samples exclude packet wakeups and do not establish end-to-end performance. Measure capture, encode, packet processing, actual pacing deadlines, decode and display in the live comparison.

## Service boundary

The host service can start or withdraw one broker connection attempt through [the worker bridge](core/worker_bridge.cpp). Each attempt receives a fresh connection ID within the current worker generation. A replacement cancels the previous attempt. The network process receives the canonical HTTPS origin, optional certificate pin and configured proxy URL on each attempt. On its own thread it can submit one broker challenge through the [authentication callback](broker/link.hpp). The service checks the generation, connection ID, request order, host role, protocol major, origin and canonical 32-byte nonce. It builds the authentication message using its own host profile and device key. The worker cannot provide a signing payload or request an enrollment signature.

The [Windows dialer](broker/host_dial.cpp) uses an explicit HTTP proxy first. Otherwise [WinHTTP](broker/windows_lookup.cpp) tries automatic discovery and consults the machine configuration if discovery fails. A successful DIRECT decision takes precedence over that configuration. The dialer exposes its selection for TURN over TCP or TLS. It resolves only the proxy when tunneling and verifies the target inside CONNECT. Each connection step has ten seconds and each handshake signal has twenty. Withdrawal cancels pending proxy, DNS and socket work. The DNS fixture simulates a late resolver callback. The PAC, CONNECT and TLS cancellation fixtures stall real loopback connections.

The [worker test](tests/worker.cpp) counts signing calls using an ephemeral device. The [network session broker test](tests/network_session.cpp) verifies the response with the public key and stalls the broker thread while a direct client exchanges video, input, clipboard and files. Withdrawing the broker cancels the stalled operation. These tests use synthetic challenges. The installed host does not yet start the broker link.

The [worker protocol](core/worker.proto) has a dedicated protobuf schema. The [service dispatcher](core/worker.cpp) accepts a bounded subset of requests on a service-owned connection. It checks worker generation, request order, peer proof and a one-use negotiation number before signing a host fingerprint. The host state machine checks sign-in and input ownership. The dispatcher checks the selected display and outstanding media credit. The [worker test](tests/worker.cpp) runs the contract in process. The test counts signing calls on accepted and rejected requests and checks revocation if the signer fails during renegotiation. The [service bridge](core/worker_bridge.cpp) sends a connection and one-use negotiation permit over a [framed channel](ipc/worker_channel.hpp). Commands are capped at 65 KiB including the header, except for file messages which allow 256 KiB plus 1 KiB of framing. The pipe checks the absolute limit before allocating the body and the dispatcher applies the operation limit. A pipe timeout, malformed worker command or loss of the worker revokes the generation and releases its sessions before the bridge drops the channel. The next launch uses a new generation. Stale service callbacks cannot authorize a negotiation on a reused connection ID.

The [Windows launcher](ipc/worker_process.cpp) takes the trusted executable path, primary service logon token and expected account SID from the service. It requires a session-zero service identity, rejects administrative, SYSTEM and NetworkService tokens, removes all privileges except directory traversal and starts a detached process with a write restriction. The restricting SIDs are World, the service logon SID and Write Restricted Code. Objects writable only by the service account fail the second access check. It constructs a fresh environment. The explicit handle list contains two protocol endpoints, a null device for stdin and stdout, and a write-only stderr pipe. The host drains stderr independently and logs warnings tagged `arc-network stderr` with up to 1,024 bytes of sanitized UTF-8 per line. All workers share a burst of eight messages with one credit restored every five seconds. The next accepted line includes the number suppressed. The worker has no handle to the log file. A single-process job assigned at creation terminates the worker when the service drops its last job handle. The preview uses LocalService. The installed worker uses the account provisioned by the Windows installer and the SID recorded during setup.

[DirectService](core/direct_service.cpp) owns the listener, TLS keys and sessions for one worker generation. Its default limits allow 64 concurrent connections, including at most 32 awaiting a verified offer. TLS, WebSocket upgrade, identification and the first signed answer each have ten seconds. Writes have a separate ten-second deadline. For each TLS peer the worker can request at most one outstanding read and one write, each up to 16 KiB. IPC waits indefinitely between messages. The first byte starts a five-second deadline for the rest of the frame. Call stop from another thread and join the run thread before destroying the service.

[Transport](core/direct_transport.cpp) runs the WebSocket parser and routes replies to the session that requested them. Each session processes its WebSocket on its own thread. One read stays pending while the session serves its media, so a message that arrives in parts never holds the media up. The worker checks the client proof and the service verifies it independently before signing. An invalid peer or expired handshake closes that connection. A worker protocol violation stops the generation. The [split test](tests/split_direct.cpp) covers concurrent clients, changed pins, rejected proofs, idle peers, large messages and sign-in across a process boundary. In a full macOS or Linux build the [RTC test](tests/split_rtc.cpp) signs in twice through a libdatachannel control channel with a paired client and a software host signer. A third connection requests a host display, negotiates a video track and compares a complete H.264 keyframe at the native video sink with the original fixture.

Only an active session can receive a service-approved media feed. The service signs a track change using its stored DTLS fingerprint and checks the peer answer against the original client fingerprint and pending negotiation number. The wire proof covers the fingerprint. The negotiation number is local to IPC. The client must answer within the configured stage deadline. A changed DTLS identity requires a new connection.

The worker requests an [agent record](core/ring.hpp) in blocks of at most 64 KiB. Only one record up to 4 MiB can be in flight per feed. The service checks the display mask or audio grant before releasing any bytes. The worker passes only a complete record to the consumer and acknowledges the exact size after consumption. A feed with no available data returns immediately. The service owner must provide a nonblocking source of approved records. The [forwarding test](tests/split_media.cpp) signs in four independent viewers. It produces synthetic video at 60 Hz on each of three displays and audio at 100 Hz, with larger pictures every second. Run `split-media-test --measure` for 12 seconds of data. Each reader verifies order, timestamps and every payload byte. The JSON reports per-viewer bytes and elapsed time, delay from the start of the ring write to consumption, delay from schedule to consumption and service clock-probe round trips. Times are in microseconds. The producer and ring reader run on the same thread. The worker runs in a separate process. This excludes capture, console agent scheduling, network transport, decoding and presentation. Windows requires the same isolated runner as the other service tests.

Pointer shapes, pointer positions, the capture hint and lock key states go from the console agent through the service to every active client. The service checks the size of each shape and keeps the current shape, hint and lock keys for clients that sign in later or stay connected while the agent restarts. The worker can only forward them. The worker protocol has no request that carries them back. For each connection [HostChannels](core/host_channels.cpp) sends the pixels of a shape once and its hash as long as the client keeps it. It sends a shape or position only when the network has confirmed nearly everything before it on that channel, and until then a newer one replaces it. The [pointer session test](tests/pointer_session.cpp) uses the real client library behind the service and worker. It covers the largest shapes, the cache of 64 shapes, a second viewer, a new agent and a reconnect. On Linux it also holds back the network packets for a while and checks that only the latest values follow.

Build the service targets with C++20, OpenSSL 3, protobuf with a matching host `protoc`, Boost.Asio and Beast headers, and nlohmann JSON. Set `ARC_BOOST_HEADERS` to the include directory containing `boost/beast.hpp` if it is outside the prefix. Install the libraries for the runner architecture in the selected CMake prefix.

```powershell
cmake -S native -B target/service-x64 -A x64 -DARC_SERVICE_ONLY=ON -DCMAKE_PREFIX_PATH="$env:ARC_SERVICE_PREFIX"
cmake --build target/service-x64 --config Release
ctest --test-dir target/service-x64 -C Release --output-on-failure
```

Repeat on ARM64 with `-A ARM64` and a separate build directory. Use an isolated LocalSystem runner with a test binary directory readable by LocalService. The [Windows process test](tests/worker_process.cpp) uses a LocalService test logon and checks job teardown, restricted privileges, denied console resources, unrelated handle and environment exclusion, UDP binding and restart. The [bridge test](tests/worker_bridge.cpp) launches copies of its own test binary. It checks proof validation, sign-in, input, renegotiation, abrupt exit, stale generations and restart. The Windows version uses the launcher and inherited pipes. macOS and Linux use a local socket pair across process replacement and also exercise stalls inside a header and body, a truncated body, an oversized length and a silent signed-in child. Windows tests that require LocalSystem report a skip under other accounts. Skipped tests provide no isolation evidence.

[Generated-input tests](tests/protocol_properties.cpp) exercise binary framing, input reports, ring records, video payloads, RTP and TWCC, direct signaling and broker messages. Run `properties-test SEED ITERATIONS` to replay a series. CTest uses seed 71527 and 2,000 iterations. A separate [libFuzzer target](tests/transport_fuzz.cpp) checks TWCC encode/decode, RTX sequence and payload restoration, duplicate requests and fragmented video against generated reference data. Each input exercises the shared receiver across four frame boundaries, with a mix of original and retransmitted packets, out-of-order delivery and a receiver poll after each packet. In a separate build directory, use Clang with the libFuzzer runtime and add `-DARC_FUZZ=ON` to the CMake configuration. Run the following in that build directory.

```sh
cmake --build . --target transport-fuzz signals-fuzz discovery-fuzz
mkdir -p corpus signals-corpus discovery-corpus
./transport-fuzz -runs=100000 -seed=71527 -max_len=4096 corpus
./signals-fuzz -runs=100000 -seed=71527 -max_len=4096 signals-corpus
./discovery-fuzz -runs=100000 -seed=71527 -max_len=1024 discovery-corpus
```

All three targets use address and undefined behavior sanitizers without network input. [Discovery](tests/discovery_fuzz.cpp) checks the parsing of SRV and TXT record contents. The [signaling target](tests/signals_fuzz.cpp) checks direct JSON round trips, broker forwarding, required fields and worker IPC framing, including separation of request and reply tags. It generates protocol objects locally and never uses an identity key.

## Session fixtures

On loopback the direct session test uses a self-signed P-256 device certificate and a TLS WebSocket. The client checks the host public key before the HTTP upgrade. It sends a greeting followed by the signed offer. Both parties check the DTLS fingerprint and sender role on initial exchange and renegotiation. The relay tests exchange signaling in memory to keep their network captures limited to the media and data paths. Both paths use the paired-device challenge over the control channel before exercising input. The test account never invokes an OS account API.

The host state machine and its shared sign-in records run on one owner thread. Access records have an in-memory JSON import and export. The synchronous socket adapter expects its owner to arrange deadlines and cancellation. On a Windows host, DirectService does this, the restricted worker parses network data, and the [paired device store](host/paired.cpp) saves changes to disk.

## Fixtures and scope

The wire, identity and keyboard samples and the estimator recording come from DesktopArc `7dcc9b8`. [Wire samples](tests/fixtures/wire.json) exercise the protobuf and JSON contracts. The [identity fixture](tests/fixtures/identity.txt) contains a public key, its fingerprint representations and five test signatures. The [keyboard trace](tests/fixtures/keyboard.trace) contains 10,000 operations and expected actions. The [replay archive](tests/fixtures/screen-input.tar.xz) records 23 tests of the original estimator from str0m `6fb25085`, whose results this estimator reproduces. The [estimator test](tests/estimator.cpp) adds six simulated cases where it decides differently on purpose. The estimator carries its [MIT notice](core/LICENSE-str0m.txt).

The three `frame.*` fixtures are single 320 × 192 test-pattern frames encoded with FFmpeg using h264_videotoolbox, hevc_videotoolbox and libsvtav1. The AV1 sample omits the leading temporal delimiter. The build and tests need no external encoder.

The transport provides shared pacing and bounded reassembly for H.264, HEVC and AV1. The simulator and the three-display session share the [video sender](core/video_source.cpp) and [receiver](core/video_receiver.cpp). Each receiver binds the negotiated primary stream and optional repair stream to one display. It acknowledges transport padding, restores the original sequence numbers of retransmissions, and groups missing packets into RTCP NACK bitmasks. It withholds dependent frames at startup and after loss, repeating the keyframe request every 500 ms until recovery. Replacing a track discards its pending repairs and decoder state. All displays contribute to one transport feedback log.

The [reordering queue](core/rtp.cpp) indexes RTP marker bits and timestamp changes as packets arrive. A repair updates the boundaries on either side of the gap. This keeps frequent polling from rescanning an incomplete frame. An incomplete frame holds back later ones until its repairs arrive or a later keyframe is complete, which needs nothing before it. The receiver requests a missing packet again after a round trip and 5 ms. From the fourth request on it doubles the interval up to half a second. Once a packet of a keyframe has arrived, it requests nothing before that keyframe. A sender may have dropped a packet without saying so. The receiver therefore also asks for a keyframe when the oldest request is a second old, or eight round trips on a slower path, and it still accepts the repair. The [H.264 and HEVC assembler](core/video.cpp) appends fragments directly to a private frame buffer and publishes it only after validation. The session fixture sends all three through the shared pacer and tests Opus in both directions. Its direct synthetic run withholds an interior fragment from each display plus the first HEVC repair. It verifies the returned frames byte for byte and checks for shared transport feedback. The same run transfers files exceeding the acknowledgment window and multi-megabyte clipboard contents in both directions. The channel test checks file backpressure, stale unreliable messages, ordered delivery, mid-transfer control traffic and Linux loopback retransmission after a dropped click. The file store verifies digests with OpenSSL, creates partial files exclusively and publishes without overwriting existing files. The broker container is a test artifact. Product packaging and signing remain separate.
