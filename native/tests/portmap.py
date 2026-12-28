#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""A local UDP gateway observes the C++ mapping worker's wire traffic."""
from http.server import BaseHTTPRequestHandler
from socketserver import TCPServer
import ipaddress
import xml.etree.ElementTree as ET
import socket
import struct
import subprocess
import sys
import time


def mapped(address):
    return ipaddress.IPv6Address("::ffff:" + address).packed


def serve(sock, protocol, internal=40401):
    source = nonce = last = None

    def request():
        nonlocal source, last
        while True:
            packet, peer = sock.recvfrom(1100)
            if source is None:
                source = peer
            assert source == peer
            # The worker repeats a request that is not answered within 250 ms.
            if packet != last:
                last = packet
                return packet

    if protocol in ("pmp", "igd", "permanent", "foreign"):
        assert request()[:2] == b"\x02\x01"
        sock.sendto(b"\x02\x81\x00\x01" + bytes(20), source)
    if protocol in ("igd", "permanent", "foreign"):
        assert request() == bytes(2)
        sock.sendto(b"\x00\x80\x00\x01" + bytes(8), source)
        return
    session = protocol in ("stable", "remap", "renew-failure")
    worker = protocol == "worker" or session
    renewed = 40999 if protocol in ("stable", "renew-failure") else 41000
    ports = (40999, renewed, 0) if protocol == "worker" else (40999, renewed, renewed, 0)
    for i, port in enumerate(ports):
        seconds = 600 if port else 0
        granted = 300 if port else 0
        prior = ports[i - 1] if i and port else 0
        if worker and port and i < len(ports) - 2:
            granted = 1
        if protocol == "pcp" or worker:
            packet = request()
            if worker and i and port:
                assert time.monotonic() - sent >= 0.4, "early lease renewal"
            if nonce is None:
                nonce = packet[24:36]
                if internal is None:
                    internal = struct.unpack_from("!H", packet, 40)[0]
                    assert internal
            suggested = mapped("203.0.113.7" if prior else "0.0.0.0")
            assert packet == (struct.pack("!II", 0x02010000, seconds) + mapped("127.0.0.1") +
                              nonce + struct.pack("!IHH", 17 << 24, internal, prior) + suggested)
            answer = (struct.pack("!II", 0x02810000, granted) + bytes(16) + packet[24:42] +
                      struct.pack("!H", port) + mapped("203.0.113.7"))
            if protocol == "renew-failure" and i == 1:
                answer = struct.pack("!I", 0x02810001) + bytes(20)
            if not i:
                # A stale PCP response must not be accepted for this socket.
                stale = bytearray(answer)
                stale[24] ^= 1
                stale[43] ^= 1
                sock.sendto(stale, source)
        else:
            if port:
                assert request() == bytes(2)
                sock.sendto(struct.pack("!II", 0x00800000, 1) + socket.inet_aton("203.0.113.7"), source)
            assert request() == struct.pack("!IHHI", 65536, 40401, prior if i else 40401, seconds)
            answer = struct.pack("!IIHHI", 0x00810000, 1, 40401, port, granted)
        sent = time.monotonic()
        sock.sendto(answer, source)
        if worker:
            # Consecutive renewals may have identical suggested endpoints.
            last = None


SERVICE = "urn:schemas-upnp-org:service:WANIPConnection:2"


