#!/usr/bin/env python3
"""Run a driver against a private D-Bus/PipeWire null-output graph."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", required=True)
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--private-session", action="store_true")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("A test driver is required")
    allowed = ("PATH", "HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "LD_LIBRARY_PATH",
        "ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS")
    environment = {key: os.environ[key] for key in allowed if key in os.environ}
    output = Path(args.output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    if not args.private_session:
        return subprocess.call(["dbus-run-session", "--", "python3", str(Path(__file__).resolve()),
            "--output", str(output), "--timeout", str(args.timeout), "--private-session", "--", *command], env=environment)
    environment["DBUS_SESSION_BUS_ADDRESS"] = os.environ["DBUS_SESSION_BUS_ADDRESS"]
    processes = []
    logs = []
    with tempfile.TemporaryDirectory(prefix="lc-pw-") as directory:
        runtime = Path(directory)
        runtime.chmod(0o700)
        environment.update(XDG_RUNTIME_DIR=directory, XDG_CONFIG_HOME=directory, XDG_CACHE_HOME=directory,
            LUMA_NATIVE_TEST_AUDIO_TARGET="luma-native-test-output")

        def spawn(command):
            log = (output / f"process-{len(processes)}.log").open("wb")
            logs.append(log)
            process = subprocess.Popen(command, env=environment, stdout=log, stderr=log)
            processes.append(process)
            return process

        def wait_until(predicate):
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                if predicate():
                    return
                if any(process.poll() is not None for process in processes):
                    raise AssertionError("Private PipeWire service exited during startup")
                time.sleep(0.025)
            raise AssertionError("Private PipeWire graph startup timed out")

        def graph():
            return json.loads(subprocess.check_output(["pw-dump"], env=environment, stderr=subprocess.PIPE, timeout=8))

        try:
            spawn(["pipewire"])
            wait_until(lambda: (runtime / "pipewire-0").is_socket())
            spawn(["wireplumber"])
            properties = {"factory.name": "support.null-audio-sink", "node.name": "luma-native-test-output",
                "media.class": "Audio/Sink", "object.linger": True, "audio.channels": 2,
                "audio.position": ["FL", "FR"], "priority.session": 2000}
            subprocess.run(["pw-cli", "create-node", "adapter", json.dumps(properties)], env=environment,
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=8, check=True)
            wait_until(lambda: any(node.get("info", {}).get("props", {}).get("node.name") == "luma-native-test-output" for node in graph()))
            result = subprocess.run(command, env=environment, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=args.timeout)
            (output / "driver.log").write_bytes(result.stdout)
            print(result.stdout.decode(errors="replace"), end="")
            (output / "last-graph.json").write_text(json.dumps(graph(), indent=2) + "\n")
            return result.returncode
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


if __name__ == "__main__":
    raise SystemExit(main())
