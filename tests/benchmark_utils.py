#!/usr/bin/env python3
"""Shared stdlib-only utilities for LumaCinema stress & HIL benchmark harnesses.

Provides:
  - Versioned benchmark schema validation (tests/benchmark_schema.json)
  - Host hardware / GPU / renderer / OS / Qt metadata collection
  - Cross-machine host compatibility checks, refusal & override gating
  - Baseline diff calculation and configurable regression thresholds
  - /proc/<pid>/smaps_rollup RSS/PSS parsing
  - Optional Linux RAPL (/sys/class/powercap/intel-rapl*) and /sys/class/power_supply sampling
  - QML backdrop-blur capability detection (matte-only vs live blur)
"""

from __future__ import annotations

import glob
import json
import os
import platform
import re
import shutil
import subprocess
import time
from pathlib import Path
from typing import Any

SCHEMA_VERSION = 1
TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parent
DEFAULT_SCHEMA_PATH = TESTS_DIR / "benchmark_schema.json"

VALID_HARNESSES = ("performance_stress", "luma_hil", "frame_pacer_benchmark", "mpv_comparison")

HOME_PATH_RE = re.compile(r"(?:^|(?<=[\s`'\"(=:]))(/(?:home|Users)/[^/\s`'\"()]+(?:/[^\s`'\"()]*)?)")


def redact_home_paths(text: str) -> str:
    """Redact personal /home/<user>/ or /Users/<user>/ paths from arbitrary text."""
    def _replace(match: re.Match[str]) -> str:
        raw = match.group(1)
        parts = raw.split("/", 3)
        if len(parts) >= 4 and parts[3]:
            return f"<redacted-home>/{parts[3]}"
        return "<redacted-home>"

    return HOME_PATH_RE.sub(_replace, text)


def find_home_path_leaks(obj: Any, *, prefix: str = "") -> list[str]:
    """Recursively scan a JSON-like structure for personal /home/<user>/ path leaks."""
    leaks: list[str] = []
    if isinstance(obj, str):
        for match in HOME_PATH_RE.finditer(obj):
            loc = prefix or "<root>"
            leaks.append(f"{loc}: {match.group(1)}")
    elif isinstance(obj, dict):
        for k, v in obj.items():
            key_path = f"{prefix}.{k}" if prefix else str(k)
            leaks.extend(find_home_path_leaks(v, prefix=key_path))
    elif isinstance(obj, (list, tuple)):
        for idx, item in enumerate(obj):
            item_path = f"{prefix}[{idx}]"
            leaks.extend(find_home_path_leaks(item, prefix=item_path))
    return leaks

DEFAULT_THRESHOLDS: dict[str, float | int] = {
    "max_latency_regression_pct": 20.0,
    "max_rss_regression_pct": 15.0,
    "max_rss_regression_mb": 64.0,
    "max_fd_regression": 16,
    "max_blur_delta_ms": 8.0,
    "max_power_regression_pct": 15.0,
}

SOFTWARE_RENDERER_MARKERS = ("llvmpipe", "lavapipe", "softpipe", "swrast", "software")


def is_software_renderer_name(name: str | None) -> bool:
    if not name:
        return False
    lower = name.lower()
    return any(marker in lower for marker in SOFTWARE_RENDERER_MARKERS)


def detect_qt_version() -> str:
    candidates: list[Path] = []
    for env_key in ("QT_DIR", "Qt6_DIR"):
        raw = os.environ.get(env_key, "").strip()
        if raw:
            p = Path(raw)
            for base in (p, p.parent.parent.parent):
                candidates.extend([base / "bin" / "qmake6", base / "bin" / "qmake"])
    for raw_prefix in os.environ.get("CMAKE_PREFIX_PATH", "").split(os.pathsep):
        raw_prefix = raw_prefix.strip()
        if raw_prefix:
            p = Path(raw_prefix)
            candidates.extend([p / "bin" / "qmake6", p / "bin" / "qmake"])
    for name in ("qmake6", "qmake"):
        found = shutil.which(name)
        if found:
            candidates.append(Path(found))
    candidates.extend([Path("/usr/lib/qt6/bin/qmake"), Path("/usr/lib/x86_64-linux-gnu/qt6/bin/qmake")])
    seen: set[str] = set()
    for cand in candidates:
        s = str(cand)
        if s in seen or not cand.is_file() or not os.access(cand, os.X_OK):
            continue
        seen.add(s)
        try:
            ver = subprocess.check_output([s, "-query", "QT_VERSION"], text=True, timeout=5).strip()
            if ver:
                return ver
        except Exception:
            continue
    return "unknown"


def detect_git_commit(repo_root: Path = REPO_ROOT) -> str:
    try:
        return subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo_root, text=True, timeout=5).strip()
    except Exception:
        return "unknown"


def read_cpu_model() -> str:
    try:
        for line in Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.lower().startswith("model name") and ":" in line:
                val = line.split(":", 1)[1].strip()
                if val:
                    return val
    except OSError:
        pass
    return platform.processor() or platform.machine() or "unknown"


def read_ram_total_mb() -> float | None:
    try:
        for line in Path("/proc/meminfo").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("MemTotal:"):
                parts = line.split()
                if len(parts) >= 2 and parts[1].isdigit():
                    return round(int(parts[1]) / 1024.0, 1)
    except OSError:
        pass
    return None


