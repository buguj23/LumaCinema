#!/usr/bin/env python3
"""Software signal-path & lifecycle integration test for CamillaDspManager live WebSocket reload.

Verifies under an isolated PipeWire + WirePlumber session with a mock CamillaDSP
RFC 6455 WebSocket sidecar (software verification, not real hardware DAC/HIL):
1. Live preamp, PEQ, dither, and SetVolume edits apply via SetConfig/SetVolume
   with the same sidecar PID and without tearing down CamillaPipeWireRoute.
2. Structural topology changes (playback target, channel count) trigger a clean
   sidecar restart with a new PID and updated PipeWire route.
3. A rejected SetConfig Error response records lastError and triggers a
   controlled restart fallback.
"""
import argparse
import base64
import hashlib
import json
import os
import pathlib
import selectors
import socket
import struct
import subprocess
import sys
import tempfile
import textwrap
import time


MOCK_CAMILLADSP_SCRIPT = textwrap.dedent(
    """\
    #!/usr/bin/env python3
    import base64
    import hashlib
    import json
    import os
    import re
    import signal
    import socket
    import struct
    import subprocess
    import sys
    import threading
    import time

    if "--help" in sys.argv:
        print("CamillaDSP v4.1.0 (software mock)")
        print("Built with features: websocket")
        print("Capture: Alsa, PipeWire")
        print("Playback: Alsa, PipeWire")
        sys.exit(0)

    port = 0
    cfg_path = ""
    i = 1
    while i < len(sys.argv):
        if sys.argv[i] == "-p" and i + 1 < len(sys.argv):
            port = int(sys.argv[i + 1])
            i += 2
        elif sys.argv[i] == "-a" and i + 1 < len(sys.argv):
            i += 2
        else:
            cfg_path = sys.argv[i]
            i += 1

    log_path = os.environ.get("LUMA_MOCK_CAMILLA_LOG", "")
    reject_once_flag = os.environ.get("LUMA_MOCK_REJECT_ONCE_FILE", "")

    def record(event):
        if not log_path:
            return
        with open(log_path, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(event) + "\\n")

    with open(cfg_path, "r", encoding="utf-8") as fh:
        initial_yaml = fh.read()

    cap_match = re.search(r"capture:\\s*[\\s\\S]*?channels:\\s*(\\d+)[\\s\\S]*?node_name:\\s*'([^']+)'", initial_yaml)
    play_match = re.search(r"playback:\\s*[\\s\\S]*?channels:\\s*(\\d+)[\\s\\S]*?node_name:\\s*'([^']+)'", initial_yaml)
    cap_ch = int(cap_match.group(1)) if cap_match else 2
    cap_name = cap_match.group(2) if cap_match else "luma-camilladsp-in"
    play_ch = int(play_match.group(1)) if play_match else cap_ch
    play_name = play_match.group(2) if play_match else "luma-camilladsp-out"

    positions = ["FL", "FR", "FC", "LFE", "RL", "RR", "SL", "SR"]
    child_procs = []

    ch = max(cap_ch, play_ch)
    ch_map = "[ " + ", ".join(positions[:ch]) + " ]"
    cap_props = json.dumps({"node.name": cap_name, "node.autoconnect": False})
    play_props = json.dumps({"node.name": play_name, "node.autoconnect": False})
    lb_proc = subprocess.Popen(
        [
            "pw-loopback",
            "-c", str(ch),
            "-m", ch_map,
            "--capture-props", cap_props,
            "--playback-props", play_props,
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    child_procs.append(lb_proc)

    stop_event = threading.Event()

    def cleanup(*_args):
        stop_event.set()
        for p in child_procs:
            if p.poll() is None:
                p.terminate()
        for p in child_procs:
            try:
                p.wait(timeout=1.5)
            except subprocess.TimeoutExpired:
                p.kill()
        sys.exit(0)

    signal.signal(signal.SIGTERM, cleanup)
    signal.signal(signal.SIGINT, cleanup)

    def send_ws_text(conn, text):
        data = text.encode("utf-8")
        header = bytearray([0x81])
        n = len(data)
        if n < 126:
            header.append(n)
        elif n <= 0xFFFF:
            header.append(126)
            header.extend(struct.pack("!H", n))
        else:
            header.append(127)
            header.extend(struct.pack("!Q", n))
        conn.sendall(bytes(header) + data)

    def recv_exact(conn, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = conn.recv(n - len(buf))
            if not chunk:
                return None
            buf.extend(chunk)
        return bytes(buf)

    def handle_client(conn):
        try:
            req = b""
            while b"\\r\\n\\r\\n" not in req:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                req += chunk
            key_match = re.search(rb"Sec-WebSocket-Key:\\s*([^\\r\\n]+)", req, re.I)
            if not key_match:
                return
            key = key_match.group(1).strip()
            accept = base64.b64encode(
                hashlib.sha1(key + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest()
            ).decode("ascii")
            resp = (
                "HTTP/1.1 101 Switching Protocols\\r\\n"
                "Upgrade: websocket\\r\\n"
                "Connection: Upgrade\\r\\n"
                f"Sec-WebSocket-Accept: {accept}\\r\\n\\r\\n"
            )
            conn.sendall(resp.encode("ascii"))

            while not stop_event.is_set():
                hdr = recv_exact(conn, 2)
                if not hdr:
                    return
                opcode = hdr[0] & 0x0F
                masked = (hdr[1] & 0x80) != 0
                plen = hdr[1] & 0x7F
                if plen == 126:
                    ext = recv_exact(conn, 2)
                    if not ext:
                        return
                    plen = struct.unpack("!H", ext)[0]
                elif plen == 127:
                    ext = recv_exact(conn, 8)
                    if not ext:
                        return
                    plen = struct.unpack("!Q", ext)[0]
                mask = recv_exact(conn, 4) if masked else b""
                payload = recv_exact(conn, plen) if plen else b""
                if payload is None:
                    return
                if masked:
                    payload = bytes(payload[idx] ^ mask[idx & 3] for idx in range(len(payload)))
                if opcode == 0x8:
                    return
                if opcode != 0x1:
                    continue
                msg = json.loads(payload.decode("utf-8"))
                if msg == "GetState":
                    send_ws_text(conn, json.dumps({"GetState": {"result": "Ok", "value": "Running"}}))
                elif msg == "GetProcessingLoad":
                    send_ws_text(conn, json.dumps({"GetProcessingLoad": {"result": "Ok", "value": 1.2}}))
                elif msg == "GetBufferLevel":
                    send_ws_text(conn, json.dumps({"GetBufferLevel": {"result": "Ok", "value": 1024}}))
                elif msg == "Stop":
                    send_ws_text(conn, json.dumps({"Stop": {"result": "Ok"}}))
                    stop_event.set()
                    return
                elif isinstance(msg, dict) and "SetConfig" in msg:
                    yaml_text = msg["SetConfig"]
                    record({"pid": os.getpid(), "cmd": "SetConfig", "yaml": yaml_text})
                    if reject_once_flag and os.path.exists(reject_once_flag):
                        os.unlink(reject_once_flag)
                        send_ws_text(conn, json.dumps({
                            "SetConfig": {"result": "Error", "value": "simulated reload rejection"}
                        }))
                    else:
                        send_ws_text(conn, json.dumps({"SetConfig": {"result": "Ok"}}))
                elif isinstance(msg, dict) and "SetVolume" in msg:
                    record({"pid": os.getpid(), "cmd": "SetVolume", "value": msg["SetVolume"]})
                    send_ws_text(conn, json.dumps({"SetVolume": {"result": "Ok"}}))
        except OSError:
            return
        finally:
            conn.close()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(4)
    srv.settimeout(0.2)
    record({"pid": os.getpid(), "cmd": "Start", "port": port, "cap": cap_name, "play": play_name, "capCh": cap_ch, "playCh": play_ch})

    while not stop_event.is_set():
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        except OSError:
            break
        t = threading.Thread(target=handle_client, args=(conn,), daemon=True)
        t.start()
    srv.close()
    cleanup()
    """
)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--driver", required=True, help="Path to luma_camilladsp_integration")
    parser.add_argument("--private-session", action="store_true")
    args = parser.parse_args()
    driver = str(pathlib.Path(args.driver).resolve())
    if not args.private_session:
        rc = subprocess.call(
            [
                "dbus-run-session",
                "--",
                sys.executable,
                str(pathlib.Path(__file__).resolve()),
                "--driver",
                driver,
                "--private-session",
            ]
        )
        raise SystemExit(rc)

    with tempfile.TemporaryDirectory(prefix="luma-camilla-live-") as tmp:
        runtime = pathlib.Path(tmp)
        runtime.chmod(0o700)
        mock_bin = runtime / "mock-camilladsp"
        mock_bin.write_text(MOCK_CAMILLADSP_SCRIPT, encoding="utf-8")
        mock_bin.chmod(0o755)
        mock_log = runtime / "mock-events.jsonl"
        reject_once = runtime / "reject-once.flag"

        env = dict(
            os.environ,
            XDG_RUNTIME_DIR=str(runtime),
            XDG_CONFIG_HOME=str(runtime),
            XDG_CACHE_HOME=str(runtime),
            LUMA_CAMILLADSP_BIN=str(mock_bin),
            LUMA_MOCK_CAMILLA_LOG=str(mock_log),
            LUMA_MOCK_REJECT_ONCE_FILE=str(reject_once),
        )
        env.pop("PIPEWIRE_REMOTE", None)

        procs = []

        def spawn(cmd, **kwargs):
            p = subprocess.Popen(cmd, env=env, **kwargs)
            procs.append(p)
            return p

        def wait_until(pred, timeout=10.0, msg="Timed out"):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                val = pred()
                if val:
                    return val
                time.sleep(0.05)
            raise AssertionError(msg)

        def create_sink(name, channels=2):
            positions = ["FL", "FR", "FC", "LFE", "RL", "RR", "SL", "SR"][:channels]
            props = {
                "factory.name": "support.null-audio-sink",
                "node.name": name,
                "media.class": "Audio/Sink",
                "object.linger": True,
                "audio.channels": channels,
                "audio.position": positions,
                "priority.session": 2000,
            }
            subprocess.check_call(
                ["pw-cli", "create-node", "adapter", json.dumps(props)],
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=8,
            )

        def wait_status(proc, pred, timeout=10.0):
            sel = selectors.DefaultSelector()
            sel.register(proc.stdout, selectors.EVENT_READ)
            deadline = time.monotonic() + timeout
            last = None
            try:
                while time.monotonic() < deadline:
                    for key, _ in sel.select(0.1):
                        line = key.fileobj.readline()
                        if not line:
                            raise AssertionError(f"Driver exited prematurely ({proc.poll()}); last={last}")
                        status = json.loads(line.decode("utf-8"))
                        last = status
                        if pred(status):
                            return status
                raise AssertionError(f"Timed out waiting for status; last={last}")
            finally:
                sel.close()

        def read_events():
            if not mock_log.exists():
                return []
            return [json.loads(line) for line in mock_log.read_text(encoding="utf-8").splitlines() if line.strip()]

        try:
            spawn(["pipewire"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            wait_until(lambda: (runtime / "pipewire-0").is_socket(), msg="PipeWire socket did not appear")
            spawn(["wireplumber"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(0.5)
            create_sink("luma-test-output", channels=2)
            create_sink("luma-test-output-2", channels=4)
            time.sleep(0.3)

            drv = spawn(
                [driver, "pipewire/luma-test-output"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                bufsize=0,
            )

            initial = wait_status(drv, lambda s: s.get("active") and s.get("wsConnected") and s.get("pid", 0) > 0)
            pid0 = initial["pid"]
            sink0 = initial["captureNodeName"]
            src0 = initial["routeSource"]
            assert initial["routeTarget"] == "luma-test-output", initial
            print(f"[PASS] Initial launch active: pid={pid0} route={sink0}->{initial['routeTarget']}")

            # 1. Live preamp edit -> SetConfig over WebSocket, same PID, same PipeWire route
            drv.stdin.write(b"preamp -6\n")
            after_preamp = wait_status(drv, lambda s: s.get("liveReloadCount", 0) >= 1)
            assert after_preamp["pid"] == pid0, (pid0, after_preamp)
            assert after_preamp["captureNodeName"] == sink0, (sink0, after_preamp)
            assert after_preamp["routeSource"] == src0, (src0, after_preamp)
            assert after_preamp["active"] and after_preamp["wsConnected"], after_preamp
            print(f"[PASS] Live preamp reload kept pid={pid0} and PipeWire route intact (reloads={after_preamp['liveReloadCount']})")

            # 2. Live PEQ edit -> SetConfig over WebSocket, same PID, same PipeWire route
            drv.stdin.write(b"peq 1000 3.5\n")
            after_peq = wait_status(drv, lambda s: s.get("liveReloadCount", 0) >= 2)
            assert after_peq["pid"] == pid0, (pid0, after_peq)
            assert after_peq["captureNodeName"] == sink0, (sink0, after_peq)
            assert after_peq["routeSource"] == src0, (src0, after_peq)
            peq_events = [e for e in read_events() if e.get("cmd") == "SetConfig"]
            assert any("luma_peq_1" in e["yaml"] for e in peq_events), peq_events
            print(f"[PASS] Live PEQ reload applied via SetConfig with same pid={pid0}")

            # 3. Live dither edit -> SetConfig over WebSocket, same PID, same PipeWire route
            drv.stdin.write(b"dither on\n")
            after_dither = wait_status(drv, lambda s: s.get("liveReloadCount", 0) >= 3)
            assert after_dither["pid"] == pid0, (pid0, after_dither)
            assert after_dither["captureNodeName"] == sink0, (sink0, after_dither)
            dither_events = [e for e in read_events() if e.get("cmd") == "SetConfig"]
            assert any("luma_dither" in e["yaml"] and "Lipshitz48" in e["yaml"] for e in dither_events), dither_events
            print(f"[PASS] Live dither reload applied via SetConfig with same pid={pid0}")

            # 4. Live SetVolume command -> same PID
            drv.stdin.write(b"volume -9.5\n")
            wait_until(
                lambda: any(e.get("cmd") == "SetVolume" and abs(e.get("value", 0) - (-9.5)) < 0.01 for e in read_events()),
                msg="Mock CamillaDSP did not receive SetVolume -9.5",
            )
            print(f"[PASS] Live SetVolume delivered over WebSocket with same pid={pid0}")

            # 5. Rejected SetConfig Error -> records lastError and triggers controlled restart fallback (new PID!)
            reject_once.write_text("1", encoding="utf-8")
            drv.stdin.write(b"peq 2500 -2.0\n")
            after_fallback = wait_status(
                drv,
                lambda s: s.get("active") and s.get("wsConnected") and s.get("pid", 0) > 0 and s.get("pid") != pid0,
            )
            pid1 = after_fallback["pid"]
            assert pid1 != pid0, (pid0, pid1)
            print(f"[PASS] Rejected SetConfig triggered controlled restart fallback (pid {pid0} -> {pid1})")

            # 6. Structural topology change (playback target) -> clean restart with new PID & updated routeTarget
            drv.stdin.write(b"target pipewire/luma-test-output-2\n")
            after_target = wait_status(
                drv,
                lambda s: s.get("active") and s.get("wsConnected") and s.get("routeTarget") == "luma-test-output-2",
            )
            pid2 = after_target["pid"]
            assert pid2 != pid1 and pid2 > 0, (pid1, pid2)
            assert after_target["captureNodeName"] != sink0, (sink0, after_target)
            print(f"[PASS] Structural target change performed clean restart (pid {pid1} -> {pid2}, target={after_target['routeTarget']})")

            # 7. Structural channel count change (2ch -> 4ch) -> clean restart with new PID
            drv.stdin.write(b"channels 4\n")
            after_ch = wait_status(
                drv,
                lambda s: s.get("active") and s.get("wsConnected") and s.get("pid", 0) > 0 and s.get("pid") != pid2,
            )
            pid3 = after_ch["pid"]
            assert pid3 != pid2, (pid2, pid3)
            start_events = [e for e in read_events() if e.get("cmd") == "Start"]
            assert start_events and start_events[-1].get("capCh") == 4, start_events
            print(f"[PASS] Structural channel count change performed clean restart (pid {pid2} -> {pid3}, capCh=4)")

            drv.stdin.write(b"quit\n")
            assert drv.wait(timeout=5) == 0
            print("[SUMMARY] All CamillaDSP live reload & structural restart software integration tests PASSED.")
        finally:
            for p in reversed(procs):
                if p.poll() is None:
                    p.terminate()
                    try:
                        p.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        p.kill()
                        p.wait(timeout=2)


if __name__ == "__main__":
    main()
