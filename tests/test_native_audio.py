#!/usr/bin/env python3
"""Exercise native PCM against an isolated real PipeWire graph and capture."""

import argparse
import array
import json
import os
from pathlib import Path
import selectors
import subprocess
import tempfile
import time
import wave


def safe_environment():
    allowed = ("PATH", "HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "LD_LIBRARY_PATH",
        "ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS")
    return {key: os.environ[key] for key in allowed if key in os.environ}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--driver", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--private-session", action="store_true")
    args = parser.parse_args()
    driver = str(Path(args.driver).resolve())
    output = Path(args.output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    if not args.private_session:
        return subprocess.call(["dbus-run-session", "--", "python3", str(Path(__file__).resolve()),
            "--driver", driver, "--output", str(output), "--private-session"], env=safe_environment())
    environment = safe_environment()
    environment["DBUS_SESSION_BUS_ADDRESS"] = os.environ["DBUS_SESSION_BUS_ADDRESS"]
    results = []
    with tempfile.TemporaryDirectory(prefix="lc-pw-") as directory:
        runtime = Path(directory)
        runtime.chmod(0o700)
        pw_conf = runtime / "pipewire" / "pipewire.conf.d"
        pw_conf.mkdir(parents=True, exist_ok=True)
        (pw_conf / "99-luma-test.conf").write_text(
            "context.properties = {\n"
            "    default.clock.rate = 48000\n"
            "    default.clock.allowed-rates = [ 48000 ]\n"
            "}\n"
        )
        environment.update(HOME=directory, XDG_RUNTIME_DIR=directory, XDG_CONFIG_HOME=directory, XDG_CACHE_HOME=directory)
        processes = []
        logs = []

        def spawn(command, **kwargs):
            log = (output / f"process-{len(processes)}.log").open("wb")
            logs.append(log)
            process = subprocess.Popen(command, env=environment, stderr=log, **kwargs)
            processes.append(process)
            return process

        def run(command):
            return subprocess.check_output(command, env=environment, stderr=subprocess.PIPE, timeout=8)

        def wait_until(predicate, timeout=8):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                result = predicate()
                if result:
                    return result
                time.sleep(0.025)
            raise AssertionError("Timed out waiting for native PipeWire state")

        def graph():
            return json.loads(run(["pw-dump"]))

        def find_node(name):
            return next((node for node in graph() if node.get("info", {}).get("props", {}).get("node.name") == name), None)

        def create_sink():
            properties = {"factory.name": "support.null-audio-sink", "node.name": "luma-native-test-output",
                "media.class": "Audio/Sink", "object.linger": True, "audio.rate": 48000, "audio.channels": 2,
                "audio.position": ["FL", "FR"], "priority.session": 2000}
            run(["pw-cli", "create-node", "adapter", json.dumps(properties)])
            wait_until(lambda: find_node("luma-native-test-output"))

        def command(process, value):
            process.stdin.write((value + "\n").encode())
            process.stdin.flush()

        def status(process, predicate=lambda item: "command" in item, timeout=8):
            selector = selectors.DefaultSelector()
            selector.register(process.stdout, selectors.EVENT_READ)
            deadline = time.monotonic() + timeout
            try:
                while time.monotonic() < deadline:
                    for key, _ in selector.select(0.05):
                        line = key.fileobj.readline()
                        if not line:
                            raise AssertionError(f"Native PCM driver exited: {process.poll()}")
                        value = json.loads(line)
                        with (output / "status.jsonl").open("a") as log:
                            log.write(json.dumps(value) + "\n")
                        if predicate(value):
                            return value
                raise AssertionError("Timed out waiting for native PCM driver")
            finally:
                selector.close()

        def snapshot(process):
            command(process, "status")
            return status(process, lambda item: item.get("command") == "status")

        def capture(process, name, gain, muted):
            command(process, f"gain {gain}")
            status(process)
            command(process, f"mute {int(muted)}")
            status(process)
            path = output / f"{name}.wav"
            recorder = spawn(["pw-cat", "--record", "--target", "luma-native-test-output",
                "--properties", "{ stream.capture.sink = true }", "--rate", "48000",
                "--channels", "2", "--format", "s16", str(path)], stdout=subprocess.DEVNULL)
            time.sleep(0.65)
            recorder.terminate()
            recorder.wait(timeout=3)
            samples = array.array("h")
            with wave.open(str(path), "rb") as captured:
                assert captured.getnchannels() == 2 and captured.getsampwidth() == 2, name
                assert captured.getframerate() == 48000, name
                samples.frombytes(captured.readframes(captured.getnframes()))
            assert len(samples) > 12000, (name, len(samples))
            peak = max(map(abs, samples), default=0)
            expected = 0 if muted else round(10000 * gain / 100)
            assert abs(peak - expected) <= 3, (name, peak, expected)
            results.append({"case": name, "sampleCount": len(samples), "inputPeak": 10000, "outputPeak": peak})

        try:
            server = spawn(["pipewire"], stdout=subprocess.DEVNULL)
            wait_until(lambda: (runtime / "pipewire-0").is_socket())
            spawn(["wireplumber"], stdout=subprocess.DEVNULL)
            create_sink()
            process = spawn([driver, "luma-native-test-output"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
            connected = status(process, lambda item: item.get("state") == "paused" or item.get("failed"))
            assert not connected["failed"] and not connected["clockValid"], connected
            command(process, "tone")
            status(process)
            time.sleep(0.1)
            initial = snapshot(process)
            assert initial["writtenFrames"] == 96000 and initial["consumedFrames"] == 0, initial
            command(process, "resume")
            status(process)
            ready = status(process, lambda item: item.get("ready") or item.get("failed"))
            assert ready["ready"], ready
            assert ready["targetObserved"], ready
            wait_until(lambda: snapshot(process)["clockValid"])
            capture(process, "unity", 100, False)
            capture(process, "half-gain", 50, False)
            capture(process, "muted", 100, True)
            command(process, "pause")
            paused = status(process)
            time.sleep(0.12)
            settled = snapshot(process)
            time.sleep(0.3)
            still = snapshot(process)
            assert still["processCallbacks"] == settled["processCallbacks"], (settled, still)
            assert still["consumedFrames"] == settled["consumedFrames"], (settled, still)
            assert abs(still["clockPosition"] - settled["clockPosition"]) < 0.001, (settled, still)
            command(process, "resume")
            resumed = status(process)
            assert resumed["clockPosition"] - still["clockPosition"] < 0.08, (still, resumed)
            time.sleep(0.25)
            advanced = snapshot(process)
            delta = advanced["clockPosition"] - still["clockPosition"]
            assert 0.14 < delta < 0.38, (still, advanced)
            results.append({"case": "pause-resume-clock", "pauseCallbacks": still["processCallbacks"] - settled["processCallbacks"],
                "clockAdvanceSeconds": delta, "estimatedDelayMs": advanced["estimatedDelayMs"]})
            command(process, "end")
            ended = status(process)
            drained = wait_until(lambda: (value if value["queuedFrames"] == 0 else None) if (value := snapshot(process)) else None)
            time.sleep(0.15)
            drained = snapshot(process)
            expected_end = 10 + drained["writtenFrames"] / 48000
            assert abs(drained["clockPosition"] - expected_end) < 0.05, (drained, expected_end)
            command(process, "discontinuity")
            invalid = status(process, lambda item: item.get("failed"))
            assert "discontinuity" in invalid["lastError"], invalid
            command(process, "close")
            baseline = status(process, lambda item: item.get("closed"))
            for cycle in range(12):
                command(process, "open")
                status(process, lambda item: item.get("state") == "paused")
                command(process, "tone")
                status(process)
                command(process, "resume")
                status(process)
                time.sleep(0.08)
                command(process, "close")
                after = status(process, lambda item: item.get("closed"))
                assert after["fds"] <= baseline["fds"], (cycle, baseline, after)
            results.append({"case": "create-destroy", "cycles": 12, "beforeFds": baseline["fds"], "afterFds": after["fds"]})
            command(process, "open")
            status(process, lambda item: item.get("state") == "paused")
            command(process, "tone")
            status(process)
            command(process, "resume")
            status(process)
            status(process, lambda item: item.get("ready"))
            time.sleep(0.15)
            node = find_node("luma-native-test-output")
            run(["pw-cli", "destroy", str(node["id"])])
            lost = status(process, lambda item: item.get("failed"))
            results.append({"case": "target-loss", "error": lost["lastError"]})
            command(process, "close")
            status(process, lambda item: item.get("closed"))
            create_sink()
            command(process, "open")
            status(process, lambda item: item.get("state") == "paused")
            server.terminate()
            server.wait(timeout=3)
            lost = status(process, lambda item: item.get("failed"))
            results.append({"case": "server-loss", "error": lost["lastError"]})
            command(process, "quit")
            assert process.wait(timeout=3) == 0
        finally:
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
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