def detect_drm_gpu_info() -> tuple[str, str | None]:
    cards: list[tuple[str, str]] = []
    for uevent in sorted(glob.glob("/sys/class/drm/card*/device/uevent")):
        card_name = Path(uevent).parent.parent.name
        if "-" in card_name:
            continue
        driver = ""
        pci_id = ""
        try:
            for line in Path(uevent).read_text(encoding="utf-8", errors="replace").splitlines():
                if line.startswith("DRIVER="):
                    driver = line.split("=", 1)[1].strip()
                elif line.startswith("PCI_ID="):
                    pci_id = line.split("=", 1)[1].strip()
        except OSError:
            continue
        if driver or pci_id:
            label = f"{driver} ({pci_id})" if driver and pci_id else (driver or pci_id)
            cards.append((label, driver or None))
    if cards:
        return cards[0][0], cards[0][1]
    return "unknown", None


def collect_host_metadata(
    *,
    gpu_device: str | None = None,
    gpu_driver: str | None = None,
    renderer: str | None = None,
    is_software_rasterizer: bool | None = None,
    software_decode: bool | None = None,
    qt_version: str | None = None,
    display_session: str | None = None,
) -> dict[str, Any]:
    drm_device, drm_driver = detect_drm_gpu_info()
    env_sw = (
        os.environ.get("LIBGL_ALWAYS_SOFTWARE") == "1"
        or os.environ.get("QT_QUICK_BACKEND", "").lower() == "software"
    )
    resolved_renderer = (
        renderer
        or ("llvmpipe" if env_sw else None)
        or os.environ.get("QSG_RHI_BACKEND")
        or os.environ.get("LUMA_RHI_BACKEND")
        or ("llvmpipe" if drm_device == "unknown" else "native")
    )
    resolved_gpu = gpu_device or ("llvmpipe" if env_sw else drm_device)
    resolved_driver = gpu_driver if gpu_driver is not None else ("llvmpipe" if env_sw else drm_driver)
    if is_software_rasterizer is None:
        resolved_sw = env_sw or is_software_renderer_name(resolved_renderer) or is_software_renderer_name(resolved_gpu)
    else:
        resolved_sw = bool(is_software_rasterizer)
    resolved_session = (
        display_session
        or os.environ.get("XDG_SESSION_TYPE")
        or ("wayland" if os.environ.get("WAYLAND_DISPLAY") else ("x11" if os.environ.get("DISPLAY") else "headless"))
    )
    return {
        "os": platform.system() or "unknown",
        "kernel": platform.release() or "unknown",
        "platform": platform.platform(),
        "arch": platform.machine() or "unknown",
        "cpu_model": read_cpu_model(),
        "logical_cpus": os.cpu_count(),
        "ram_total_mb": read_ram_total_mb(),
        "gpu_device": str(resolved_gpu or "unknown"),
        "gpu_driver": str(resolved_driver) if resolved_driver else None,
        "renderer": str(resolved_renderer or "unknown"),
        "is_software_rasterizer": resolved_sw,
        "software_decode": software_decode,
        "qt_version": qt_version or detect_qt_version(),
        "display_session": str(resolved_session or "unknown"),
    }


def parse_smaps_rollup(source: Path | str | None) -> dict[str, float | None]:
    """Parse /proc/<pid>/smaps_rollup (Path or raw text) into MB metrics."""
    empty: dict[str, float | None] = {
        "rss_mb": None,
        "pss_mb": None,
        "private_dirty_mb": None,
        "anonymous_mb": None,
    }
    if source is None:
        return empty
    if isinstance(source, Path):
        try:
            text = source.read_text(encoding="utf-8", errors="replace")
        except OSError:
            return empty
    else:
        text = str(source)
    key_map = {
        "Rss:": "rss_mb",
        "Pss:": "pss_mb",
        "Private_Dirty:": "private_dirty_mb",
        "Anonymous:": "anonymous_mb",
    }
    result = dict(empty)
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] in key_map:
            try:
                result[key_map[parts[0]]] = round(int(parts[1]) / 1024.0, 2)
            except ValueError:
                continue
    return result


def read_proc_smaps_rollup(pid: int) -> dict[str, float | None]:
    return parse_smaps_rollup(Path(f"/proc/{pid}/smaps_rollup"))


def detect_qml_blur_capability(repo_root: Path = REPO_ROOT) -> dict[str, Any]:
    """Inspect GlassIsland.qml to report matte-only vs live backdrop blur capability truthfully."""
    glass_path = repo_root / "player/qml/components/GlassIsland.qml"
    if not glass_path.is_file():
        return {
            "live_backdrop_blur_supported": False,
            "surface_mode": "unknown",
            "toggle_setting": "blurDisabled",
            "reason": "GlassIsland.qml not found",
        }
    try:
        text = glass_path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        return {
            "live_backdrop_blur_supported": False,
            "surface_mode": "unknown",
            "toggle_setting": "blurDisabled",
            "reason": f"unable to read GlassIsland.qml: {exc}",
        }
    has_live_blur = bool(re.search(r"blurEnabled\s*:\s*true", text))
    matte_only = (not has_live_blur) and ("hasLiveBackdrop: false" in text or "Matte" in text or "live backdrop blur is permanently disabled" in text)
    if has_live_blur:
        return {
            "live_backdrop_blur_supported": True,
            "surface_mode": "live_blur",
            "toggle_setting": "blurDisabled",
            "reason": None,
        }
    if matte_only:
        return {
            "live_backdrop_blur_supported": False,
            "surface_mode": "matte_only",
            "toggle_setting": "blurDisabled",
            "reason": "GlassIsland and ProgressiveTopBar use matte surfaces on main (live MultiEffect blur disabled); A/B measures translucent-matte (blurDisabled=0) vs opaque-solid (blurDisabled=1) overlay delta.",
        }
    return {
        "live_backdrop_blur_supported": False,
        "surface_mode": "no_live_blur",
        "toggle_setting": "blurDisabled",
        "reason": "No live MultiEffect blurEnabled: true detected in GlassIsland.qml.",
    }


