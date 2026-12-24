#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Return a synthetic XOR-MAPPED-ADDRESS to a loopback STUN client."""
import socket
import struct
import subprocess
import sys


def exercise(family, address, mapped):
    with socket.socket(family, socket.SOCK_DGRAM) as server:
        server.bind((address, 0))
        server.settimeout(0.1)
        with socket.socket(family, socket.SOCK_DGRAM) as reserve:
            for port in range(40401, 40500):
                try:
                    reserve.bind((address, port))
                    break
                except OSError:
                    continue
            else:
                raise RuntimeError("no test ICE port available")
        args = [sys.argv[1], address, str(server.getsockname()[1]), str(port), mapped]
        with subprocess.Popen(args) as client:
            try:
                requests = 0
                while client.poll() is None:
                    try:
                        packet, remote = server.recvfrom(2048)
                    except socket.timeout:
                        continue
                    assert remote[:2] == (address, port)
                    kind, length, cookie = struct.unpack_from("!HHI", packet)
                    assert kind == 1 and length == len(packet) - 20 and cookie == 0x2112A442
                    raw = socket.inet_pton(family, mapped)
                    encoded = bytes(x ^ y for x, y in zip(raw, packet[4:20]))
                    data = struct.pack("!HHHH", 0x20, len(raw) + 4, 1 if len(raw) == 4 else 2,
                                       44444 ^ (cookie >> 16)) + encoded
                    server.sendto(struct.pack("!HH", 0x101, len(data)) + packet[4:20] + data, remote)
                    requests += 1
                assert client.returncode == 0 and requests > 0
                print(f"{address} port {port} gathered {mapped}")
            finally:
                if client.poll() is None:
                    client.kill()


exercise(socket.AF_INET, "127.0.0.1", "192.0.2.1")
exercise(socket.AF_INET6, "::1", "2001:db8::1")