class Router(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def send(self, body, status=200):
        data = body.encode()
        self.send_response(status)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        assert self.path == "/igd/device.xml"
        path = "http://192.0.2.1:123/foreign" if self.server.mode == "foreign" else "control"
        self.send(f"""<root xmlns="urn:schemas-upnp-org:device-1-0"><device><serviceList><service>
        <serviceType>{SERVICE}</serviceType><controlURL>{path}</controlURL>
        </service></serviceList></device></root>""")

    def do_POST(self):
        assert self.path == "/igd/control"
        action, expected = self.server.steps.pop(0)
        assert self.headers["SOAPAction"] == f'"{SERVICE}#{action}"'
        envelope = ET.fromstring(self.rfile.read(int(self.headers["Content-Length"])))
        payload = envelope[0][0]
        assert payload.tag == f"{{{SERVICE}}}{action}"
        fields = {e.tag: e.text for e in payload}
        if action != "GetExternalIPAddress":
            assert fields["NewProtocol"] == "UDP" and not fields["NewRemoteHost"]
            if action != "DeletePortMapping":
                assert fields["NewInternalPort"] == "40401"
                assert fields["NewInternalClient"] == "127.0.0.1"
                assert fields["NewEnabled"] == "1"
                assert fields["NewLeaseDuration"] == ("0" if expected == "permanent" else "600")
            reserved = action == "DeletePortMapping" or expected == "renewed"
            assert fields["NewExternalPort"] == ("40999" if reserved else "40401")
        status = 200
        if isinstance(expected, int):
            status = 500
            body = (f"<s:Fault><detail><UPnPError><errorCode>{expected}</errorCode>"
                    "</UPnPError></detail></s:Fault>")
        else:
            result = ""
            if action == "GetExternalIPAddress":
                result = f"<NewExternalIPAddress>{expected}</NewExternalIPAddress>"
            if action == "AddAnyPortMapping":
                result = "<NewReservedPort>40999</NewReservedPort>"
            body = f'<u:{action}Response xmlns:u="{SERVICE}">{result}</u:{action}Response>'
        self.send('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
                  + body + '</s:Body></s:Envelope>', status)


def discovery(sock, router, mode):
    data, peer = sock.recvfrom(8192)
    assert data.startswith(b"M-SEARCH * HTTP/1.1") and b"InternetGatewayDevice:1" in data
    for host in ("192.0.2.1", "127.0.0.1"):
        location = f"http://{host}:{router.server_address[1]}/igd/device.xml"
        sock.sendto(f"HTTP/1.1 200 OK\r\nLOCATION: {location}\r\n\r\n".encode(), peer)
    router.timeout = 4
    router.mode = mode
    router.steps = [("GetExternalIPAddress", "203.0.113.7"), ("AddPortMapping", 718)]
    if mode == "permanent":
        router.steps += [("AddAnyPortMapping", 725), ("AddAnyPortMapping", "permanent")]
    else:
        router.steps += [("AddAnyPortMapping", "ok"), ("GetExternalIPAddress", "203.0.113.8"),
                         ("AddPortMapping", "renewed")]
    router.steps.append(("DeletePortMapping", "ok"))
    if mode == "foreign":
        router.steps.clear()
    for _ in range(1 + len(router.steps)):
        router.handle_request()
    assert not router.steps


def stun(sock):
    packet, source = sock.recvfrom(1024)
    assert source[0] == "127.0.0.1" and packet[:2] == bytes((0, 1))
    address = socket.inet_aton("203.0.113.7")
    encoded = bytes(a ^ b for a, b in zip(address, packet[4:8]))
    answer = struct.pack("!HH", 0x101, 12) + packet[4:20]
    sock.sendto(answer + struct.pack("!HHHH", 0x20, 8, 1, 40999 ^ 0x2112) + encoded, source)
    return source[1]


if len(sys.argv) == 3:
    # The direct session survives two renewals, including a retry after rejection.
    for mode in ("stable", "remap", "renew-failure"):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as gateway:
            gateway.bind(("127.0.0.1", 0))
            gateway.settimeout(12)
            args = [sys.argv[1], str(gateway.getsockname()[1]), mode]
            with subprocess.Popen(args, cwd=sys.argv[2]) as program:
                try:
                    serve(gateway, mode, None)
                    assert program.wait(timeout=10) == 0
                    print(f"Network session {mode} passed", flush=True)
                finally:
                    if program.poll() is None:
                        program.kill()
    sys.exit(0)


for mode in ("pcp", "pmp", "worker", "igd", "permanent", "foreign", "gather", "duplicate", "ipv6",
             "unavailable", "relay", "cancel", "cancel-igd"):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as gateway, \
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as ssdp, \
            TCPServer(("127.0.0.1", 0), Router) as router:
        for sock in (gateway, ssdp):
            sock.bind(("127.0.0.1", 0))
            sock.settimeout(4)
        args = [sys.argv[1], str(gateway.getsockname()[1]), mode, str(ssdp.getsockname()[1])]
        with subprocess.Popen(args, stdin=subprocess.PIPE) as program:
            try:
                if mode in ("cancel", "cancel-igd"):
                    if mode == "cancel":
                        assert gateway.recvfrom(1024)[0][:2] == b"\x02\x01"
                    else:
                        serve(gateway, "igd")
                        assert ssdp.recvfrom(8192)[0].startswith(b"M-SEARCH ")
                    program.stdin.write(b"stop\n")
                    program.stdin.flush()
                    assert program.wait(timeout=1) == 0
                    gateway.setblocking(False)
                    try:
                        gateway.recvfrom(1024)
                    except BlockingIOError:
                        pass
                    else:
                        raise AssertionError("gateway retries continued during shutdown")
                    print(f"Gateway {mode} passed", flush=True)
                    continue
                if mode in ("gather", "duplicate"):
                    serve(gateway, "worker", stun(ssdp) if mode == "duplicate" else None)
                elif mode not in ("ipv6", "unavailable", "relay"):
                    serve(gateway, mode)
                if mode in ("igd", "permanent", "foreign"):
                    discovery(ssdp, router, mode)
                assert program.wait(timeout=4) == 0
                if mode in ("ipv6", "unavailable", "relay"):
                    gateway.setblocking(False)
                    try:
                        gateway.recvfrom(1024)
                    except BlockingIOError:
                        pass
                    else:
                        raise AssertionError("unexpected gateway contact")
                print(f"Gateway {mode} passed", flush=True)
            finally:
                if program.poll() is None:
                    program.kill()