def read_rapl_snapshot(base_dir: Path | str = "/sys/class/powercap") -> dict[str, Any]:
    """Read Linux intel-rapl* energy counters in microjoules; degrade gracefully when unreadable."""
    base = Path(base_dir)
    if not base.exists() or not base.is_dir():
        return {
            "available": False,
            "reason": f"powercap directory unavailable: {base}",
            "ts": time.monotonic(),
            "domains": {},
        }
    try:
        entries = sorted(base.iterdir(), key=lambda p: p.name)
    except OSError as exc:
        return {
            "available": False,
            "reason": f"cannot list {base}: {exc}",
            "ts": time.monotonic(),
            "domains": {},
        }

    domains: dict[str, dict[str, Any]] = {}
    errors: list[str] = []
    for entry in entries:
        if not entry.name.startswith("intel-rapl") or not entry.is_dir():
            continue
        energy_file = entry / "energy_uj"
        if not energy_file.exists():
            continue
        try:
            raw_uj = energy_file.read_text(encoding="utf-8", errors="replace").strip()
            energy_uj = int(raw_uj)
        except (OSError, ValueError) as exc:
            errors.append(f"{entry.name}: {exc}")
            continue
        name = entry.name
        name_file = entry / "name"
        try:
            if name_file.exists():
                parsed_name = name_file.read_text(encoding="utf-8", errors="replace").strip()
                if parsed_name:
                    name = parsed_name
        except OSError:
            pass
        max_range_uj: int | None = None
        max_file = entry / "max_energy_range_uj"
        try:
            if max_file.exists():
                raw_max = max_file.read_text(encoding="utf-8", errors="replace").strip()
                if raw_max.isdigit():
                    max_range_uj = int(raw_max)
        except OSError:
            pass
        domains[entry.name] = {
            "name": name,
            "energy_uj": energy_uj,
            "max_energy_range_uj": max_range_uj,
            "is_package": entry.name.count(":") == 1,
        }

    if not domains:
        reason = "; ".join(errors[:3]) if errors else f"no readable intel-rapl energy_uj counters in {base}"
        return {
            "available": False,
            "reason": reason,
            "ts": time.monotonic(),
            "domains": {},
        }
    return {
        "available": True,
        "reason": None,
        "ts": time.monotonic(),
        "domains": domains,
    }


def compute_rapl_delta(
    start_snap: dict[str, Any] | None,
    end_snap: dict[str, Any] | None,
    duration_s: float,
) -> dict[str, Any]:
    """Compute Joules and average Watts per RAPL domain (handling counter wrap-around)."""
    if not start_snap or not end_snap:
        return {
            "status": "unavailable",
            "reason": "missing RAPL start or end snapshot",
            "duration_s": round(duration_s, 3) if duration_s and duration_s > 0 else None,
            "joules": None,
            "avgWatts": None,
            "domains": {},
        }
    if not start_snap.get("available") or not end_snap.get("available"):
        reason = start_snap.get("reason") or end_snap.get("reason") or "RAPL unavailable"
        return {
            "status": "unavailable",
            "reason": reason,
            "duration_s": round(duration_s, 3) if duration_s and duration_s > 0 else None,
            "joules": None,
            "avgWatts": None,
            "domains": {},
        }
    if duration_s <= 0:
        return {
            "status": "unavailable",
            "reason": "non-positive duration",
            "duration_s": None,
            "joules": None,
            "avgWatts": None,
            "domains": {},
        }

    start_domains = start_snap.get("domains") or {}
    end_domains = end_snap.get("domains") or {}
    delta_domains: dict[str, dict[str, Any]] = {}
    pkg_joules_total = 0.0
    pkg_found = False

    for dom_id, s_info in start_domains.items():
        if dom_id not in end_domains:
            continue
        e_info = end_domains[dom_id]
        s_uj = s_info["energy_uj"]
        e_uj = e_info["energy_uj"]
        max_uj = e_info.get("max_energy_range_uj") or s_info.get("max_energy_range_uj")
        if e_uj >= s_uj:
            delta_uj = e_uj - s_uj
        elif max_uj and max_uj > s_uj:
            delta_uj = (max_uj - s_uj) + e_uj
        else:
            continue
        joules = delta_uj / 1_000_000.0
        watts = joules / duration_s
        delta_domains[dom_id] = {
            "name": e_info.get("name") or dom_id,
            "joules": round(joules, 4),
            "avgWatts": round(watts, 3),
            "is_package": bool(e_info.get("is_package")),
        }
        if e_info.get("is_package"):
            pkg_joules_total += joules
            pkg_found = True

    if not delta_domains:
        return {
            "status": "unavailable",
            "reason": "no matching RAPL domains between start and end snapshots",
            "duration_s": round(duration_s, 3),
            "joules": None,
            "avgWatts": None,
            "domains": {},
        }

    if not pkg_found:
        pkg_joules_total = sum(d["joules"] for d in delta_domains.values())

    return {
        "status": "ok",
        "reason": None,
        "duration_s": round(duration_s, 3),
        "joules": round(pkg_joules_total, 4),
        "avgWatts": round(pkg_joules_total / duration_s, 3),
        "domains": delta_domains,
    }


