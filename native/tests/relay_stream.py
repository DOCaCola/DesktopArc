#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Stream framing, HTTP CONNECT and TLS with a private loopback fixture."""
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
from platform_trust import issue

def serve(conn, port, mode, context):
    conn.settimeout(6)
    if mode != "direct":
        request = b""
        while not request.endswith(b"\r\n\r\n"):
            part = conn.recv(512)
            if not part or len(request) > 1024:
                raise RuntimeError("invalid CONNECT request")
            request += part
        authority = f"127.0.0.1:{port}"
        assert request == f"CONNECT {authority} HTTP/1.1\r\nHost: {authority}\r\n\r\n".encode()
        if mode == "denied":
            conn.sendall(b"HTTP/1.1 403 Forbidden\r\n\r\n")
            return
        conn.sendall(b"HTTP/1.1 200 OK\r\n\r\n")
    if mode in ("tls", "untrusted"):
        try:
            conn = context.wrap_socket(conn, server_side=True)
        except ConnectionResetError as error:
            # Winsock can reset the socket before Python reads the TLS alert.
            # The client must still report the specific issuer error.
            if mode != "untrusted" or getattr(error, "winerror", None) != 10054:
                raise
            return
        except ssl.SSLError as error:
            if mode != "untrusted" or error.reason != "TLSV1_ALERT_UNKNOWN_CA":
                raise
            return
        if mode == "untrusted":
            raise RuntimeError("untrusted server accepted")
    with conn:
        payload = bytearray()
        while len(payload) < 16:
            chunk = conn.recv(16 - len(payload))
            if not chunk:
                raise RuntimeError("truncated stream")
            payload.extend(chunk)
        assert payload == b"\x40\x01\x00\x03abc\x00" * 2
        conn.sendall(payload[:3])
        conn.sendall(payload[3:])

def run(exe, folder, context, mode):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
        listener.listen()
        listener.settimeout(7)
        with subprocess.Popen([exe, mode, str(port)], cwd=folder) as child:
            with listener.accept()[0] as conn:
                serve(conn, port, mode, context)
            if child.wait(timeout=7) != 0:
                raise RuntimeError(f"failed TURN stream case {mode}")
    print(f"Passed {mode}")

if __name__ == "__main__":
    exe = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work)
        issue(folder, "root", 1)
        issue(folder, "other", 2)
        issue(folder, "server", 3, "root", "serverAuth")
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(folder / "server.pem", folder / "server.key")
        for mode in ("direct", "proxy", "denied", "tls", "untrusted"):
            run(exe, folder, context, mode)
