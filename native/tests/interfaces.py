#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise ICE generations in the path harness's isolated Linux namespace."""
from pathlib import Path
import subprocess
import sys


def ip(*args):
    subprocess.run(["ip", *args], check=True)


def exercise(client):
    def expect(mode, *addresses):
        request = " ".join((mode, *addresses))
        print(request, flush=True)
        print(request, file=client.stdin, flush=True)
        if client.stdout.readline().strip() != "ok":
            raise RuntimeError(f"ICE generation failed for {request}")

    # The two ends use separate prefixes. Link-local and unique-local
    # addresses must stay out of both the trickle stream and local SDP.
    ip("link", "add", "arc0", "type", "veth", "peer", "name", "arc1")
    for n in (0, 1):
        device = f"arc{n}"
        ip("link", "set", device, "up")
        ip("address", "add", f"192.0.2.{n + 1}/32", "dev", device)
        ip("address", "add", f"169.254.1.{n + 1}/16", "dev", device)
        ip("address", "add", f"fd00:{n + 1}::1/64", "dev", device, "nodad")
        ip("address", "add", f"2001:db8:{n + 1}::1/64", "dev", device, "nodad")

    first = ("192.0.2.1", "2001:db8:1::1")
    second = ("192.0.2.2", "2001:db8:2::1")
    expect("automatic", *first, *second)
    ip("link", "set", "arc1", "down")
    expect("automatic", *first)
    ip("link", "set", "arc1", "up")
    # Linux normally drops IPv6 addresses when an interface goes down.
    ip("address", "replace", second[1] + "/64", "dev", "arc1", "nodad")
    expect("automatic", *first, *second)
    expect("select")

    # Each unique-local prefix is a separate address to the ICE library.
    # None may use a slot needed by an eligible address on the other link.
    for n in range(1, 41):
        ip("address", "add", f"fd42:{n}::1/64", "dev", "arc0", "nodad")
    expect("automatic", *first, *second)

    # A rejected address must not suppress a permitted sibling on the
    # same /64, regardless of which one the OS enumerates first.
    sibling = "2001:db8:2::2"
    ip("address", "add", sibling + "/64", "dev", "arc1", "nodad")
    expect("select", second[1])
    expect("select", sibling)

    # Rejected entries must not consume the fixed candidate array.
    for n in range(1, 41):
        ip("address", "add", f"198.51.100.{n}/32", "dev", "arc0")
    expect("select", *second)
    expect("select", "198.51.100.40", *first)


if not Path("/.dockerenv").is_file() or {p.name for p in Path("/sys/class/net").iterdir()} != {"lo"}:
    raise RuntimeError("run in a disposable container with --network none")
with subprocess.Popen([sys.argv[1], "interfaces"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                      text=True) as child:
    try:
        exercise(child)
        child.stdin.close()
        if child.wait(timeout=10):
            raise RuntimeError("ICE test shutdown failed")
    finally:
        if child.poll() is None:
            child.kill()