def read_power_supply_snapshot(base_dir: Path | str = "/sys/class/power_supply") -> dict[str, Any]:
    """Read Linux /sys/class/power_supply wattage (power_now or current_now * voltage_now)."""
    base = Path(base_dir)
    if not base.exists() or not base.is_dir():
        return {
            "available": False,
            "reason": f"power_supply directory unavailable: {base}",
            "supplies": [],
        }
    try:
        entries = sorted(base.iterdir(), key=lambda p: p.name)
    except OSError as exc:
        return {
            "available": False,
            "reason": f"cannot list {base}: {exc}",
            "supplies": [],
        }

    supplies: list[dict[str, Any]] = []
    for entry in entries:
        if not entry.is_dir():
            continue
        watts: float | None = None
        power_file = entry / "power_now"
        current_file = entry / "current_now"
        voltage_file = entry / "voltage_now"
        status_file = entry / "status"
        status_val = None
        try:
            if status_file.exists():
                status_val = status_file.read_text(encoding="utf-8", errors="replace").strip()
        except OSError:
            pass
        try:
            if power_file.exists():
                raw = power_file.read_text(encoding="utf-8", errors="replace").strip()
                watts = abs(int(raw)) / 1_000_000.0
            elif current_file.exists() and voltage_file.exists():
                raw_i = current_file.read_text(encoding="utf-8", errors="replace").strip()
                raw_v = voltage_file.read_text(encoding="utf-8", errors="replace").strip()
                watts = (abs(int(raw_i)) * abs(int(raw_v))) / 1_000_000_000_000.0
        except (OSError, ValueError):
            continue
        if watts is not None:
            supplies.append({
                "name": entry.name,
                "status": status_val,
                "watts": round(watts, 3),
            })

    if not supplies:
        return {
            "available": False,
            "reason": f"no readable power_now/current_now sensors in {base}",
            "supplies": [],
        }
    return {
        "available": True,
        "reason": None,
        "supplies": supplies,
    }


def summarize_power_supply(samples: list[dict[str, Any]]) -> dict[str, Any]:
    """Summarize a list of read_power_supply_snapshot() readings into average Watts."""
    watts_vals: list[float] = []
    reasons: list[str] = []
    for snap in samples:
        if snap and snap.get("available"):
            total = sum(float(s["watts"]) for s in (snap.get("supplies") or []) if s.get("watts") is not None)
            watts_vals.append(total)
        elif snap and snap.get("reason"):
            reasons.append(str(snap["reason"]))
    if not watts_vals:
        return {
            "status": "unavailable",
            "reason": reasons[0] if reasons else "no power_supply samples collected",
            "avgWatts": None,
            "samples": 0,
        }
    return {
        "status": "ok",
        "reason": None,
        "avgWatts": round(sum(watts_vals) / len(watts_vals), 3),
        "samples": len(watts_vals),
    }


def _is_num(val: Any) -> bool:
    return isinstance(val, (int, float)) and not isinstance(val, bool)


