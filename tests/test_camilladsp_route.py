#!/usr/bin/env python3
"""Verify real managed CamillaDSP audio, graph ownership and fault cleanup."""
import argparse
import array
import json
import math
import os
import pathlib
import selectors
import signal
import subprocess
import tempfile
import time
import wave


def decode_graph(raw):
    decoder = json.JSONDecoder()
    raw = raw.decode()
    nodes = {}
    offset = 0
    while offset < len(raw):
        while offset < len(raw) and raw[offset].isspace():
            offset += 1
        if offset == len(raw):
            break
        updates, offset = decoder.raw_decode(raw, offset)
        for node in updates:
            identifier = node["id"]
            if "info" in node and node["info"] is None:
                nodes.pop(identifier, None)
                continue
            previous = nodes.get(identifier, {})
            merged = previous | node
            if isinstance(node.get("info"), dict):
                merged["info"] = previous.get("info", {}) | node["info"]
                merged["info"]["props"] = previous.get("info", {}).get("props", {}) | node["info"].get("props", {})
            nodes[identifier] = merged
    return list(nodes.values())


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--driver", required=True)
    parser.add_argument("--camilladsp", required=True)
    parser.add_argument("--output", default="tests/artifacts/camilladsp-route")
    args = parser.parse_args()
    output = pathlib.Path(args.output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    driver = str(pathlib.Path(args.driver).resolve())
    camilladsp = str(pathlib.Path(args.camilladsp).resolve())
    results = []
    runtime_parent = pathlib.Path("build").resolve()
    runtime_parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pw-", dir=runtime_parent) as directory:
        runtime = pathlib.Path(directory)
        runtime.chmod(0o700)
        env = dict(os.environ, XDG_RUNTIME_DIR=directory, LUMA_CAMILLADSP_BIN=camilladsp,
                   XDG_CONFIG_HOME=directory, XDG_CACHE_HOME=directory)
        env.pop("GH_TOKEN", None)
        env.pop("PIPEWIRE_REMOTE", None)
        processes = []
        logs = []
        server = None

        def spawn(command, **kwargs):
            log = (output / f"process-{len(processes)}.log").open("wb")
            logs.append(log)
            process = subprocess.Popen(command, env=env, stderr=log, stdout=log, **kwargs)
            processes.append(process)
            return process

        def run(command):
            return subprocess.check_output(command, env=env, stderr=subprocess.PIPE, timeout=8)

        def graph():
            return decode_graph(run(["pw-dump"]))

        def wait_until(predicate, timeout=8):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                value = predicate()
                if value:
                    return value
                time.sleep(0.05)
            raise AssertionError("Timed out waiting for PipeWire state")

        def node_name(node):
            return node.get("info", {}).get("props", {}).get("node.name", "")

        def resources(process):
            status = pathlib.Path(f"/proc/{process.pid}/status").read_text()
            rss = next(int(line.split()[1]) for line in status.splitlines() if line.startswith("VmRSS:"))
            return {"rssKiB": rss, "fds": len(list(pathlib.Path(f"/proc/{process.pid}/fd").iterdir()))}

        def create_sink(name):
            props = {"factory.name": "support.null-audio-sink", "node.name": name,
                     "media.class": "Audio/Sink", "object.linger": True,
                     "audio.channels": 2, "audio.position": ["FL", "FR"],
                     "priority.session": 2000}
            run(["pw-cli", "create-node", "adapter", json.dumps(props)])
            wait_until(lambda: any(node_name(node) == name for node in graph()))

        def wait_status(process, predicate, timeout=8):
            selector = selectors.DefaultSelector()
            selector.register(process.stdout, selectors.EVENT_READ)
            deadline = time.monotonic() + timeout
            try:
                while time.monotonic() < deadline:
                    for key, _ in selector.select(0.1):
                        line = key.fileobj.readline()
                        if not line:
                            raise AssertionError(f"Audio driver exited {process.poll()}")
                        status = json.loads(line)
                        with (output / "status.jsonl").open("a") as log:
                            log.write(json.dumps(status) + "\n")
                        if predicate(status):
                            return status
                raise AssertionError("Timed out waiting for managed DSP status")
            finally:
                selector.close()

        try:
            server = spawn(["pipewire"])
            wait_until(lambda: (runtime / "pipewire-0").is_socket())
            spawn(["wireplumber"])
            create_sink("luma-test-output")
            samples = array.array("h", [int(10000 * math.sin(2 * math.pi * 1000 * index / 48000))
                                        for index in range(48000 * 2) for _ in range(2)])
            signal_path = runtime / "signal.wav"
            with wave.open(str(signal_path), "wb") as source:
                source.setnchannels(2)
                source.setsampwidth(2)
                source.setframerate(48000)
                source.writeframes(samples.tobytes())
            for case in ["auto-bypass", "explicit-disable", "restart-cycles", "process-crash", "source-loss", "target-loss"]:
                stderr = (output / f"{case}.log").open("wb")
                logs.append(stderr)
                process = subprocess.Popen([driver, "auto" if case == "auto-bypass" else "pipewire/luma-test-output"],
                    env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=stderr, bufsize=0)
                processes.append(process)
                status = wait_status(process, lambda item: item["active"])
                assert status["routeTarget"] == "luma-test-output", status
                assert status["wsConnected"] and status["latencyMs"] > 0, status
                if case == "restart-cycles":
                    before = resources(process)
                    for cycle in range(12):
                        process.stdin.write(b"disable\n")
                        wait_status(process, lambda item: not item["active"] and not item["running"])
                        wait_until(lambda: not any(node_name(node).startswith(("luma-dsp-", "luma-camilla-")) for node in graph()))
                        process.stdin.write(b"enable\n")
                        wait_status(process, lambda item: item["active"])
                    after = resources(process)
                    assert after["fds"] <= before["fds"] + 2, (before, after)
                    assert after["rssKiB"] < before["rssKiB"] + 16 * 1024, (before, after)
                    results.append({"case": case, "cycles": 12, "before": before, "after": after})
                    process.stdin.write(b"disable\n")
                    wait_status(process, lambda item: not item["active"] and not item["running"])
                elif case in ["auto-bypass", "explicit-disable"]:
                    capture_path = runtime / f"{case}.wav"
                    with (runtime / f"recorder-{case}.log").open("wb") as recorder_log:
                        recorder = subprocess.Popen(["pw-cat", "--record", "--target", "luma-test-output",
                            "--properties", "{ stream.capture.sink = true }", "--rate", "48000", "--channels", "2",
                            "--format", "s16", str(capture_path)], env=env, stdout=recorder_log, stderr=recorder_log)
                        processes.append(recorder)
                        time.sleep(0.2)
                        player = spawn(["pw-cat", "--playback", "--target", status["captureNodeName"],
                            str(signal_path)])
                        assert player.wait(timeout=8) == 0
                        time.sleep(0.2)
                        recorder.terminate()
                        recorder.wait(timeout=3)
                    captured = array.array("h")
                    with wave.open(str(capture_path), "rb") as capture:
                        assert capture.getnchannels() == 2 and capture.getsampwidth() == 2
                        assert capture.getframerate() == 48000
                        captured.frombytes(capture.readframes(capture.getnframes()))
                    peak = max(map(abs, captured), default=0)
                    assert 2505 <= peak <= 2518, (case, peak)
                    results.append({"case": case, "inputPeak": 10000, "outputPeak": peak, "gainDb": -12})
                    process.stdin.write(b"bypass\n" if case == "auto-bypass" else b"disable\n")
                    wait_status(process, lambda item: not item["active"] and not item["running"])
                elif case == "process-crash":
                    children = pathlib.Path(f"/proc/{process.pid}/task/{process.pid}/children").read_text().split()
                    assert children, "Missing real CamillaDSP child process"
                    for child in children:
                        os.kill(int(child), signal.SIGKILL)
                    failed = wait_status(process, lambda item: not item["active"] and bool(item["lastError"]))
                    assert failed["restoredDeviceUri"] == "pipewire/luma-test-output", failed
                else:
                    name = status["routeSource"] if case == "source-loss" else "luma-test-output"
                    node = next(node for node in graph() if node_name(node) == name)
                    run(["pw-cli", "destroy", str(node["id"])])
                    failed = wait_status(process, lambda item: not item["active"] and bool(item["lastError"]))
                    assert failed["restoredDeviceUri"] == ("auto" if case == "target-loss" else "pipewire/luma-test-output"), failed
                wait_until(lambda: not any(node_name(node).startswith(("luma-dsp-", "luma-camilla-")) for node in graph()))
                children = pathlib.Path(f"/proc/{process.pid}/task/{process.pid}/children")
                wait_until(lambda: not children.read_text().strip())
                process.stdin.write(b"quit\n")
                assert process.wait(timeout=3) == 0
                if case not in ["auto-bypass", "explicit-disable", "restart-cycles"]:
                    results.append({"case": case, "cleanup": "no virtual nodes or child processes"})
                assert server.poll() is None
        finally:
            if server is not None and server.poll() is None:
                try:
                    (output / "last-graph.json").write_text(json.dumps(graph(), indent=2))
                except (subprocess.SubprocessError, ValueError):
                    pass
            for process in reversed(processes):
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=3)
            for log in logs:
                log.close()
    (output / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
