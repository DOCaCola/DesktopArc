#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
from pathlib import Path
import subprocess
import sys
import tempfile


fixtures = Path(__file__).parent / "fixtures"
codecs = {"h264": 1, "hevc": 2, "av1": 3}
errors = {
    "changed": "Host key changed",
    "bad-offer": "untrusted DTLS fingerprint",
    "bad-codec": "display codec absent",
    "no-monitor": "host display mode unavailable",
}


def exercise(root, mode, swift, api):
    server_mode = "tls" if mode in ("first", "changed") else mode
    host = [sys.argv[1], root, server_mode, fixtures]
    if "--platform" in sys.argv:
        host.append("--platform")
    with subprocess.Popen(host, text=True, stdout=subprocess.PIPE) as server:
        try:
            port, pin = server.stdout.readline().strip().split()
            key = root / "client.key"
            request = [sys.argv[2], "::1" if mode == "ipv6" else "127.0.0.1", "--port", port, "--key", str(key)]
            if mode != "first":
                request.extend(["--pin", "0" * 64 if mode == "changed" else pin])
            if mode == "paired":
                request.append("--paired")
            if mode in codecs or (mode in errors and mode != "changed"):
                request.append("--video")
            if "--disconnect" in sys.argv:
                subprocess.run([sys.argv[2], port, pin, key, mode], check=True, timeout=15)
                assert server.wait(timeout=5) == 0
                print(mode, "passed")
                return
            if swift:
                request = [sys.argv[2], "direct", port, pin, str(key), str(1 if mode in ("resume", "auth-account") else codecs[mode]), mode]
            if api:
                request = [sys.argv[2], port, pin, str(key), fixtures / "frame.h264", mode]
            result = subprocess.run(request, text=True, capture_output=True, timeout=20)
            output = result.stdout, result.stderr
            if swift:
                if result.returncode == 77:
                    sys.exit(77)
                assert result.returncode == 0 and "decoded in" in result.stdout, output
                print(result.stdout.strip())
            elif api:
                assert result.returncode == 0, output
            elif mode in errors:
                assert result.returncode == 1 and errors[mode] in result.stderr, output
                assert "keyframe" not in result.stdout
                if mode == "changed":
                    assert pin in result.stderr
            else:
                assert result.returncode == 0 and pin in result.stdout, output
                if mode != "first":
                    assert "Offered SIGN_IN_METHOD_PAIRED_DEVICE" in result.stdout
                    signed_in = mode == "paired" or mode in codecs
                    assert ("Paired sign-in succeeded" in result.stdout) == signed_in
                    assert ("Wake adapter 00:1a:2b:3c:4d:ef" in result.stdout) == signed_in
                if mode in codecs:
                    assert f"Display 0 codec {codecs[mode]} keyframe " in result.stdout, output
                    assert "bytes at 100000 us" in result.stdout, output
            if server_mode == "tls":
                assert not key.exists()
            assert server.wait(timeout=5) == 0
            print(mode, "passed")
        finally:
            if server.poll() is None:
                server.kill()


with tempfile.TemporaryDirectory() as work:
    swift = sys.argv[3:] == ["--swift"]
    modes = ("first", "changed", "hello", "early", "ipv6", "paired", "paired", "no-monitor",
             "bad-offer", "bad-codec", *codecs, "h264")
    api = "--api" in sys.argv[3:]
    if api:
        modes = ("interactive", "interactive", "sharing", "status", "resume", "restarted", "expired", "changed-resume",
                 "auth-cancel", "auth-swap", "auth-account", "auth-approval", "auth-pair",
                 "display-only", "display-first", "display-last", "display-both", "display-late",
                 "agent-empty", "agent-start", "agent-running", "agent-reoffer",
                 "agent-offer-offline", "agent-offer-monitors", "agent-offer-encoder",
                 "display-refused", "display-unnamed", "display-duplicate", "agent-wake",
                 "agent-wake-encoder", "live-sparse", "live-status", "live-codec", "live-codec-switch", "live-select",
                 "live-reoffer")
    if swift:
        modes = (*codecs, "resume", "auth-account")
    if "--disconnect" in sys.argv:
        modes = ("stop-end", "stop-resume", "bad-offer", "stop-unread", "stop-login",
                 "virtual-saved", "virtual-menu")
    for mode in modes:
        exercise(Path(work), mode, swift, api)