def validate_benchmark_document(doc: Any, schema_path: Path | None = None) -> list[str]:
    """Validate a benchmark baseline/report JSON document against benchmark_schema.json."""
    errors: list[str] = []
    schema_file = schema_path or DEFAULT_SCHEMA_PATH
    try:
        schema = json.loads(schema_file.read_text(encoding="utf-8"))
        if not isinstance(schema, dict) or schema.get("type") != "object":
            errors.append(f"invalid schema file: {schema_file}")
    except (OSError, ValueError) as exc:
        errors.append(f"cannot load schema {schema_file}: {exc}")
        return errors

    if not isinstance(doc, dict):
        return ["document root must be a JSON object"]

    for req in schema.get("required", []):
        if req not in doc:
            errors.append(f"missing required top-level key: {req}")

    if doc.get("schema_version") != SCHEMA_VERSION:
        errors.append(f"schema_version must be {SCHEMA_VERSION}, got {doc.get('schema_version')!r}")

    if doc.get("harness") not in VALID_HARNESSES:
        errors.append(f"harness must be one of {VALID_HARNESSES}, got {doc.get('harness')!r}")

    if not isinstance(doc.get("template"), bool):
        errors.append("template must be a boolean")

    for str_key in ("captured_at", "git_commit"):
        if str_key in doc and not isinstance(doc[str_key], str):
            errors.append(f"{str_key} must be a string")

    host = doc.get("host")
    if not isinstance(host, dict):
        errors.append("host must be an object")
    else:
        host_req = schema.get("properties", {}).get("host", {}).get("required", [])
        for key in host_req:
            if key not in host:
                errors.append(f"host missing required key: {key}")
        for key in ("os", "kernel", "arch", "cpu_model", "gpu_device", "renderer", "qt_version"):
            if key in host and not isinstance(host[key], str):
                errors.append(f"host.{key} must be a string")
        if "is_software_rasterizer" in host and not isinstance(host["is_software_rasterizer"], bool):
            errors.append("host.is_software_rasterizer must be a boolean")
        if "software_decode" in host and host["software_decode"] is not None and not isinstance(host["software_decode"], bool):
            errors.append("host.software_decode must be a boolean or null")
        if "logical_cpus" in host and host["logical_cpus"] is not None:
            if not isinstance(host["logical_cpus"], int) or isinstance(host["logical_cpus"], bool) or host["logical_cpus"] < 1:
                errors.append("host.logical_cpus must be an integer >= 1 or null")
        if "ram_total_mb" in host and host["ram_total_mb"] is not None and not _is_num(host["ram_total_mb"]):
            errors.append("host.ram_total_mb must be a number or null")

    metrics = doc.get("metrics")
    if not isinstance(metrics, dict):
        errors.append("metrics must be an object")
    else:
        cold_start = metrics.get("cold_start")
        if cold_start is not None:
            if not isinstance(cold_start, dict):
                errors.append("metrics.cold_start must be an object or null")
            elif cold_start.get("first_frame_status") not in (None, "ok", "unavailable"):
                errors.append(f"invalid metrics.cold_start.first_frame_status: {cold_start.get('first_frame_status')!r}")

        blur_ab = metrics.get("blur_ab")
        if blur_ab is not None:
            if not isinstance(blur_ab, dict):
                errors.append("metrics.blur_ab must be an object or null")
            elif blur_ab.get("status") not in ("ok", "matte_only", "unavailable"):
                errors.append(f"invalid metrics.blur_ab.status: {blur_ab.get('status')!r}")

        soak = metrics.get("soak")
        if soak is not None:
            if not isinstance(soak, dict):
                errors.append("metrics.soak must be an object or null")
            elif soak.get("mode") not in ("in_process", "multi_process", "unavailable"):
                errors.append(f"invalid metrics.soak.mode: {soak.get('mode')!r}")

        power = metrics.get("power")
        if power is not None:
            if not isinstance(power, dict):
                errors.append("metrics.power must be an object or null")
            else:
                for bkey in ("rapl_available", "power_supply_available", "certification_eligible"):
                    if bkey in power and not isinstance(power[bkey], bool):
                        errors.append(f"metrics.power.{bkey} must be a boolean")
                phases = power.get("phases")
                if phases is not None and not isinstance(phases, dict):
                    errors.append("metrics.power.phases must be an object")
                elif isinstance(phases, dict):
                    for pname, pdata in phases.items():
                        if not isinstance(pdata, dict) or pdata.get("status") not in ("ok", "unavailable"):
                            errors.append(f"invalid metrics.power.phases.{pname}.status")

        mpv_cmp = metrics.get("mpv_comparison")
        if mpv_cmp is not None:
            if not isinstance(mpv_cmp, dict):
                errors.append("metrics.mpv_comparison must be an object or null")
            else:
                if mpv_cmp.get("source_kind") not in ("synthetic_fixtures", "user_media_dir", "reference_workstation"):
                    errors.append(f"invalid metrics.mpv_comparison.source_kind: {mpv_cmp.get('source_kind')!r}")
                if not isinstance(mpv_cmp.get("window_size"), str) or not mpv_cmp["window_size"].strip():
                    errors.append("metrics.mpv_comparison.window_size must be a non-empty string")
                if not _is_num(mpv_cmp.get("duration_sec")) or float(mpv_cmp["duration_sec"]) <= 0:
                    errors.append("metrics.mpv_comparison.duration_sec must be a positive number")
                if "software_labeled" in mpv_cmp and not isinstance(mpv_cmp["software_labeled"], bool):
                    errors.append("metrics.mpv_comparison.software_labeled must be a boolean")
                tel = mpv_cmp.get("telemetry_availability")
                if tel is not None:
                    if not isinstance(tel, dict):
                        errors.append("metrics.mpv_comparison.telemetry_availability must be an object")
                    else:
                        for tkey in ("rapl", "gpu_power", "vapoursynth"):
                            if tkey in tel and tel[tkey] not in ("available", "unavailable"):
                                errors.append(f"invalid metrics.mpv_comparison.telemetry_availability.{tkey}: {tel[tkey]!r}")
                entries = mpv_cmp.get("entries")
                if not isinstance(entries, list) or not entries:
                    errors.append("metrics.mpv_comparison.entries must be a non-empty list")
                else:
                    for idx, entry in enumerate(entries):
                        if not isinstance(entry, dict):
                            errors.append(f"metrics.mpv_comparison.entries[{idx}] must be an object")
                            continue
                        for req_str in ("clip", "player", "mode", "active_decode"):
                            if not isinstance(entry.get(req_str), str) or not entry[req_str].strip():
                                errors.append(f"metrics.mpv_comparison.entries[{idx}].{req_str} must be a non-empty string")
                        for opt_num in (
                            "cold_start_ms",
                            "first_frame_ms",
                            "rss_peak_mb",
                            "pss_peak_mb",
                            "cpu_percent",
                            "rapl_avg_watts",
                            "gpu_power_watts",
                            "gpu_util_percent",
                            "measured_fps",
                            "p50_frame_ms",
                            "p99_frame_ms",
                        ):
                            val = entry.get(opt_num)
                            if val is not None and not _is_num(val):
                                errors.append(f"metrics.mpv_comparison.entries[{idx}].{opt_num} must be numeric or null")
                        dropped = entry.get("dropped_frames")
                        if dropped is not None and (not isinstance(dropped, int) or isinstance(dropped, bool) or dropped < 0):
                            errors.append(f"metrics.mpv_comparison.entries[{idx}].dropped_frames must be an integer >= 0 or null")
                        if "is_software_decode" in entry and not isinstance(entry["is_software_decode"], bool):
                            errors.append(f"metrics.mpv_comparison.entries[{idx}].is_software_decode must be a boolean")
                        for status_key in ("rapl_status", "gpu_telemetry_status"):
                            if status_key in entry and entry[status_key] not in ("ok", "unavailable"):
                                errors.append(f"invalid metrics.mpv_comparison.entries[{idx}].{status_key}: {entry[status_key]!r}")
        elif doc.get("harness") == "mpv_comparison":
            errors.append("harness='mpv_comparison' requires metrics.mpv_comparison")

    thresholds = doc.get("thresholds")
    if thresholds is not None:
        if not isinstance(thresholds, dict):
            errors.append("thresholds must be an object")
        else:
            for k, v in thresholds.items():
                if not _is_num(v):
                    errors.append(f"thresholds.{k} must be numeric")

    notes = doc.get("notes")
    if notes is not None:
        if not isinstance(notes, list) or not all(isinstance(n, str) for n in notes):
            errors.append("notes must be a list of strings")

    for leak in find_home_path_leaks(doc):
        errors.append(f"personal home path leak detected at {leak}")

    return errors


