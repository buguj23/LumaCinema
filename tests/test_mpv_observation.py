#!/usr/bin/env python3
"""Verify the external engine's observation contract against a real mpv process."""

from __future__ import annotations

import json
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parent.parent


class MpvConnection:
    def __init__(self, path: Path):
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.settimeout(5)
        self.socket.connect(str(path))
        self.buffer = bytearray()
        self.request_id = 1000

    def close(self):
        self.socket.close()

    def send(self, command: list):
        self.request_id += 1
        self.socket.sendall(json.dumps({"command": command, "request_id": self.request_id}).encode() + b"\n")
        return self.request_id

    def receive(self, timeout: float) -> dict | None:
        deadline = time.monotonic() + timeout
        while b"\n" not in self.buffer:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            self.socket.settimeout(remaining)
            try:
                data = self.socket.recv(65536)
            except socket.timeout:
                return None
            if not data:
                raise RuntimeError("mpv closed the IPC connection")
            self.buffer.extend(data)
            if len(self.buffer) > 1024 * 1024:
                raise RuntimeError("IPC receive buffer exceeded the engine limit")
        line, _, remaining_data = self.buffer.partition(b"\n")
        self.buffer = bytearray(remaining_data)
        return json.loads(line)

    def until(self, predicate, timeout: float = 5) -> dict:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            message = self.receive(deadline - time.monotonic())
            if message is not None and predicate(message):
                return message
        raise AssertionError("Expected mpv event was not received")

    def command(self, command: list) -> dict:
        request_id = self.send(command)
        reply = self.until(lambda message: message.get("request_id") == request_id)
        if reply.get("error") != "success":
            raise AssertionError(f"mpv command failed: {reply}")
        return reply


class MpvObservationTest(unittest.TestCase):
    def test_real_events_pause_seek_and_reconnect(self):
        header = (ROOT / "player/src/backend/MpvIpcProtocol.hpp").read_text(encoding="utf-8")
        property_block = header.split("properties[] = {", 1)[1].split("};", 1)[0]
        properties = re.findall(r'"([^"]+)"', property_block)
        self.assertEqual(len(properties), 36)
        self.assertEqual(len(set(properties)), len(properties))
        with tempfile.TemporaryDirectory(prefix="luma_mpv_events_") as temporary:
            directory = Path(temporary)
            media = directory / "events.mkv"
            subprocess.run([
                "ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i",
                "testsrc2=size=160x90:rate=24:duration=6", "-c:v", "ffv1", "-threads", "1", str(media),
            ], check=True, timeout=30)
            ipc_path = directory / "mpv.sock"
            process = subprocess.Popen([
                "mpv", "--no-config", "--no-terminal", "--vo=null", "--ao=null",
                "--hwdec=no", "--idle=yes", "--pause=yes", f"--input-ipc-server={ipc_path}",
            ], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            connection = None
            try:
                deadline = time.monotonic() + 5
                while not ipc_path.exists():
                    if process.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError("Real mpv IPC server did not start")
                    time.sleep(0.02)
                connection = MpvConnection(ipc_path)
                connection.send(["loadfile", str(media)])
                connection.until(lambda message: message.get("event") == "file-loaded")
                for identifier, property_name in enumerate(properties, 1):
                    connection.send(["observe_property", identifier, property_name])
                initial = {}
                while len(initial) < len(properties):
                    event = connection.until(lambda message: message.get("event") == "property-change")
                    initial[event["id"]] = event
                self.assertTrue(initial[2]["data"])
                self.assertGreater(initial[3]["data"], 5)
                self.assertEqual(initial[23]["data"], "null")
                connection.send(["set_property", "pause", False])
                connection.until(lambda message: message.get("id") == 2 and message.get("data") is False)
                connection.until(lambda message: message.get("id") == 1 and message.get("data", 0) > 0.1)
                connection.send(["set_property", "pause", True])
                connection.until(lambda message: message.get("id") == 2 and message.get("data") is True)
                connection.send(["seek", 2, "absolute+exact"])
                connection.until(lambda message: message.get("id") == 1 and abs(message.get("data", 0) - 2) < 0.1)
                while connection.receive(0.2) is not None:
                    pass
                started = time.monotonic()
                position_events = 0
                while time.monotonic() - started < 0.6:
                    message = connection.receive(0.6 - (time.monotonic() - started))
                    if message and message.get("event") == "property-change" and message.get("id") == 1:
                        position_events += 1
                self.assertEqual(position_events, 0, "Paused IPC must not require periodic position polling")
                connection.close()
                connection = MpvConnection(ipc_path)
                connection.send(["observe_property", 2, "pause"])
                event = connection.until(lambda message: message.get("event") == "property-change")
                self.assertEqual(event["id"], 2)
                self.assertTrue(event["data"])
                print(json.dumps({"realMpv": True, "observedProperties": len(initial),
                                  "pausedPositionEvents": position_events, "reconnected": True}))
            finally:
                if connection:
                    connection.close()
                process.terminate()
                try:
                    _, errors = process.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    _, errors = process.communicate(timeout=5)
                if process.returncode not in (0, -15):
                    raise RuntimeError(errors.decode(errors="replace"))


if __name__ == "__main__":
    unittest.main()
