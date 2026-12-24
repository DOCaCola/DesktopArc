#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Run only inside a fresh, isolated simulator container."""
from pathlib import Path
import socket
import select
import time
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import matrix


def check_shutdown(destination, abort):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        with subprocess.Popen(["arc-linksim", "powersave", "--sleep-ms", "0", "--beacon-ms", "2000",
                               "--finish-fd", "0"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True) as radio:
            try:
                first = radio.stdout.readline()
                assert first == "ready\n", first
                sender.sendto(b"last packet", destination.getsockname())
                wake = radio.stdout.readline()
                assert wake.startswith("wake_ms "), wake
                if abort:
                    radio.kill()
                    radio.wait()
                    assert radio.returncode < 0
                    try:
                        sender.sendto(b"must not bypass the filter", destination.getsockname())
                    except PermissionError:
                        pass
                    destination.settimeout(0.25)
                    try:
                        destination.recv(1024)
                    except socket.timeout:
                        pass
                    else:
                        raise AssertionError("traffic continued without radio")
                else:
                    radio.stdin.write("D")
                    radio.stdin.flush()
                    destination.settimeout(5)
                    assert destination.recv(1024) == b"last packet"
                    assert radio.wait(timeout=5) == 0
                text = first + wake + radio.stdout.read()
                with tempfile.TemporaryDirectory() as work:
                    log = Path(work) / "radio.log"
                    log.write_text(text)
                    assert matrix.radio_active(log) == (not abort), text
                if not abort:
                    assert "draining 1 " in text and "drained 1 " in text, text
            finally:
                if radio.poll() is None:
                    radio.kill()


def check_pressure(destination):
    """Measure nonblocking UDP admission while the simulated radio holds a burst."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        sender.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1024 * 1024)
        capacity = sender.getsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF)
        sender.setblocking(False)
        endpoint = destination.getsockname()
        packet = bytes(1200)
        with subprocess.Popen(["arc-linksim", "powersave", "--sleep-ms", "0", "--beacon-ms", "2000",
                               "--finish-fd", "0"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True) as radio:
            try:
                assert radio.stdout.readline() == "ready\n"
                assert sender.sendto(packet, endpoint) == len(packet)
                assert radio.stdout.readline().startswith("wake_ms ")
                # Stay well below the configured 4096-packet filter limit.
                for count in range(1, 2000):
                    try:
                        assert sender.sendto(packet, endpoint) == len(packet)
                    except BlockingIOError as error:
                        print("UDP blocked", count, "packets, errno", error.errno, "SO_SNDBUF", capacity)
                        break
                else:
                    print("UDP accepted whole burst without blocking, SO_SNDBUF", capacity)
                radio.stdin.write("D")
                radio.stdin.flush()
                start = time.monotonic()
                assert select.select([], [sender], [], 5)[1]
                print("UDP writable after", round((time.monotonic() - start) * 1000, 2), "ms")
                text = radio.stdout.read()
                assert radio.wait(timeout=5) == 0 and "drained " in text, text
            finally:
                if radio.poll() is None:
                    radio.kill()


if __name__ == "__main__":
    if not Path("/.dockerenv").exists() or {name for _, name in socket.if_nameindex()} != {"lo"}:
        raise SystemExit("use a disposable --network none container")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as destination:
        destination.bind(("127.0.0.1", 0))
        subprocess.run(["iptables", "-A", "OUTPUT", "-o", "lo", "-p", "udp", "--dport",
                        str(destination.getsockname()[1]), "-j", "NFQUEUE", "--queue-num", "0"], check=True)
        check_shutdown(destination, False)
        check_shutdown(destination, True)
        check_pressure(destination)
    print("Radio held-packet drain and early termination passed")