def _norm(val: Any) -> str:
    return str(val or "").strip().lower()


def check_host_compatibility(
    current_host: dict[str, Any],
    baseline_host: dict[str, Any],
    *,
    baseline_is_template: bool = False,
) -> dict[str, Any]:
    """Compare host OS, GPU, renderer, and software-rasterizer flags between runs."""
    mismatches: list[dict[str, Any]] = []
    warnings: list[str] = []

    for field in ("os", "gpu_device", "renderer"):
        cur_val = current_host.get(field)
        base_val = baseline_host.get(field)
        if _norm(cur_val) != _norm(base_val):
            mismatches.append({"field": field, "current": cur_val, "baseline": base_val})

    cur_sw = bool(current_host.get("is_software_rasterizer")) or is_software_renderer_name(current_host.get("renderer")) or is_software_renderer_name(current_host.get("gpu_device"))
    base_sw = bool(baseline_host.get("is_software_rasterizer")) or is_software_renderer_name(baseline_host.get("renderer")) or is_software_renderer_name(baseline_host.get("gpu_device"))
    if cur_sw != base_sw:
        mismatches.append({"field": "is_software_rasterizer", "current": cur_sw, "baseline": base_sw})

    if mismatches:
        fields_str = ", ".join(m["field"] for m in mismatches)
        warnings.append(
            f"HOST MISMATCH ({fields_str}): cross-machine RSS and timing comparisons are invalid; "
            "strict pass/fail gating is refused unless --allow-host-mismatch (or --force-compare) is passed."
        )

    if baseline_is_template:
        warnings.append(
            "Baseline is a reference template (template=true), not a host-captured baseline. "
            "Generate a real baseline on this machine with --write-baseline."
        )

    sw_decode = current_host.get("software_decode") is True
    if cur_sw or sw_decode:
        warnings.append(
            "Software rasterizer (llvmpipe/lavapipe) or software decode active: "
            "do NOT claim cross-machine performance gains or physical wattage certification."
        )

    certification_eligible = (not cur_sw) and (not sw_decode) and (not baseline_is_template) and (len(mismatches) == 0)
    return {
        "compatible": len(mismatches) == 0,
        "mismatches": mismatches,
        "warnings": warnings,
        "is_software_rasterizer": cur_sw,
        "software_decode": sw_decode,
        "baseline_is_template": baseline_is_template,
        "certification_eligible": certification_eligible,
    }


def _eval_metric(
    name: str,
    category: str,
    unit: str,
    baseline: float | int | None,
    current: float | int | None,
    thresholds: dict[str, float | int],
) -> dict[str, Any]:
    if baseline is None or current is None:
        return {
            "metric": name,
            "category": category,
            "unit": unit,
            "baseline": baseline,
            "current": current,
            "delta": None,
            "delta_pct": None,
            "status": "unavailable",
        }

    b_val = float(baseline)
    c_val = float(current)
    delta = round(c_val - b_val, 3)
    delta_pct = round(((c_val - b_val) / abs(b_val)) * 100.0, 2) if b_val != 0 else (0.0 if c_val == 0 else None)

    regressed = False
    improved = False
    if category == "latency":
        max_pct = float(thresholds.get("max_latency_regression_pct", DEFAULT_THRESHOLDS["max_latency_regression_pct"]))
        if delta > 0 and (delta_pct is None or delta_pct > max_pct):
            regressed = True
        elif delta < 0:
            improved = True
    elif category == "rss":
        max_pct = float(thresholds.get("max_rss_regression_pct", DEFAULT_THRESHOLDS["max_rss_regression_pct"]))
        max_mb = float(thresholds.get("max_rss_regression_mb", DEFAULT_THRESHOLDS["max_rss_regression_mb"]))
        if delta > max_mb and (delta_pct is None or delta_pct > max_pct):
            regressed = True
        elif delta < 0:
            improved = True
    elif category == "fd":
        max_fd = int(thresholds.get("max_fd_regression", DEFAULT_THRESHOLDS["max_fd_regression"]))
        if delta > max_fd:
            regressed = True
        elif delta < 0:
            improved = True
    elif category == "blur_delta":
        max_blur = float(thresholds.get("max_blur_delta_ms", DEFAULT_THRESHOLDS["max_blur_delta_ms"]))
        if abs(c_val) > max_blur and delta > 0:
            regressed = True
        elif delta < 0:
            improved = True
    elif category == "power":
        max_pwr = float(thresholds.get("max_power_regression_pct", DEFAULT_THRESHOLDS["max_power_regression_pct"]))
        if delta > 0 and (delta_pct is None or delta_pct > max_pwr):
            regressed = True
        elif delta < 0:
            improved = True

    status = "regressed" if regressed else ("improved" if improved else "ok")
    return {
        "metric": name,
        "category": category,
        "unit": unit,
        "baseline": baseline,
        "current": current,
        "delta": delta,
        "delta_pct": delta_pct,
        "status": status,
    }


