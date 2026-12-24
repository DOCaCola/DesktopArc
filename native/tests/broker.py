#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Start a disposable TLS broker on loopback and exercise its network APIs."""
from pathlib import Path
import asyncio
from contextlib import contextmanager, nullcontext
import hashlib
import threading
import http.client
import re
import urllib.parse
import socket
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import time


@contextmanager
def terminator(port, backend, cert, key):
    """Terminate TLS and relay both HTTP and upgraded connections over loopback."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    ready = threading.Event()
    done = threading.Event()

    async def copy(reader, writer):
        while data := await reader.read(65536):
            writer.write(data)
            await writer.drain()

    async def relay(reader, writer):
        upstream, output = await asyncio.open_connection("127.0.0.1", backend)
        tasks = [asyncio.create_task(copy(reader, output)), asyncio.create_task(copy(upstream, writer))]
        try:
            await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            output.close()
            writer.close()

    async def serve():
        async with await asyncio.start_server(relay, "127.0.0.1", port, ssl=context):
            ready.set()
            while not done.is_set():
                await asyncio.sleep(.05)

    thread = threading.Thread(target=lambda: asyncio.run(serve()), daemon=True)
    thread.start()
    try:
        if not ready.wait(5):
            raise RuntimeError("proxy startup timed out")
        yield
    finally:
        done.set()
        thread.join(5)


def run(root, broker, probe, proxy=False):
    config = root / "broker.toml"
    db = root / "test.sqlite"
    cert = root / "cert.pem"
    key = root / "key.pem"
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
        backend = port
        if proxy:
            with socket.socket() as other:
                other.bind(("127.0.0.1", 0))
                backend = other.getsockname()[1]
    origin = f"https://127.0.0.1:{port}"
    config.write_text(f'''listen = "127.0.0.1:{backend}"
public_url = "{origin}"
database = "{db}"
trusted_proxies = ["127.0.0.1"]
registration = "open"
[tls]
certificate = "{cert}"
key = "{key}"
''')
    if proxy:
        config.write_text(config.read_text().split("[tls]")[0])
    command = [broker, "--config", str(config)]
    generate = [broker, "certificate", "--name", "localhost", "--name", "127.0.0.1",
                "--name", "::1", "--certificate", cert, "--key", key]
    pin = subprocess.check_output(generate, cwd=root, text=True).strip()
    fingerprint = hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert.read_text())).hexdigest()
    assert pin == "certificate SHA-256 " + fingerprint
    assert key.stat().st_mode & 0o077 == 0
    original = key.read_bytes()
    for path in (key, root / "second.key"):
        assert subprocess.run([*generate[:-1], path], cwd=root, stderr=subprocess.PIPE).returncode
    assert not (root / "second.key").exists() and key.read_bytes() == original
    assert hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert.read_text())).hexdigest() == fingerprint
    print("Broker certificate pin, permissions and exclusive creation passed", flush=True)
    subprocess.run([*command, "account", "add", "--email", "demo@example.test", "--name", "Demo"],
                   input=b"test-only-password\n", check=True)
    trust = ssl.create_default_context(cafile=str(cert))

    def web(path, expected, form=None, cookie="", site=origin, address="192.0.2.1"):
        connection = http.client.HTTPSConnection("127.0.0.1", port, context=trust, timeout=5)
        headers = {"Origin": site, "Cookie": cookie, "X-Forwarded-For": "203.0.113.1, " + address}
        body = None
        if form is not None:
            body = urllib.parse.urlencode(form)
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        connection.request("POST" if form is not None else "GET", path, body, headers)
        response = connection.getresponse()
        text = response.read().decode()
        connection.close()
        if response.status != expected:
            raise RuntimeError(f"unexpected HTTP {response.status} for {path}")
        return response, text

    forward = terminator(port, backend, cert, key) if proxy else nullcontext()
    with forward, subprocess.Popen([*command, "serve"]) as server:
        try:
            for _ in range(100):
                if server.poll() is not None:
                    raise RuntimeError("broker exited before listen")
                try:
                    with socket.create_connection(("127.0.0.1", backend), timeout=.2):
                        break
                except OSError:
                    time.sleep(.05)
            else:
                raise RuntimeError("broker startup timed out")
            credentials = {"email": "demo@example.test", "password": "test-only-password", "next": "//other.example"}
            web("/login", 403, credentials, site="https://other.example")
            web("/register", 303, dict(credentials, email="second@example.test", display_name="<Example>"))
            for _ in range(5):
                web("/login", 401, {"email": "absent", "password": "bad"})
            web("/login", 429, credentials)
            auth, _ = web("/login", 303, credentials, address="192.0.2.2")
            if auth.getheader("Location") != "/" or "HttpOnly" not in auth.getheader("Set-Cookie"):
                raise RuntimeError("session or redirect mismatch")
            cookie = auth.getheader("Set-Cookie").split(";")[0]
            web("/device", 200, cookie=cookie)
            url = f"{origin}#sha256={fingerprint}"
            with subprocess.Popen([probe, url, "--approve"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True) as approval:
                try:
                    code = approval.stdout.readline().strip()
                    _, confirm = web("/device?code=" + code, 200, cookie=cookie)
                    if "&lt;Approval&gt;" not in confirm or "<Approval>" in confirm:
                        raise RuntimeError("incorrect name on approval form")
                    web("/device", 200, {"code": code, "decision": "approve"}, cookie)
                    result, _ = approval.communicate("approved\n", timeout=5)
                    if approval.returncode or not re.fullmatch("[0-9a-f]{32}", result.strip()):
                        raise RuntimeError("approved device did not finish enrollment")
                    web("/devices/remove", 303, {"device_id": result.strip()}, cookie)
                finally:
                    if approval.poll() is None:
                        approval.kill()
            _, text = web("/tokens", 200, {}, cookie)
            token = re.search(r"<code>([A-Za-z0-9_-]{43})</code>", text).group(1)
            with subprocess.Popen([probe, url, "--account"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True) as client:
                try:
                    client.stdin.write(token + "\n")
                    client.stdin.flush()
                    code = client.stdout.readline().strip()
                    _, confirm = web("/device?code=" + code, 200, cookie=cookie)
                    if "Test Client" not in confirm:
                        raise RuntimeError("incorrect client on approval form")
                    web("/device", 200, {"code": code, "decision": "approve"}, cookie)
                    log, _ = client.communicate("approved\n", timeout=30)
                    print(log)
                    if client.returncode:
                        raise RuntimeError("broker session failed")
                finally:
                    if client.poll() is None:
                        client.kill()
            _, account = web("/", 200, cookie=cookie)
            if "Test Host" not in account or "Test Client" not in account:
                raise RuntimeError("missing account devices")
            web("/logout", 303, {}, cookie)
            web("/", 303, cookie=cookie)
        finally:
            server.terminate()
            server.wait(timeout=5)
        if server.returncode:
            raise RuntimeError(f"broker exit {server.returncode}")
    devices = subprocess.check_output([*command, "account", "list"], text=True)
    if "Test Client" not in devices or "Test Host" not in devices:
        raise RuntimeError("registration missing after server restart")
    with sqlite3.connect(db) as con:
        host = con.execute("SELECT device_id FROM devices WHERE role='host'").fetchone()[0]
    con.close()
    subprocess.run([*command, "device", "remove", host], check=True)
    if "Test Host" in subprocess.check_output([*command, "account", "list"], text=True):
        raise RuntimeError("removed host is still enrolled")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        run(Path(work), sys.argv[1], sys.argv[2], proxy=sys.argv[3:] == ["--proxy"])
