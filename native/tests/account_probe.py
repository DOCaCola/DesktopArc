#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise the actual CLI against a disposable account, host and CONNECT proxy."""
import base64
from contextlib import contextmanager, ExitStack
import hashlib
import http.client
import os
from pathlib import Path
import re
import secrets
import select
import socket
import socketserver
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import urlencode

IP = "127.0.0.1"


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


@contextmanager
def process(args):
    with subprocess.Popen(args, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
        try:
            yield child
        finally:
            if child.poll() is None:
                child.terminate()
                child.wait(timeout=5)


@contextmanager
def proxy(ports):
    accepted = []

    class Tunnel(socketserver.StreamRequestHandler):
        def handle(self):
            routes = {f"CONNECT {IP}:{port} HTTP/1.1\r\n".encode(): port for port in ports}
            port = routes.get(self.rfile.readline(512))
            if port is None:
                return
            headers = http.client.parse_headers(self.rfile)
            if headers.get("Proxy-Authorization") != "Basic " + base64.b64encode(b"lab:example").decode():
                self.wfile.write(b"HTTP/1.1 407 Proxy Authentication Required\r\n\r\n")
                return
            with socket.create_connection((IP, port), timeout=5) as remote:
                accepted.append(port)
                self.wfile.write(b"HTTP/1.1 200 Connection Established\r\n\r\n")
                while True:
                    readable, _, _ = select.select([remote, self.request], [], [], 20)
                    if not readable:
                        return
                    for source in readable:
                        try:
                            data = source.recv(65536)
                            if not data:
                                return
                            (remote if source == self.request else self.request).sendall(data)
                        except ConnectionError:
                            return

    with socketserver.ThreadingTCPServer((IP, 0), Tunnel) as listener:
        listener.daemon_threads = True
        thread = threading.Thread(target=listener.serve_forever)
        thread.start()
        try:
            yield f"http://lab:example@{IP}:{listener.server_address[1]}", accepted
        finally:
            listener.shutdown()
            thread.join()


def test(root, broker, peer, probe, fixtures, relay=None, swift=None, shared=None, endings=None):
    if relay and not Path("/.dockerenv").exists():
        raise RuntimeError("run the relay fixture in an isolated container")
    with socket.socket() as reserve:
        reserve.bind((IP, 0))
        port = reserve.getsockname()[1]
    origin = f"https://{IP}:{port}"
    db, cert, key = root / "account.sqlite", root / "cert.pem", root / "key.pem"
    config = root / "broker.toml"
    config.write_text(f'''listen = "{IP}:{port}"
public_url = "{origin}"
database = "{db}"
[tls]
certificate = "{cert}"
key = "{key}"
''')
    ports = [port]
    if relay:
        secret = secrets.token_hex(24)
        relay_port = 39479 if relay == "tls" else 39478
        turn = {"udp": f"turn:{IP}:39478", "tcp": f"turn:{IP}:39478?transport=tcp",
                "tls": f"turns:{IP}:39479"}[relay]
        with config.open("a") as out:
            out.write(f'\n[relays]\nurls = ["{turn}"]\nsecret = "{secret}"\n')
        if relay != "udp":
            ports.append(relay_port)
    command = [broker, "--config", config]
    subprocess.run([*command, "certificate", "--name", IP, "--certificate", cert, "--key", key],
                   cwd=root, check=True, stdout=subprocess.DEVNULL)
    fingerprint = hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert.read_text())).hexdigest()
    url = origin + "#sha256=" + fingerprint
    account = {"email": "demo@example.test", "password": "test-only-password"}
    subprocess.run([*command, "account", "add", "--email", account["email"], "--name", "Demo"],
                   input=account["password"] + "\n", text=True, check=True)
    token = secrets.token_urlsafe(32)
    second_token = secrets.token_urlsafe(32)
    with sqlite3.connect(db) as con:
        for value in ([token, second_token] if shared else [token]):
            con.execute("INSERT INTO enrollment_tokens(token_hash,account_id,expires) VALUES (?,1,?)",
                        (hashlib.sha256(value.encode()).digest(), int(time.time()) + 600))
    con.close()

    def web(path, body, cookie=""):
        connection = http.client.HTTPSConnection(IP, port, context=ssl.create_default_context(cafile=str(cert)), timeout=5)
        connection.request("POST", path, urlencode(body),
                           {"Origin": origin, "Cookie": cookie, "Content-Type": "application/x-www-form-urlencoded"})
        response = connection.getresponse()
        response.read()
        connection.close()
        check(response.status in (200, 303), f"{path} returned {response.status}")
        return response

    with ExitStack() as stack:
        if relay:
            args = ["turnserver", "-n", "--listening-ip="+IP, "--relay-ip="+IP, "--listening-port=39478",
                    "--tls-listening-port=39479", "--min-port=45400", "--max-port=45499",
                    "--no-cli", "--allow-loopback-peers", "--no-tcp-relay", "--realm=local.test",
                    "--use-auth-secret", "--static-auth-secret="+secret, "--no-multicast-peers",
                    "--cert="+str(cert), "--pkey="+str(key), "--pidfile="+str(root / "test.pid"),
                    "--log-file=stdout", "--relay-threads=1", "--userdb="+str(root / "test.db")]
            os.environ["SSL_CERT_FILE"] = str(cert)
            logs = stack.enter_context(tempfile.TemporaryFile())
            turn = stack.enter_context(subprocess.Popen(args, cwd=root, stdout=logs, stderr=subprocess.STDOUT))
            stack.callback(turn.terminate)
            time.sleep(.5)
            check(turn.poll() is None, "TURN server failed to start")
        def start_broker():
            server = stack.enter_context(process([*command, "serve"]))
            for _ in range(100):
                check(server.poll() is None, "broker exited")
                try:
                    with socket.create_connection((IP, port), timeout=.2):
                        return server
                except OSError:
                    time.sleep(.05)
            raise TimeoutError("broker listen")

        server = start_broker()
        tunnel, accepted = stack.enter_context(proxy(ports))
        cookie = web("/login", account).getheader("Set-Cookie").split(";")[0]
        with process([peer, root, "broker-resume" if swift else "broker-close" if endings else "broker", fixtures, url]) as host:
            host.stdin.write(token + "\n")
            host.stdin.flush()
            device, pin = host.stdout.readline().strip().split()
            common = ["--broker", url, "--key", root / "client.key", "--bind", IP]
            via = ["--proxy", tunnel]
            def approve(child, decision):
                prompt = child.stdout.readline().strip()
                if swift and prompt == "This test needs a Metal device" and child.wait(timeout=5) == 77:
                    sys.exit(77)
                match = re.fullmatch(re.escape("Open " + origin + "/device and enter ") +
                                     r"([A-Z]{4}-[A-Z]{4}) \(valid for 600 seconds\)", prompt)
                check(match, "expected broker enrollment request")
                web("/device", {"code": match.group(1), "decision": decision}, cookie)

            if swift:
                for decision in ("decline", "approve"):
                    before = accepted.count(port)
                    with process([swift, "enroll", url, tunnel, root / "client.key"]) as job:
                        approve(job, decision)
                        output, _ = job.communicate(timeout=20)
                        check(job.returncode == 0 and f"Swift enrollment {decision}d" in output, output)
                    # Two codes, one poll and on approval the model's automatic account connection.
                    check(accepted.count(port) - before == (4 if decision == "approve" else 3),
                          "unexpected request count after enrollment cancellation")
                print("Swift enrollment cancellation, denial and approval passed", flush=True)

            before = accepted.count(port)
            with process([probe, "Probe Host", *common, *via, "--paired"]) as first:
                if not swift:
                    approve(first, "approve")
                output, _ = first.communicate(timeout=25)
                check(first.returncode == 0 and pin in output and "Paired sign-in succeeded" in output,
                      "first broker probe failed")
            check(host.stdout.readline().strip() == "automatic session ended", "missing session end")
            check(accepted.count(port) - before == (1 if swift else 4), "unexpected number of login tunnels")
            print("Broker approval, authenticated proxy, host lookup, sign-in and session end passed", flush=True)

            def refused(target, reason, *extra):
                result = subprocess.run([probe, target, *common, *extra], text=True, capture_output=True, timeout=15)
                check(result.returncode == 1 and reason in result.stderr, result.stderr or "probe unexpectedly succeeded")

            refused("not registered", "no matching host")
            refused(device, "Host key changed", "--pin", "0" * 64)
            refused(device, "proxy refused CONNECT", "--proxy", tunnel.replace("lab:example@", ""))
            size = (Path(fixtures) / "frame.h264").stat().st_size
            if swift:
                before = accepted.count(port)
                result = subprocess.run([swift, "broker", url, device, tunnel, pin, root / "client.key"],
                                        text=True, capture_output=True, timeout=20)
                if result.returncode == 77:
                    sys.exit(77)
                check(result.returncode == 0 and "H.264 decoded in" in result.stdout, result.stderr or result.stdout)
                check("Swift shared directory and stream passed" in result.stdout, "no presence event")
                check(accepted.count(port) - before == 1, "unexpected account connection replacement")
                print(result.stdout.strip(), flush=True)
            else:
                video = subprocess.check_output([probe, device, *common, "--video", "--pin", pin,
                                                 "--connection-mode", "direct"], text=True, timeout=20)
                check(f"codec 1 keyframe {size} bytes at 100000 us" in video and pin in video, "missing video")
            check(host.stdout.readline().strip() == "direct_only session ended", "missing direct session end")
            if endings:
                for mode in ("stop-end", "stop-resume", "bad-offer", "stop-unread", "stop-login"):
                    subprocess.run([endings, url, pin, root / "client.key", mode, device], check=True, timeout=15)
                    check(host.stdout.readline().strip() == mode + " passed", "missing session end")
            if relay:
                before = accepted.count(relay_port)
                video = subprocess.check_output([probe, device, *common, *via, "--video", "--pin", pin,
                                                 "--connection-mode", "relay"], text=True, timeout=20)
                check(f"codec 1 keyframe {size} bytes at 100000 us" in video and pin in video, "missing relay video")
                check(host.stdout.readline().strip() == "relay_only session ended", "missing relay session end")
                if relay != "udp":
                    check(accepted.count(relay_port) > before, "no TURN tunnel during relay-only session")
                print(f"Broker-issued credentials, {relay} relay pair and H.264 passed", flush=True)
            else:
                refused(device, "relay-only ICE needs a TURN server", "--connection-mode", "relay")
                check(host.stdout.readline().strip() == "relay_only setup cancelled", "leaked broker session")
                print("Missing relay rejection and setup cancellation passed", flush=True)
            check(host.wait(timeout=5) == 0, "broker peer failed")
            refused(device, "offline")
            print("Saved identity, pinned direct video and offline host rejection passed", flush=True)
        if shared:
            before = accepted.count(port)
            with process([shared, url, root, tunnel]) as test_client:
                test_client.stdin.write(second_token + "\n")
                test_client.stdin.flush()
                check(test_client.stdout.readline().strip() == "restart broker", "missing restart request")
                server.terminate()
                server.wait(timeout=5)
                server = start_broker()
                output, _ = test_client.communicate(input="restarted\n", timeout=25)
                check(test_client.returncode == 0 and "broker restart and sign-out passed" in output, output)
                check(accepted.count(port) - before >= 3, "missing proxy migration or reconnect tunnel")
                print(output.strip(), flush=True)
        if swift:
            before = accepted.count(port)
            result = subprocess.check_output([swift, "signout", url, device, tunnel, pin, root / "client.key"],
                                             text=True, timeout=15)
            check("Swift account removal confirmed" in result, "sign-out not confirmed")
            check(accepted.count(port) - before >= 2, "model did not use resolved proxy")
            print(result.strip(), flush=True)
        if shared or swift:
            with sqlite3.connect(db) as con:
                count = con.execute("SELECT COUNT(*) FROM devices WHERE role='client'").fetchone()[0]
            con.close()
            check(count == 0, "client remained enrolled")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        if sys.argv[5:6] == ["--swift"]:
            test(Path(work), *sys.argv[1:5], swift=sys.argv[6])
        elif sys.argv[5:6] == ["--shared"]:
            test(Path(work), *sys.argv[1:5], shared=sys.argv[6])
        elif sys.argv[5:6] == ["--endings"]:
            test(Path(work), *sys.argv[1:5], endings=sys.argv[6])
        else:
            test(Path(work), *sys.argv[1:])