def compare_benchmarks(
    current_doc: dict[str, Any],
    baseline_doc: dict[str, Any],
    *,
    thresholds: dict[str, float | int] | None = None,
    allow_host_mismatch: bool = False,
) -> dict[str, Any]:
    """Diff current benchmark document against a baseline and enforce host/threshold gates."""
    eff_thresholds = dict(DEFAULT_THRESHOLDS)
    if isinstance(baseline_doc.get("thresholds"), dict):
        eff_thresholds.update(baseline_doc["thresholds"])
    if thresholds:
        eff_thresholds.update({k: v for k, v in thresholds.items() if v is not None})

    schema_errors = {
        "current": validate_benchmark_document(current_doc),
        "baseline": validate_benchmark_document(baseline_doc),
    }

    host_compat = check_host_compatibility(
        current_doc.get("host") or {},
        baseline_doc.get("host") or {},
        baseline_is_template=bool(baseline_doc.get("template")),
    )

    cur_m = current_doc.get("metrics") or {}
    base_m = baseline_doc.get("metrics") or {}
    diffs: list[dict[str, Any]] = []

    # 1. RPC Scenarios
    cur_scen = cur_m.get("scenarios") or {}
    base_scen = base_m.get("scenarios") or {}
    for name in sorted(set(cur_scen) & set(base_scen)):
        for field in ("p50_ms", "p95_ms", "p99_ms"):
            diffs.append(_eval_metric(f"scenarios.{name}.{field}", "latency", "ms", base_scen[name].get(field), cur_scen[name].get(field), eff_thresholds))

    # 2. Cold start
    cur_cs = cur_m.get("cold_start") or {}
    base_cs = base_m.get("cold_start") or {}
    if cur_cs or base_cs:
        for field in ("verify_ready_ms", "first_composited_frame_ms", "engine_first_frame_ms"):
            if field in cur_cs or field in base_cs:
                diffs.append(_eval_metric(f"cold_start.{field}", "latency", "ms", base_cs.get(field), cur_cs.get(field), eff_thresholds))

    # 3. GUI routes
    cur_routes = cur_m.get("gui_routes") or {}
    base_routes = base_m.get("gui_routes") or {}
    if cur_routes or base_routes:
        for field in ("command_group_p50_ms", "command_group_p95_ms", "command_group_p99_ms"):
            diffs.append(_eval_metric(f"gui_routes.{field}", "latency", "ms", base_routes.get(field), cur_routes.get(field), eff_thresholds))
        diffs.append(_eval_metric("gui_routes.rss_delta_mb", "rss", "MB", base_routes.get("rss_delta_mb"), cur_routes.get("rss_delta_mb"), eff_thresholds))

    # 4. Playback fixtures
    cur_pb = cur_m.get("playback") or {}
    base_pb = base_m.get("playback") or {}
    for fixture in sorted(set(cur_pb) & set(base_pb)):
        for field in ("p50_frame_ms", "p95_frame_ms", "p99_frame_ms"):
            diffs.append(_eval_metric(f"playback.{fixture}.{field}", "latency", "ms", base_pb[fixture].get(field), cur_pb[fixture].get(field), eff_thresholds))
        diffs.append(_eval_metric(f"playback.{fixture}.rss_peak_mb", "rss", "MB", base_pb[fixture].get("rss_peak_mb"), cur_pb[fixture].get("rss_peak_mb"), eff_thresholds))

    # 5. Blur A/B
    cur_blur = cur_m.get("blur_ab") or {}
    base_blur = base_m.get("blur_ab") or {}
    if cur_blur or base_blur:
        for field in ("delta_p50_ms", "delta_p95_ms", "delta_p99_ms"):
            diffs.append(_eval_metric(f"blur_ab.{field}", "blur_delta", "ms", base_blur.get(field), cur_blur.get(field), eff_thresholds))

    # 6. Soak (RSS, PSS, FDs)
    cur_soak = cur_m.get("soak") or {}
    base_soak = base_m.get("soak") or {}
    if cur_soak or base_soak:
        for field in ("rss_peak_mb", "rss_end_mb", "rss_delta_mb", "pss_peak_mb", "pss_end_mb", "pss_delta_mb"):
            if field in cur_soak or field in base_soak:
                diffs.append(_eval_metric(f"soak.{field}", "rss", "MB", base_soak.get(field), cur_soak.get(field), eff_thresholds))
        for field in ("fd_peak", "fd_end", "fd_delta"):
            if field in cur_soak or field in base_soak:
                diffs.append(_eval_metric(f"soak.{field}", "fd", "fds", base_soak.get(field), cur_soak.get(field), eff_thresholds))

    # 7. Power (RAPL & power_supply)
    cur_pwr = (cur_m.get("power") or {}).get("phases") or {}
    base_pwr = (base_m.get("power") or {}).get("phases") or {}
    for phase in sorted(set(cur_pwr) & set(base_pwr)):
        for field in ("rapl_avg_watts", "power_supply_avg_watts"):
            if field in cur_pwr[phase] or field in base_pwr[phase]:
                diffs.append(_eval_metric(f"power.{phase}.{field}", "power", "W", base_pwr[phase].get(field), cur_pwr[phase].get(field), eff_thresholds))
        if "rss_peak_mb" in cur_pwr[phase] or "rss_peak_mb" in base_pwr[phase]:
            diffs.append(_eval_metric(f"power.{phase}.rss_peak_mb", "rss", "MB", base_pwr[phase].get("rss_peak_mb"), cur_pwr[phase].get("rss_peak_mb"), eff_thresholds))
        if "fd_peak" in cur_pwr[phase] or "fd_peak" in base_pwr[phase]:
            diffs.append(_eval_metric(f"power.{phase}.fd_peak", "fd", "fds", base_pwr[phase].get("fd_peak"), cur_pwr[phase].get("fd_peak"), eff_thresholds))

    # 8. mpv comparison entries
    cur_cmp = {
        f"{e.get('clip')}:{e.get('player')}:{e.get('mode')}": e
        for e in ((cur_m.get("mpv_comparison") or {}).get("entries") or [])
        if isinstance(e, dict) and e.get("clip") and e.get("player")
    }
    base_cmp = {
        f"{e.get('clip')}:{e.get('player')}:{e.get('mode')}": e
        for e in ((base_m.get("mpv_comparison") or {}).get("entries") or [])
        if isinstance(e, dict) and e.get("clip") and e.get("player")
    }
    for key in sorted(set(cur_cmp) & set(base_cmp)):
        for field in ("cold_start_ms", "first_frame_ms", "p50_frame_ms", "p99_frame_ms"):
            if field in cur_cmp[key] or field in base_cmp[key]:
                diffs.append(_eval_metric(f"mpv_comparison.{key}.{field}", "latency", "ms", base_cmp[key].get(field), cur_cmp[key].get(field), eff_thresholds))
        for field in ("rss_peak_mb", "pss_peak_mb"):
            if field in cur_cmp[key] or field in base_cmp[key]:
                diffs.append(_eval_metric(f"mpv_comparison.{key}.{field}", "rss", "MB", base_cmp[key].get(field), cur_cmp[key].get(field), eff_thresholds))
        if "rapl_avg_watts" in cur_cmp[key] or "rapl_avg_watts" in base_cmp[key]:
            diffs.append(_eval_metric(f"mpv_comparison.{key}.rapl_avg_watts", "power", "W", base_cmp[key].get("rapl_avg_watts"), cur_cmp[key].get("rapl_avg_watts"), eff_thresholds))

    regressions = [d for d in diffs if d["status"] == "regressed"]
    if not host_compat["compatible"] and not allow_host_mismatch:
        gating_refused = True
        gating_status = "refused_host_mismatch"
        passed = False
        exit_code = 2
    else:
        gating_refused = False
        passed = len(regressions) == 0
        if not host_compat["compatible"] and allow_host_mismatch:
            gating_status = "evaluated_with_override" if passed else "regressed_with_override"
        else:
            gating_status = "passed" if passed else "regressed"
        exit_code = 0 if passed else 1

    return {
        "schema_version": SCHEMA_VERSION,
        "schema_errors": schema_errors,
        "host_compatibility": host_compat,
        "allow_host_mismatch": bool(allow_host_mismatch),
        "gating_refused": gating_refused,
        "gating_status": gating_status,
        "passed": passed,
        "exit_code": exit_code,
        "thresholds": eff_thresholds,
        "regression_count": len(regressions),
        "regressions": regressions,
        "diffs": diffs,
    }


