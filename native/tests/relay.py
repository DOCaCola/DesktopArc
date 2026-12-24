#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Isolated TURN server and loopback-only CONNECT fixture for session-test."""
import asyncio as aio
import base64
import functools
from pathlib import Path
import subprocess
import sys
import tempfile

IP = "127.0.0.1"
AUTH = b"Proxy-Authorization: Basic " + base64.b64encode(b"lab:example")


async def forward(source, destination, enabled):
    while chunk := await source.read(16384):
        await enabled.wait()
        destination.write(chunk)
        await destination.drain()


async def proxy(streams, enabled, reader, writer):
    try:
        lines = (await reader.readuntil(b"\r\n\r\n")).split(b"\r\n")
        if AUTH not in lines:
            writer.write(b"HTTP/1.1 407 Proxy Authentication Required\r\n\r\n")
            await writer.drain()
            return
        routes = {f"CONNECT {IP}:{p} HTTP/1.1".encode(): p for p in (39478, 39479)}
        server, relay = await aio.open_connection(IP, routes[lines[0]])
        streams.add(writer)
        try:
            writer.write(b"HTTP/1.1 200 Connection Established\r\n\r\n")
            tasks = [aio.create_task(forward(reader, relay, enabled)), aio.create_task(forward(server, writer, enabled))]
            _, pending = await aio.wait(tasks, return_when=aio.FIRST_COMPLETED)
            for task in pending:
                task.cancel()
            await aio.gather(*tasks, return_exceptions=True)
        finally:
            streams.remove(writer)
            relay.close()
    finally:
        writer.close()


class Probe(aio.DatagramProtocol):
    def __init__(self):
        self.sources = []

    def datagram_received(self, data, addr):
        self.sources.append(addr[1])


async def test(binary, folder, modes):
    transport, probe = await aio.get_running_loop().create_datagram_endpoint(Probe, local_addr=(IP, 39500))
    streams = set()
    enabled = aio.Event()
    async with await aio.start_server(functools.partial(proxy, streams, enabled), IP, 39480):
        for mode in modes:
            probe.sources.clear()
            enabled.set()
            print("Testing", mode, flush=True)
            peer = await aio.create_subprocess_exec(binary, mode, cwd=folder, stdout=aio.subprocess.PIPE)
            try:
                async with aio.timeout(75):
                    async for line in peer.stdout:
                        print(line.decode().strip(), flush=True)
                        if line.strip() == b"pause proxy":
                            if len(streams) != 2:
                                raise RuntimeError("expected two open proxy tunnels")
                            enabled.clear()
                        if line.strip() == b"disconnect proxy":
                            if len(streams) != 2:
                                raise RuntimeError("expected one CONNECT tunnel per allocation")
                            for writer in streams:
                                writer.close()
                    if mode == "remote-tls":
                        print("host candidate probe", probe.sources, flush=True)
                        if not probe.sources or any(not 45400 <= port <= 45499 for port in probe.sources):
                            raise RuntimeError("expected only relayed checks to the host candidate")
                    if await peer.wait():
                        raise RuntimeError(mode)
            finally:
                enabled.set()
                if peer.returncode is None:
                    peer.kill()
                    await peer.wait()
    transport.close()


def main():
    binary = Path(sys.argv[1]).resolve()
    modes = sys.argv[2:] or ["udp", "tcp", "tls", "proxy-tcp", "proxy-tls", "untrusted-tls",
                            "proxy-bad-tls", "proxy-cut-tls", "bad-turn-tls", "remote-tls"]
    with tempfile.TemporaryDirectory() as folder:
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-keyout", "key.pem", "-out", "cert.pem", "-subj", "/CN=localhost",
                        "-addext", "subjectAltName=IP:127.0.0.1"], cwd=folder, check=True,
                       stderr=subprocess.DEVNULL)
        args = ["turnserver", "-n", "--listening-ip="+IP, "--relay-ip="+IP, "--listening-port=39478",
                "--tls-listening-port=39479", "--min-port=45400", "--max-port=45499",
                "--no-cli", "--allow-loopback-peers", "--no-tcp-relay", "--realm=local.test", "--lt-cred-mech",
                "--user=user:testpw", "--cert="+folder+"/cert.pem", "--pkey="+folder+"/key.pem",
                "--pidfile="+folder+"/test.pid", "--log-file=stdout", "--no-multicast-peers",
                "--relay-threads=1", "--userdb="+folder+"/test.db"]
        with tempfile.TemporaryFile() as logs, subprocess.Popen(args, cwd=folder, stdout=logs,
                                                               stderr=subprocess.STDOUT) as server:
            try:
                try:
                    server.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    aio.run(test(binary, folder, modes))
                else:
                    logs.seek(0)
                    raise RuntimeError(logs.read().decode()[-1800:])
            finally:
                server.terminate()
                server.wait(timeout=5)


if __name__ == "__main__":
    main()
