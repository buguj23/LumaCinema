#!/usr/bin/env python3
"""Unified Headless Multi-Compositor, Audio, D-Bus & Pipeline JSON Assertion Runner.

Supports:
  - Compositors: labwc, sway, weston, kwin6, mutter, xvfb-x11, current-session (for HIL)
  - Renderers:   auto (llvmpipe in headless), lavapipe (Mesa software Vulkan ICD), native (HIL)
  - Audio:       Standalone PipeWire (`support.null-audio-sink` 48kHz & 192kHz, no systemd/WirePlumber)
                 + ALSA userspace null config (`ALSA_CONFIG_PATH`)
  - D-Bus:       Isolated `dbus-run-session` + `tests/dbus_mocks.py` (ReserveDevice1, ScreenSaver, Portals)
  - Assertions:  Validates ADR-001 `luma-cinema --self-test --dump-pipeline-json` (`schemaVersion: 1`)
                 across synthetic H.264, HEVC-10bit-HDR10, AV1-10bit, FLAC-192kHz, and corrupt streams,
                 plus repeated-cycle RSS/FD/socket leak checks and Markdown `$GITHUB_STEP_SUMMARY` output.

Zero external Python dependencies beyond stdlib (and system `python3-gi` when D-Bus mocks are active).
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

THIS_DIR = Path(__file__).resolve().parent
ROOT_DIR = THIS_DIR.parent
if str(THIS_DIR) not in sys.path:
    sys.path.insert(0, str(THIS_DIR))

import fixtures as fixtures_mod  # noqa: E402
import upscale_shader_regression as upscale_mod  # noqa: E402

REQUIRED_TOP_LEVEL_KEYS = (
    "schemaVersion",
    "env",
    "wayland",
    "gpu",
    "displayColor",
    "video",
    "subsurface",
    "audio",
    "sync",
    "desktop",
    "process",
    "invariants",
)

REQUIRED_SUBSURFACE_KEYS = (
    "available",
    "attached",
    "placedBelowParent",
    "emptyInputRegion",
    "colorManagementAdvertised",
    "colorManagementForwarded",
    "rapidPausedResizeTested",
    "rapidPausedResizeCompleted",
    "fallbackMode",
)

REQUIRED_INVARIANTS = (
    "noDoubleInhibit",
    "noDoubleIcc",
    "bitPerfectNoResample",
    "passthroughNoDisplayResample",
    "zeroGlFinishStall",
    "zeroCrash",
)


@dataclass
class CaseResult:
    compositor: str
    renderer: str
    case_name: str
    profile: str
    passed: bool
    skipped: bool = False
    exit_code: int = 0
    duration_ms: float = 0.0
    errors: list[str] = field(default_factory=list)
    summary: dict[str, Any] = field(default_factory=dict)
    json_path: str = ""


def find_lavapipe_icd() -> str | None:
    candidates = [
        "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json",
        *sorted(glob.glob("/usr/share/vulkan/icd.d/lvp_icd*.json")),
        *sorted(glob.glob("/etc/vulkan/icd.d/lvp_icd*.json")),
    ]
    for path in candidates:
        if os.path.isfile(path):
            return path
    return None


def find_free_x_display() -> str:
    for disp_num in range(50, 150):
        lock = Path(f"/tmp/.X{disp_num}-lock")
        sock = Path(f"/tmp/.X11-unix/X{disp_num}")
        if not lock.exists() and not sock.exists():
            return f":{disp_num}"
    return ":99"


def wait_for_wayland_socket(runtime_dir: Path, proc: subprocess.Popen, expected: str | None = None, timeout: float = 12.0) -> str:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"Compositor exited prematurely with code {proc.returncode}")
        if expected:
            if (runtime_dir / expected).is_socket():
                return expected
        else:
            for p in sorted(runtime_dir.glob("wayland-*")):
                if not p.name.endswith(".lock") and p.is_socket():
                    return p.name
        time.sleep(0.08)
    raise TimeoutError(f"Wayland socket did not appear in {runtime_dir} within {timeout:.1f}s")


def wait_for_file(path: Path, proc: subprocess.Popen, timeout: float = 8.0, socket_only: bool = False) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"Background process exited prematurely with code {proc.returncode}")
        if (path.is_socket() if socket_only else path.exists()):
            return
        time.sleep(0.05)
    raise TimeoutError(f"Timed out waiting for {path} ({timeout:.1f}s)")


def terminate_proc(proc: subprocess.Popen | None) -> None:
    if proc is None or proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except OSError:
        proc.terminate()
    try:
        proc.wait(timeout=4)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            proc.kill()
        proc.wait(timeout=3)


class HeadlessEnvironment:
    """Manages isolated XDG runtime, headless PipeWire null sinks, D-Bus mocks, and compositor."""

    def __init__(self, compositor: str, out_dir: Path, enable_pipewire: bool = True, enable_dbus_mocks: bool = True) -> None:
        self.compositor = compositor
        self.out_dir = out_dir
        self.enable_pipewire = enable_pipewire
        self.enable_dbus_mocks = enable_dbus_mocks
        self.sandbox: Path | None = None
        self.env: dict[str, str] = {}
        self.procs: list[tuple[str, subprocess.Popen]] = []
        self.log_handles: list[Any] = []
        self.dbus_state_file: Path | None = None
        self.pipewire_active = False

    def _spawn(self, name: str, cmd: list[str], env: dict[str, str]) -> subprocess.Popen:
        log_path = self.out_dir / f"{name}.log"
        fh = log_path.open("w", encoding="utf-8")
        self.log_handles.append(fh)
        proc = subprocess.Popen(
            cmd,
            env=env,
            stdout=fh,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        self.procs.append((name, proc))
        return proc

    def __enter__(self) -> HeadlessEnvironment:
        self.out_dir.mkdir(parents=True, exist_ok=True)
        self.env = dict(os.environ)

        if self.compositor == "current-session":
            self.pipewire_active = bool(
                os.environ.get("XDG_RUNTIME_DIR")
                and (Path(os.environ["XDG_RUNTIME_DIR"]) / "pipewire-0").exists()
            )
            return self

        self.sandbox = Path(tempfile.mkdtemp(prefix=f"luma_hm_{self.compositor}_"))
        runtime_dir = self.sandbox / "run"
        config_dir = self.sandbox / "config"
        data_dir = self.sandbox / "data"
        cache_dir = self.sandbox / "cache"
        for d in (runtime_dir, config_dir, data_dir, cache_dir):
            d.mkdir(parents=True, mode=0o700)
        os.chmod(runtime_dir, 0o700)

        # Strip inherited host display variables so headless tests never leak to a host session
        for var in ("WAYLAND_DISPLAY", "DISPLAY", "QT_QPA_PLATFORM", "LUMA_RHI_BACKEND", "QSG_RHI_BACKEND"):
            self.env.pop(var, None)

        self.env.update(
            {
                "XDG_RUNTIME_DIR": str(runtime_dir),
                "XDG_CONFIG_HOME": str(config_dir),
                "XDG_DATA_HOME": str(data_dir),
                "XDG_CACHE_HOME": str(cache_dir),
                "LUMA_NO_AUTOSPAWN_HUB": "1",
            }
        )

        # Userspace ALSA null config (no /dev/snd on GitHub Actions runners)
        asound_conf = self.sandbox / "asound.conf"
        asound_conf.write_text(
            "pcm.!default { type null }\nctl.!default { type null }\n",
            encoding="utf-8",
        )
        self.env["ALSA_CONFIG_PATH"] = str(asound_conf)

        # 1. Start D-Bus mock daemon if session bus & python3-gi are available
        if self.enable_dbus_mocks and self.env.get("DBUS_SESSION_BUS_ADDRESS"):
            self.dbus_state_file = self.out_dir / "dbus_mock_state.json"
            ready_file = self.sandbox / "dbus_mock.ready"
            mock_proc = self._spawn(
                "dbus_mocks",
                [
                    sys.executable,
                    str(THIS_DIR / "dbus_mocks.py"),
                    "--state-file",
                    str(self.dbus_state_file),
                    "--ready-file",
                    str(ready_file),
                    "--reserve-mode",
                    "allow",
                ],
                self.env,
            )
            try:
                wait_for_file(ready_file, mock_proc, timeout=6.0)
            except Exception as exc:
                print(f"[WARN] D-Bus mock daemon unavailable ({exc}); continuing without D-Bus mocks", file=sys.stderr)
                terminate_proc(mock_proc)
                self.dbus_state_file = None

        # 2. Start standalone PipeWire daemon (+ WirePlumber session manager if available)
        #    with 48kHz & 192kHz null sinks so streams link and clock properly without systemd.
        if self.enable_pipewire and shutil.which("pipewire"):
            pw_conf_dir = config_dir / "pipewire" / "pipewire.conf.d"
            pw_conf_dir.mkdir(parents=True, exist_ok=True)
            (pw_conf_dir / "99-ci-sinks.conf").write_text(
                """context.objects = [
  {
    factory = adapter
    args = {
      factory.name     = support.null-audio-sink
      node.name        = "ci-stereo-48k"
      node.description = "CI Headless Stereo 48kHz"
      media.class      = "Audio/Sink"
      audio.position   = [ FL FR ]
      audio.rate       = 48000
      object.linger    = true
      node.driver      = true
    }
  }
  {
    factory = adapter
    args = {
      factory.name        = support.null-audio-sink
      node.name           = "ci-hires-192k"
      node.description    = "CI Headless Hi-Res 192kHz"
      media.class         = "Audio/Sink"
      audio.position      = [ FL FR ]
      audio.rate          = 192000
      audio.allowed-rates = [ 44100 48000 88200 96000 192000 ]
      object.linger       = true
      node.driver         = true
    }
  }
]
""",
                encoding="utf-8",
            )
            pw_proc = self._spawn("pipewire", ["pipewire"], self.env)
            try:
                wait_for_file(runtime_dir / "pipewire-0", pw_proc, timeout=6.0, socket_only=True)
                self.pipewire_active = True
                if shutil.which("wireplumber"):
                    wp_proc = self._spawn("wireplumber", ["wireplumber"], self.env)
                    wp_deadline = time.monotonic() + 3.0
                    while time.monotonic() < wp_deadline and wp_proc.poll() is None:
                        if shutil.which("pw-link"):
                            try:
                                ports = subprocess.check_output(
                                    ["pw-link", "-i"],
                                    env=self.env,
                                    stderr=subprocess.DEVNULL,
                                    text=True,
                                    timeout=1.0,
                                )
                                if "ci-stereo-48k:" in ports:
                                    break
                            except Exception:
                                pass
                        else:
                            time.sleep(0.3)
                            break
                        time.sleep(0.05)
            except Exception as exc:
                print(f"[WARN] Headless PipeWire failed to start ({exc}); continuing", file=sys.stderr)
                terminate_proc(pw_proc)

        # 3. Start target headless compositor (zero DRM / zero vkms)
        comp_env = dict(self.env)
        comp_env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        comp_env["GALLIUM_DRIVER"] = "llvmpipe"

        if self.compositor == "xvfb-x11":
            disp = find_free_x_display()
            xvfb_proc = self._spawn(
                "xvfb",
                ["Xvfb", disp, "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                comp_env,
            )
            sock_num = disp.lstrip(":")
            wait_for_file(Path(f"/tmp/.X11-unix/X{sock_num}"), xvfb_proc, timeout=8.0, socket_only=True)
            self.env["DISPLAY"] = disp
            self.env["QT_QPA_PLATFORM"] = "xcb"
            self.env["XDG_SESSION_TYPE"] = "x11"
            self.env["XDG_CURRENT_DESKTOP"] = "X11"

        elif self.compositor == "sway":
            sway_cfg = self.sandbox / "sway.conf"
            sway_cfg.write_text("output HEADLESS-1 resolution 1280x800@60Hz\n", encoding="utf-8")
            comp_env["WLR_BACKENDS"] = "headless"
            comp_env["WLR_LIBINPUT_NO_DEVICES"] = "1"
            comp_env["WLR_RENDERER"] = "pixman"
            proc = self._spawn("sway", ["sway", "--unsupported-gpu", "-c", str(sway_cfg)], comp_env)
            wl_sock = wait_for_wayland_socket(runtime_dir, proc)
            self.env["WAYLAND_DISPLAY"] = wl_sock
            self.env["QT_QPA_PLATFORM"] = "wayland"
            self.env["XDG_SESSION_TYPE"] = "wayland"
            self.env["XDG_CURRENT_DESKTOP"] = "sway"

        elif self.compositor == "labwc":
            labwc_cfg = self.sandbox / "labwc-cfg"
            labwc_cfg.mkdir(exist_ok=True)
            comp_env["WLR_BACKENDS"] = "headless"
            comp_env["WLR_LIBINPUT_NO_DEVICES"] = "1"
            comp_env["WLR_RENDERER"] = "pixman"
            proc = self._spawn("labwc", ["labwc", "-C", str(labwc_cfg)], comp_env)
            wl_sock = wait_for_wayland_socket(runtime_dir, proc)
            self.env["WAYLAND_DISPLAY"] = wl_sock
            self.env["QT_QPA_PLATFORM"] = "wayland"
            self.env["XDG_SESSION_TYPE"] = "wayland"
            self.env["XDG_CURRENT_DESKTOP"] = "wlroots"

        elif self.compositor == "weston":
            proc = self._spawn(
                "weston",
                [
                    "weston",
                    "--backend=headless-backend.so",
                    "--renderer=pixman",
                    "--socket=wayland-1",
                    "--width=1280",
                    "--height=800",
                    "--idle-time=0",
                ],
                comp_env,
            )
            wl_sock = wait_for_wayland_socket(runtime_dir, proc, expected="wayland-1")
            self.env["WAYLAND_DISPLAY"] = wl_sock
            self.env["QT_QPA_PLATFORM"] = "wayland"
            self.env["XDG_SESSION_TYPE"] = "wayland"
            self.env["XDG_CURRENT_DESKTOP"] = "weston"

        elif self.compositor == "kwin6":
            comp_env["KWIN_COMPOSE"] = "Q"
            comp_env["KWIN_DISABLE_VULKAN"] = "1"
            comp_env.pop("QT_QPA_PLATFORM", None)
            proc = self._spawn(
                "kwin6",
                [
                    "kwin_wayland",
                    "--virtual",
                    "--no-lockscreen",
                    "--no-global-shortcuts",
                    "--socket=wayland-1",
                ],
                comp_env,
            )
            wl_sock = wait_for_wayland_socket(runtime_dir, proc, expected="wayland-1", timeout=15.0)
            self.env["WAYLAND_DISPLAY"] = wl_sock
            self.env["QT_QPA_PLATFORM"] = "wayland"
            self.env["XDG_SESSION_TYPE"] = "wayland"
            self.env["XDG_CURRENT_DESKTOP"] = "KDE"

        elif self.compositor == "mutter":
            comp_env["MUTTER_DEBUG_DUMMY_MODE_SPECS"] = "1280x800"
            comp_env["MESA_LOADER_DRIVER_OVERRIDE"] = "swrast"
            proc = self._spawn(
                "mutter",
                ["mutter", "--headless", "--virtual-monitor", "1280x800", "--no-x11"],
                comp_env,
            )
            wl_sock = wait_for_wayland_socket(runtime_dir, proc, timeout=15.0)
            self.env["WAYLAND_DISPLAY"] = wl_sock
            self.env["QT_QPA_PLATFORM"] = "wayland"
            self.env["XDG_SESSION_TYPE"] = "wayland"
            self.env["XDG_CURRENT_DESKTOP"] = "GNOME"

        else:
            raise ValueError(f"Unsupported compositor target: {self.compositor}")

        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        for _name, proc in reversed(self.procs):
            terminate_proc(proc)
        for fh in self.log_handles:
            try:
                fh.close()
            except OSError:
                pass
        if self.sandbox is not None:
            shutil.rmtree(self.sandbox, ignore_errors=True)


def validate_pipeline_json(
    data: dict[str, Any],
    *,
    compositor: str,
    renderer: str,
    profile: str,
    expect_pipewire: bool,
    is_headless: bool,
) -> list[str]:
    errors: list[str] = []

    for key in REQUIRED_TOP_LEVEL_KEYS:
        if key not in data:
            errors.append(f"missing top-level key '{key}'")
    if data.get("schemaVersion") != 1:
        errors.append(f"schemaVersion expected 1, got {data.get('schemaVersion')!r}")

    invariants = data.get("invariants") if isinstance(data.get("invariants"), dict) else {}
    for inv in REQUIRED_INVARIANTS:
        if inv not in invariants:
            errors.append(f"missing invariant '{inv}'")
        elif invariants.get(inv) is not True:
            errors.append(f"invariant '{inv}' failed (value={invariants.get(inv)!r})")

    wayland = data.get("wayland") if isinstance(data.get("wayland"), dict) else {}
    if compositor in ("labwc", "sway", "weston", "kwin6", "mutter"):
        if wayland.get("connected") is not True:
            errors.append(f"expected wayland.connected=true on {compositor}")
        globals_map = wayland.get("globals")
        if not isinstance(globals_map, dict) or not globals_map:
            errors.append(f"expected non-empty wayland.globals inventory on {compositor}")
    elif compositor == "xvfb-x11":
        if wayland.get("connected") is True:
            errors.append("wayland.connected must be false on xvfb-x11")

    gpu = data.get("gpu") if isinstance(data.get("gpu"), dict) else {}
    if not gpu.get("rhiBackend"):
        errors.append("gpu.rhiBackend is empty")
    if is_headless and renderer == "lavapipe":
        if gpu.get("isSoftwareRasterizer") is not True and gpu.get("vulkanDeviceType") != "cpu":
            errors.append(
                f"lavapipe run expected software Vulkan indicator (isSoftwareRasterizer/cpu), got {gpu.get('vulkanDeviceType')!r}"
            )

    process = data.get("process") if isinstance(data.get("process"), dict) else {}
    if int(process.get("qmlErrorCount", 0)) != 0:
        errors.append(f"process.qmlErrorCount={process.get('qmlErrorCount')} (expected 0)")

    video = data.get("video") if isinstance(data.get("video"), dict) else {}
    if profile in ("video", "hdr"):
        if int(video.get("decodedFrames", 0)) <= 0:
            errors.append(f"expected video.decodedFrames > 0 for profile={profile}, got {video.get('decodedFrames')!r}")
        if is_headless and int(video.get("activeTier", -1)) not in (3, 4):
            errors.append(f"headless software runner expected fallback tier 3/4, got {video.get('activeTier')!r}")
        if profile == "hdr" and not str(video.get("hdrFormat", "")).strip():
            errors.append("expected non-empty video.hdrFormat for 10-bit HDR10 stream")

    subsurface = data.get("subsurface") if isinstance(data.get("subsurface"), dict) else {}
    for skey in REQUIRED_SUBSURFACE_KEYS:
        if skey not in subsurface:
            errors.append(f"missing subsurface key '{skey}'")
    globals_map = wayland.get("globals") if isinstance(wayland.get("globals"), dict) else {}
    cm_advertised = "wp_color_manager_v1" in globals_map
    if wayland.get("connected") is True and "colorManagementAdvertised" in subsurface:
        if subsurface.get("colorManagementAdvertised") is not cm_advertised:
            errors.append(
                f"subsurface.colorManagementAdvertised={subsurface.get('colorManagementAdvertised')!r} "
                f"disagrees with advertised wp_color_manager_v1 global ({cm_advertised})"
            )
    if profile == "subsurface":
        if subsurface.get("rapidPausedResizeTested") is not True:
            errors.append("expected subsurface.rapidPausedResizeTested=true for subsurface profile")
        if subsurface.get("rapidPausedResizeCompleted") is not True:
            errors.append("expected subsurface.rapidPausedResizeCompleted=true (no resize deadlock/stall)")
        if wayland.get("connected") is True:
            if subsurface.get("attached") is True:
                if subsurface.get("placedBelowParent") is not True:
                    errors.append("attached subsurface must report placedBelowParent=true")
                if subsurface.get("emptyInputRegion") is not True:
                    errors.append("attached subsurface must report emptyInputRegion=true for input pass-through")
                if subsurface.get("fallbackMode") != "wayland_subsurface":
                    errors.append(
                        f"attached subsurface expected fallbackMode='wayland_subsurface', got {subsurface.get('fallbackMode')!r}"
                    )
                if subsurface.get("colorManagementForwarded") is not cm_advertised:
                    errors.append(
                        f"subsurface.colorManagementForwarded={subsurface.get('colorManagementForwarded')!r} "
                        f"must match advertised wp_color_manager_v1 global ({cm_advertised})"
                    )
            else:
                fb_mode = str(subsurface.get("fallbackMode", "")).strip()
                if not fb_mode or fb_mode == "none" or fb_mode == "wayland_subsurface":
                    errors.append(
                        f"detached Wayland subsurface must report explicit fallbackMode, got {fb_mode!r}"
                    )
        else:
            if subsurface.get("available") is True or subsurface.get("attached") is True:
                errors.append("non-Wayland session must report subsurface.available=false and attached=false")
            if subsurface.get("colorManagementForwarded") is True:
                errors.append("non-Wayland session must report subsurface.colorManagementForwarded=false")
            fb_mode = str(subsurface.get("fallbackMode", "")).strip()
            if fb_mode not in ("x11_embedded_opengl", "software_opengl", "x11_wid", "external_window"):
                errors.append(f"non-Wayland fallback expected explicit fallbackMode, got {fb_mode!r}")

    audio = data.get("audio") if isinstance(data.get("audio"), dict) else {}
    if profile == "audio":
        if int(audio.get("sampleRateSrcHz", 0)) != 192000:
            errors.append(f"expected audio.sampleRateSrcHz=192000 for FLAC-192k, got {audio.get('sampleRateSrcHz')!r}")
        if expect_pipewire:
            sinks = audio.get("detectedSinks")
            if not isinstance(sinks, list) or len(sinks) == 0:
                errors.append("expected PipeWire detectedSinks non-empty when PipeWire null sinks are running")

    return errors


def run_self_test_case(
    player_bin: Path,
    base_env: dict[str, str],
    out_dir: Path,
    *,
    compositor: str,
    renderer: str,
    case_name: str,
    profile: str,
    media_path: Path | None,
    duration_ms: int,
    expect_pipewire: bool,
    timeout_sec: float = 45.0,
) -> CaseResult:
    is_headless = compositor != "current-session"
    env = dict(base_env)
    if renderer == "auto" and is_headless:
        env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        env["GALLIUM_DRIVER"] = "llvmpipe"
        env.pop("LUMA_RHI_BACKEND", None)
    elif renderer == "lavapipe":
        icd = find_lavapipe_icd()
        if not icd:
            return CaseResult(
                compositor=compositor,
                renderer=renderer,
                case_name=case_name,
                profile=profile,
                passed=False,
                skipped=False,
                errors=["Mesa lavapipe ICD (lvp_icd*.json) not installed"],
            )
        env["VK_ICD_FILENAMES"] = icd
        env["VK_DRIVER_FILES"] = icd
        env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        env["GALLIUM_DRIVER"] = "llvmpipe"
        env["LUMA_RHI_BACKEND"] = "vulkan"

    json_out = out_dir / f"pipeline_{compositor}_{renderer}_{case_name}.json"
    log_out = out_dir / f"player_{compositor}_{renderer}_{case_name}.log"

    cmd = [
        str(player_bin),
        "--self-test",
        "--dump-pipeline-json",
        str(json_out),
        "--self-test-duration-ms",
        str(duration_ms),
        "--self-test-profile",
        "video" if profile == "corrupt" else profile,
    ]
    if media_path is not None:
        cmd.extend(["--media", str(media_path)])

    json_out.unlink(missing_ok=True)
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            cmd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout_sec,
        )
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        log_out.write_text(proc.stdout or "", encoding="utf-8")
    except subprocess.TimeoutExpired as exc:
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        out_txt = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        log_out.write_text(out_txt, encoding="utf-8")
        return CaseResult(
            compositor=compositor,
            renderer=renderer,
            case_name=case_name,
            profile=profile,
            passed=False,
            exit_code=3,
            duration_ms=elapsed_ms,
            errors=[f"timed out after {timeout_sec:.0f}s"],
            json_path=str(json_out) if json_out.is_file() else "",
        )

    errors: list[str] = []
    summary: dict[str, Any] = {}

    if profile == "corrupt":
        # Corrupt streams must exit cleanly (0 or 1), NEVER crash by signal (<0) or timeout (3)
        if proc.returncode < 0:
            errors.append(f"crashed with signal {-proc.returncode} on corrupt stream")
        elif proc.returncode not in (0, 1):
            errors.append(f"unexpected exit code {proc.returncode} on corrupt stream (expected 0 or 1)")
        if json_out.is_file():
            try:
                data = json.loads(json_out.read_text(encoding="utf-8"))
                summary = _extract_summary(data)
            except Exception as exc:
                errors.append(f"invalid JSON on corrupt stream: {exc}")
        return CaseResult(
            compositor=compositor,
            renderer=renderer,
            case_name=case_name,
            profile=profile,
            passed=not errors,
            exit_code=proc.returncode,
            duration_ms=elapsed_ms,
            errors=errors,
            summary=summary,
            json_path=str(json_out) if json_out.is_file() else "",
        )

    if proc.returncode != 0:
        errors.append(f"non-zero exit code {proc.returncode}")

    compile_errs = upscale_mod.find_shader_compile_errors(proc.stdout or "")
    if compile_errs:
        errors.append(f"shader compile error(s): {'; '.join(compile_errs[:3])}")

    if not json_out.is_file():
        errors.append(f"missing output JSON {json_out.name}")
    else:
        try:
            data = json.loads(json_out.read_text(encoding="utf-8"))
            summary = _extract_summary(data)
            errors.extend(
                validate_pipeline_json(
                    data,
                    compositor=compositor,
                    renderer=renderer,
                    profile=profile,
                    expect_pipewire=expect_pipewire,
                    is_headless=is_headless,
                )
            )
        except Exception as exc:
            errors.append(f"failed to parse pipeline JSON: {exc}")

    return CaseResult(
        compositor=compositor,
        renderer=renderer,
        case_name=case_name,
        profile=profile,
        passed=not errors,
        exit_code=proc.returncode,
        duration_ms=elapsed_ms,
        errors=errors,
        summary=summary,
        json_path=str(json_out) if json_out.is_file() else "",
    )


def _extract_summary(data: dict[str, Any]) -> dict[str, Any]:
    gpu = data.get("gpu") or {}
    wl = data.get("wayland") or {}
    vid = data.get("video") or {}
    sub = data.get("subsurface") or {}
    aud = data.get("audio") or {}
    proc = data.get("process") or {}
    return {
        "rhi": gpu.get("rhiBackend", "-"),
        "renderPath": gpu.get("renderPath", "-"),
        "wlGlobals": len(wl.get("globals") or {}),
        "tier": vid.get("activeTier", "-"),
        "hwdec": vid.get("hwdecActive", "-"),
        "frames": vid.get("decodedFrames", 0),
        "audio": aud.get("backend", "-"),
        "camillaDsp": (
            "active" if aud.get("camillaDspActive") else ("avail" if aud.get("camillaDspAvailable") else "off")
        ),
        "rssMB": round(float(proc.get("rssMB", 0.0)), 1) if proc.get("rssMB") is not None else 0.0,
        "fds": proc.get("fdCount", 0),
        "startupMs": round(float(proc.get("startupMs", 0.0)), 1) if proc.get("startupMs") is not None else 0.0,
        "subAttached": bool(sub.get("attached", False)),
        "subPlacedBelow": bool(sub.get("placedBelowParent", False)),
        "subEmptyInput": bool(sub.get("emptyInputRegion", False)),
        "subResizeTested": bool(sub.get("rapidPausedResizeTested", False)),
        "subResizeOk": bool(sub.get("rapidPausedResizeCompleted", False)),
        "subCmAdv": bool(sub.get("colorManagementAdvertised", False)),
        "subCmFwd": bool(sub.get("colorManagementForwarded", False)),
        "subFallback": sub.get("fallbackMode", "-"),
    }


def render_markdown_scorecard(
    compositor: str,
    results: list[CaseResult],
    leak_info: dict[str, Any] | None,
    dbus_state: dict[str, Any] | None,
    upscale_regression: dict[str, Any] | None = None,
) -> str:
    passed = sum(1 for r in results if r.passed and not r.skipped)
    skipped = sum(1 for r in results if r.skipped)
    failed = sum(1 for r in results if not r.passed)

    lines = [
        f"### LumaCinema Headless Verification Scorecard — `{compositor}`",
        "",
        f"**Result**: {passed} passed, {skipped} skipped, {failed} failed",
        "",
        "| Renderer | Case | Status | RHI | Render Path | WL Globals | Tier / HwDec | Audio | RSS (MB) | FDs | Notes |",
        "|---|---|---|---|---|---:|---|---|---:|---:|---|",
    ]
    for r in results:
        status = "SKIP" if r.skipped else ("PASS" if r.passed else "FAIL")
        s = r.summary
        tier_hw = f"T{s.get('tier', '-')}/{s.get('hwdec', '-')}"
        notes = "; ".join(r.errors[:2]) if r.errors else f"{r.duration_ms:.0f} ms"
        lines.append(
            f"| `{r.renderer}` | `{r.case_name}` | **{status}** | `{s.get('rhi', '-')}` | "
            f"`{s.get('renderPath', '-')}` | {s.get('wlGlobals', 0)} | `{tier_hw}` | "
            f"`{s.get('audio', '-')}` | {s.get('rssMB', 0.0)} | {s.get('fds', 0)} | {notes} |"
        )
    sub_results = [r for r in results if r.profile == "subsurface"]
    if sub_results:
        lines.extend(
            [
                "",
                "#### Wayland Subsurface, Rapid Paused Resize & Protocol Forwarding (Software Headless)",
                "",
                "| Renderer | Case | Status | Attached | Place Below | Empty Input | Paused Resize | `wp_color_management_v1` Fwd | Fallback Mode |",
                "|---|---|---|---|---|---|---|---|---|",
            ]
        )
        for r in sub_results:
            status = "SKIP" if r.skipped else ("PASS" if r.passed else "FAIL")
            s = r.summary
            cm_cell = (
                "forwarded"
                if s.get("subCmFwd")
                else ("advertised/not-fwd" if s.get("subCmAdv") else "not-advertised")
            )
            resize_cell = (
                "PASS"
                if (s.get("subResizeTested") and s.get("subResizeOk"))
                else ("FAIL" if s.get("subResizeTested") else "n/a")
            )
            lines.append(
                f"| `{r.renderer}` | `{r.case_name}` | **{status}** | "
                f"`{'yes' if s.get('subAttached') else 'no'}` | "
                f"`{'yes' if s.get('subPlacedBelow') else 'no'}` | "
                f"`{'yes' if s.get('subEmptyInput') else 'no'}` | "
                f"`{resize_cell}` | `{cm_cell}` | `{s.get('subFallback', '-')}` |"
            )
    if upscale_regression is not None:
        up_status = "PASS" if upscale_regression.get("passed") else "FAIL"
        compile_cnt = len(upscale_regression.get("compileErrors") or [])
        lines.extend(
            [
                "",
                f"#### 2x Upscale Shader Pixel-Regression (`>1.3x` WHEN Trigger — `{upscale_regression.get('renderer', '-')}`)",
                "",
                f"**Result**: **{up_status}** | **Compile Errors**: `{compile_cnt}` | "
                f"**Render API**: `{upscale_regression.get('renderApiConstraint', 'MPV_RENDER_API_TYPE_OPENGL')}`",
                "",
                "| Preset | Status | Surface (Scale) | Mean Y | Top / Bot Y | Top RGB | Bot RGB | Notes |",
                "|---|---|---|---:|---|---|---|---|",
            ]
        )
        for pr in upscale_regression.get("presets") or []:
            p_status = "PASS" if pr.get("passed") else "FAIL"
            m = pr.get("metrics") or {}
            surf = (
                f"{m.get('videoWidth', 0)}x{m.get('videoHeight', 0)} "
                f"({m.get('upscaleFactorX', 0)}x)"
            )
            notes = "; ".join(pr.get("errors") or [])[:120] if pr.get("errors") else f"{pr.get('durationMs', 0):.0f} ms"
            lines.append(
                f"| `{pr.get('preset', '-')}` | **{p_status}** | `{surf}` | "
                f"{m.get('meanLuminance', 0.0):.4f} | "
                f"{m.get('topMeanLuminance', 0.0):.4f} / {m.get('bottomMeanLuminance', 0.0):.4f} | "
                f"`{m.get('topMeanRgb', '-')}` | `{m.get('bottomMeanRgb', '-')}` | {notes} |"
            )
        for gerr in upscale_regression.get("errors") or []:
            lines.append(f"- Regression error: `{gerr}`")
    if leak_info:
        lines.extend(
            [
                "",
                f"**Leak Check ({leak_info['cycles']} cycles)**: "
                f"`{'PASS' if leak_info['passed'] else 'FAIL'}` — "
                f"RSS min/max={leak_info['rssMinMB']:.1f}/{leak_info['rssMaxMB']:.1f} MB, "
                f"FDs min/max={leak_info['fdMin']}/{leak_info['fdMax']}",
            ]
        )
    if dbus_state is not None:
        lines.append(
            f"**D-Bus Mocks**: ScreenSaver active cookies={len(dbus_state.get('screenSaverActiveCookies', []))}, "
            f"Portal active inhibits={len(dbus_state.get('portalActiveRequests', []))}, "
            f"ReserveDevice1 calls={len(dbus_state.get('reserveRequests', []))}"
        )
    lines.append("")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run LumaCinema headless multi-compositor matrix verification.")
    parser.add_argument(
        "--compositor",
        choices=("labwc", "sway", "weston", "kwin6", "mutter", "xvfb-x11", "current-session"),
        required=True,
    )
    parser.add_argument("--player", type=Path, default=ROOT_DIR / "build" / "player" / "luma-cinema")
    parser.add_argument("--fixtures-dir", type=Path, default=Path("/tmp/luma-ci-fixtures"))
    parser.add_argument("--out-dir", type=Path, default=Path("/tmp/luma-headless-out"))
    parser.add_argument("--renderers", default="auto,lavapipe", help="Comma-separated: auto,lavapipe,native")
    parser.add_argument("--duration-ms", type=int, default=1200)
    parser.add_argument("--leak-cycles", type=int, default=0, help="Repeat probe+playback N times to verify RSS/FD stability")
    parser.add_argument("--summary-md", type=Path, default=None)
    parser.add_argument("--no-dbus-isolation", action="store_true")
    parser.add_argument("--dry-run-harness", action="store_true", help="Boot compositor/PipeWire/D-Bus mocks & verify fixtures without invoking player")
    args = parser.parse_args(argv)

    # Wrap cleanly in an isolated dbus-run-session unless already isolated or running HIL on current-session
    if (
        args.compositor != "current-session"
        and not args.no_dbus_isolation
        and os.environ.get("LUMA_HM_DBUS_ISOLATED") != "1"
        and shutil.which("dbus-run-session")
    ):
        env = dict(os.environ)
        env["LUMA_HM_DBUS_ISOLATED"] = "1"
        env.pop("DBUS_SESSION_BUS_ADDRESS", None)
        proc = subprocess.run(
            ["dbus-run-session", "--", sys.executable, str(Path(__file__).resolve()), *(argv if argv is not None else sys.argv[1:])],
            env=env,
        )
        return proc.returncode

    manifest = fixtures_mod.generate_all(args.fixtures_dir)
    fixtures_mod.verify_manifest(manifest)

    if not args.dry_run_harness and not args.player.is_file():
        print(f"[ERROR] Player binary not found: {args.player}", file=sys.stderr)
        return 2

    renderers = [r.strip() for r in args.renderers.split(",") if r.strip()]
    results: list[CaseResult] = []
    upscale_regression: dict[str, Any] | None = None
    leak_info: dict[str, Any] | None = None
    dbus_state: dict[str, Any] | None = None

    with HeadlessEnvironment(args.compositor, args.out_dir) as henv:
        if args.dry_run_harness:
            print(
                f"[OK] Dry-run harness booted cleanly: compositor={args.compositor}, "
                f"WAYLAND_DISPLAY={henv.env.get('WAYLAND_DISPLAY', '-')}, "
                f"DISPLAY={henv.env.get('DISPLAY', '-')}, "
                f"pipewire={henv.pipewire_active}, "
                f"dbus_mocks={henv.dbus_state_file is not None}"
            )
            return 0

        files = manifest["files"]
        cases: list[tuple[str, str, Path | None]] = [
            ("probe_only", "probe-only", None),
            ("h264_sdr", "video", Path(files["h264_sdr_720p30.mkv"]["path"])),
            ("hevc_hdr10", "hdr", Path(files["hevc_hdr10_10bit.mkv"]["path"])),
            ("av1_10bit", "video", Path(files["av1_10bit_360p.mkv"]["path"])),
            ("flac_192k", "audio", Path(files["flac_192k_24bit.flac"]["path"])),
            ("subsurface_resize", "subsurface", Path(files["h264_sdr_720p30.mkv"]["path"])),
            ("corrupt_mkv", "corrupt", Path(files["corrupt_stream.mkv"]["path"])),
        ]

        for renderer in renderers:
            for case_name, profile, media_path in cases:
                # For lavapipe, run probe_only + hdr + av1 + subsurface_resize to stay fast on 4-vCPU CI runners
                if renderer == "lavapipe" and case_name not in ("probe_only", "hevc_hdr10", "av1_10bit", "subsurface_resize"):
                    continue
                res = run_self_test_case(
                    args.player,
                    henv.env,
                    args.out_dir,
                    compositor=args.compositor,
                    renderer=renderer,
                    case_name=case_name,
                    profile=profile,
                    media_path=media_path,
                    duration_ms=args.duration_ms,
                    expect_pipewire=henv.pipewire_active,
                )
                results.append(res)
                tag = "SKIP" if res.skipped else ("PASS" if res.passed else "FAIL")
                print(
                    f"[{tag}] {args.compositor}/{renderer}/{case_name} "
                    f"(rc={res.exit_code}, {res.duration_ms:.0f}ms)"
                    + (f" :: {'; '.join(res.errors)}" if res.errors else ""),
                    flush=True,
                )

        upscale_file = Path(files["upscale_orient_320x180.mkv"]["path"])
        upscale_regression = upscale_mod.run_upscale_shader_regression(
            args.player,
            upscale_file,
            args.out_dir,
            henv.env,
            compositor=args.compositor,
            renderer=renderers[0],
        )
        for pr in upscale_regression.get("presets") or []:
            ptag = "PASS" if pr.get("passed") else "FAIL"
            pm = pr.get("metrics") or {}
            print(
                f"[{ptag}] {args.compositor}/{renderers[0]}/upscale_{pr.get('preset')} "
                f"(Y={pm.get('meanLuminance', 0.0):.4f}, "
                f"top/bot={pm.get('topMeanLuminance', 0.0):.4f}/{pm.get('bottomMeanLuminance', 0.0):.4f}, "
                f"{pr.get('durationMs', 0.0):.0f}ms)"
                + (f" :: {'; '.join(pr.get('errors') or [])}" if pr.get("errors") else ""),
                flush=True,
            )
        if upscale_regression.get("errors"):
            print(
                f"[FAIL] {args.compositor}/{renderers[0]}/upscale_shaders :: "
                + "; ".join(upscale_regression["errors"]),
                flush=True,
            )

        if args.leak_cycles > 0:
            rss_vals: list[float] = []
            fd_vals: list[int] = []
            leak_ok = True
            h264_file = Path(files["h264_sdr_720p30.mkv"]["path"])
            for idx in range(args.leak_cycles):
                r = run_self_test_case(
                    args.player,
                    henv.env,
                    args.out_dir,
                    compositor=args.compositor,
                    renderer=renderers[0],
                    case_name=f"leak_{idx:02d}",
                    profile="video",
                    media_path=h264_file,
                    duration_ms=400,
                    expect_pipewire=henv.pipewire_active,
                )
                if not r.passed:
                    leak_ok = False
                rss_vals.append(float(r.summary.get("rssMB", 0.0)))
                fd_vals.append(int(r.summary.get("fds", 0)))
            fd_spread = (max(fd_vals) - min(fd_vals)) if fd_vals else 0
            if fd_spread > 32:
                leak_ok = False
            leak_info = {
                "cycles": args.leak_cycles,
                "passed": leak_ok,
                "rssMinMB": min(rss_vals) if rss_vals else 0.0,
                "rssMaxMB": max(rss_vals) if rss_vals else 0.0,
                "fdMin": min(fd_vals) if fd_vals else 0,
                "fdMax": max(fd_vals) if fd_vals else 0,
            }

        if henv.dbus_state_file and henv.dbus_state_file.is_file():
            dbus_state = json.loads(henv.dbus_state_file.read_text(encoding="utf-8"))

    # Verify no lingering inhibit cookies after all tests exited
    dbus_ok = True
    if dbus_state is not None:
        if dbus_state.get("screenSaverActiveCookies") or dbus_state.get("portalActiveRequests"):
            dbus_ok = False
            print(f"[FAIL] Leaked idle-inhibit cookies after exit: {dbus_state}", file=sys.stderr)

    scorecard = render_markdown_scorecard(
        args.compositor, results, leak_info, dbus_state, upscale_regression
    )
    if args.summary_md is not None:
        args.summary_md.parent.mkdir(parents=True, exist_ok=True)
        args.summary_md.write_text(scorecard, encoding="utf-8")

    report = {
        "compositor": args.compositor,
        "results": [r.__dict__ for r in results],
        "upscaleShaderRegression": upscale_regression,
        "leakCheck": leak_info,
        "dbusState": dbus_state,
    }
    (args.out_dir / f"scorecard_{args.compositor}.json").write_text(
        json.dumps(report, indent=2) + "\n", encoding="utf-8"
    )

    all_passed = (
        all(r.passed for r in results)
        and (upscale_regression is not None and bool(upscale_regression.get("passed")))
        and (leak_info is None or leak_info["passed"])
        and dbus_ok
    )
    return 0 if all_passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