def _fmt_num(val: Any, unit: str = "") -> str:
    if val is None:
        return "unavailable"
    suffix = f" {unit}" if unit else ""
    return f"{val}{suffix}"


def format_comparison_text(comparison: dict[str, Any]) -> str:
    lines = ["=== Benchmark Baseline Comparison ==="]
    compat = comparison.get("host_compatibility") or {}
    lines.append(f"Gating Status: {comparison.get('gating_status')} (passed={comparison.get('passed')}, exit_code={comparison.get('exit_code')})")
    lines.append(f"Certification Eligible: {compat.get('certification_eligible', False)}")
    for warn in compat.get("warnings") or []:
        lines.append(f"WARNING: {warn}")
    for mismatch in compat.get("mismatches") or []:
        lines.append(f"  - host.{mismatch['field']}: baseline={mismatch['baseline']!r} vs current={mismatch['current']!r}")
    diffs = comparison.get("diffs") or []
    if diffs:
        lines.append("")
        lines.append(f"{'Metric':42} {'Baseline':>14} {'Current':>14} {'Delta':>14} {'Delta%':>9} {'Status':>11}")
        lines.append("-" * 110)
        for d in diffs:
            pct = f"{d['delta_pct']:+.2f}%" if d.get("delta_pct") is not None else "n/a"
            delta_str = f"{d['delta']:+.3f}" if d.get("delta") is not None else "n/a"
            lines.append(
                f"{d['metric']:42} {_fmt_num(d['baseline']):>14} {_fmt_num(d['current']):>14} "
                f"{delta_str:>14} {pct:>9} {d['status']:>11}"
            )
    else:
        lines.append("No overlapping numeric metrics found between current run and baseline.")
    return "\n".join(lines)


def format_comparison_markdown(comparison: dict[str, Any]) -> str:
    compat = comparison.get("host_compatibility") or {}
    lines = [
        "#### Baseline Comparison",
        "",
        f"- **Gating Status**: `{comparison.get('gating_status')}` (`passed={comparison.get('passed')}`)",
        f"- **Host Compatible**: `{compat.get('compatible')}` | **Certification Eligible**: `{compat.get('certification_eligible')}`",
    ]
    for warn in compat.get("warnings") or []:
        lines.append(f"- **Warning**: {warn}")
    diffs = comparison.get("diffs") or []
    if diffs:
        lines.extend([
            "",
            "| Metric | Baseline | Current | Delta | Delta % | Status |",
            "|---|---:|---:|---:|---:|---|",
        ])
        for d in diffs:
            pct = f"{d['delta_pct']:+.2f}%" if d.get("delta_pct") is not None else "n/a"
            delta_str = f"{d['delta']:+.3f}" if d.get("delta") is not None else "n/a"
            lines.append(
                f"| `{d['metric']}` | {_fmt_num(d['baseline'], d.get('unit', ''))} | "
                f"{_fmt_num(d['current'], d.get('unit', ''))} | {delta_str} | {pct} | `{d['status']}` |"
            )
    lines.append("")
    return "\n".join(lines)
