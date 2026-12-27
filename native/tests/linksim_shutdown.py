#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Deliver Finished late while leaving media and the return channel undisturbed."""
import asyncio
import json
from pathlib import Path
import socket
import sys
import tempfile


def local_description(sdp):
    """Both peers use a single bundled UDP socket on this machine."""
    lines = []
    port = None
    for line in sdp.split("\r\n"):
        if line.startswith("a=candidate:"):
            fields = line.split()
            if port is not None or fields[2].lower() != "udp" or fields[6:8] != ["typ", "host"]:
                continue
            port = int(fields[5])
            fields[4] = "127.0.0.1"
            line = " ".join(fields)
        lines.append(line)
    if not port:
        raise ValueError("no UDP host candidate in local description")
    return "\r\n".join(lines)


async def connect(port, sender):
    while sender.returncode is None:
        try:
            return await asyncio.open_connection("127.0.0.1", port)
        except ConnectionRefusedError:
            await asyncio.sleep(.05)
    raise RuntimeError("sender exited before signaling")


async def test(binary, folder):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    endpoints = []
    order = []

    async def forward(reader, writer, origin):
        while line := await reader.readline():
            message = json.loads(line)
            if "sdp" in message:
                message["sdp"] = local_description(message["sdp"])
                line = (json.dumps(message) + "\n").encode()
            if origin == "sender" and message["kind"] == "finished":
                # The receiver's three seconds of feedback now extend beyond
                # the five seconds allotted to the sender for repairs.
                await asyncio.sleep(3.25)
                order.append("finished")
            writer.write(line)
            await writer.drain()
        order.append(origin)
        writer.write_eof()
        await writer.drain()

    async def launch(command, *args):
        with (folder / command).open("wb") as stream:
            process = await asyncio.create_subprocess_exec(binary, command, *args, stdout=stream, stderr=stream)
        endpoints.append(process)
        return process

    async def exchange():
        sender = await launch("send", "--listen", f"127.0.0.1:{port}", "--scene", "video")
        source, upstream = await connect(port, sender)
        incoming = asyncio.get_running_loop().create_future()

        def accept(reader, writer):
            incoming.set_result((reader, writer))

        async with await asyncio.start_server(accept, "127.0.0.1", 0) as listener:
            address = f"127.0.0.1:{listener.sockets[0].getsockname()[1]}"
            receiver = await launch("receive", "--connect", address, "--profile", "loopback",
                                    "--out", str(folder / "report.json"))
            sink, downstream = await incoming
            try:
                await asyncio.gather(forward(source, downstream, "sender"), forward(sink, upstream, "receiver"))
            finally:
                upstream.close()
                downstream.close()
        results = await asyncio.gather(sender.wait(), receiver.wait())
        assert results == [0, 0], results
        assert order == ["finished", "receiver", "sender"], order
        report = json.loads((folder / "report.json").read_text())
        assert report["phases"][1]["frames_shown"] > 0

    try:
        await asyncio.wait_for(exchange(), 70)
    except Exception:
        for path in folder.glob("*"):
            print(path.name, path.read_text()[-1000:], file=sys.stderr)
        raise
    finally:
        for process in endpoints:
            if process.returncode is None:
                process.kill()
                await process.wait()


with tempfile.TemporaryDirectory() as work:
    asyncio.run(test(sys.argv[1], Path(work)))
