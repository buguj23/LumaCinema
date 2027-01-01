#!/usr/bin/env python3
"""Separated verification assertions for LumaCinema's native Vulkan HDR HIL probe.

Splits the native HDR HIL check (Issue #29) into four distinct, honest assertions:
  1. software-fallback    — CPU software decode path (`cpuDecode=true`, `videoDecoder.mode == "software"`).
  2. vaapi-dmabuf         — VA-API DMA-BUF zero-copy hardware positive decode path
                            (`cpuDecode=false`, `videoDecoder.mode == "vaapi_dmabuf"`,
                            `zeroCopy=true`, `videoDecoder.zeroCopy=true`, `videoDecoder.vaapiActive=true`).
  3. output-color-space   — Native SDR output contract (`outputColorSpace == "rec709_bt1886_100nits_sdr"`).
  4. physical-hdr-scanout — Physical HDR scanout status, strictly honest (`unverified`) when
                            `physicalHdrActive` is false or absent, failing when required and
                            unverified or when telemetry contradicts SDR output.
"""

from __future__ import annotations

from typing import Any, Sequence

EXPECTED_SDR_OUTPUT_COLOR_SPACE = "rec709_bt1886_100nits_sdr"

NATIVE_HDR_MODE_SOFTWARE_FALLBACK = "software-fallback"
NATIVE_HDR_MODE_VAAPI_DMABUF = "vaapi-dmabuf"
NATIVE_HDR_MODE_OUTPUT_COLOR_SPACE = "output-color-space"
NATIVE_HDR_MODE_PHYSICAL_HDR_SCANOUT = "physical-hdr-scanout"

VALID_NATIVE_HDR_MODES = (
    NATIVE_HDR_MODE_SOFTWARE_FALLBACK,
    NATIVE_HDR_MODE_VAAPI_DMABUF,
    NATIVE_HDR_MODE_OUTPUT_COLOR_SPACE,
    NATIVE_HDR_MODE_PHYSICAL_HDR_SCANOUT,
)

DEFAULT_NATIVE_HDR_MODES = (
    NATIVE_HDR_MODE_SOFTWARE_FALLBACK,
    NATIVE_HDR_MODE_OUTPUT_COLOR_SPACE,
)

CONFLICTING_MODE_PAIRS = (
    (
        NATIVE_HDR_MODE_SOFTWARE_FALLBACK,
        NATIVE_HDR_MODE_VAAPI_DMABUF,
        "cannot require both software-fallback and vaapi-dmabuf in a single playback probe",
    ),
    (
        NATIVE_HDR_MODE_OUTPUT_COLOR_SPACE,
        NATIVE_HDR_MODE_PHYSICAL_HDR_SCANOUT,
        "cannot require both SDR output-color-space (rec709_bt1886_100nits_sdr) and physical-hdr-scanout simultaneously",
    ),
)


def _report_section(report: dict[str, Any], key: str) -> dict[str, Any]:
    value = report.get(key)
    return value if isinstance(value, dict) else {}


def parse_native_hdr_modes(raw: str | Sequence[str] | None) -> list[str]:
    """Parse and validate native HDR verification mode(s)."""
    if raw is None:
        return list(DEFAULT_NATIVE_HDR_MODES)

    if isinstance(raw, str):
        stripped = raw.strip()
        if not stripped:
            return list(DEFAULT_NATIVE_HDR_MODES)
        tokens = [part.strip() for part in stripped.split(",")]
    else:
        tokens = [str(part).strip() for part in raw]
        if not tokens:
            return list(DEFAULT_NATIVE_HDR_MODES)

    modes: list[str] = []
    seen: set[str] = set()
    for token in tokens:
        if not token:
            raise ValueError(
                "Empty mode in --native-hdr-mode; expected one or more of: "
                + ", ".join(VALID_NATIVE_HDR_MODES)
            )
        if token not in VALID_NATIVE_HDR_MODES:
            raise ValueError(
                f"Unknown native HDR mode '{token}'; expected one or more of: "
                + ", ".join(VALID_NATIVE_HDR_MODES)
            )
        if token not in seen:
            seen.add(token)
            modes.append(token)

    for mode_a, mode_b, reason in CONFLICTING_MODE_PAIRS:
        if mode_a in seen and mode_b in seen:
            raise ValueError(f"Conflicting native HDR modes ({mode_a}, {mode_b}): {reason}")

    return modes


def evaluate_software_fallback(
    playback: dict[str, Any],
    decoder: dict[str, Any],
    *,
    required: bool,
) -> dict[str, Any]:
    """Evaluate the CPU software-fallback decode assertion."""
    cpu_decode = playback.get("cpuDecode")
    zero_copy = playback.get("zeroCopy")
    decoder_mode = decoder.get("mode")
    decoder_name = decoder.get("name")
    decoder_zero_copy = decoder.get("zeroCopy")
    vaapi_active = decoder.get("vaapiActive")
    hw_configs = decoder.get("hardwareConfigs")

    verified = (
        cpu_decode is True
        and decoder_mode == "software"
        and zero_copy is not True
        and decoder_zero_copy is not True
        and vaapi_active is not True
        and isinstance(decoder_name, str)
        and bool(decoder_name)
        and isinstance(hw_configs, list)
    )
    passed = verified if required else True
    if verified:
        status = "passed"
        detail = f"Software fallback decode confirmed (cpuDecode=true, mode=software, decoder={decoder_name})."
    else:
        status = "failed" if required else "not_active"
        detail = (
            "Software fallback decode not active "
            f"(cpuDecode={cpu_decode!r}, mode={decoder_mode!r}, zeroCopy={zero_copy!r}, vaapiActive={vaapi_active!r})."
        )

    return {
        "mode": NATIVE_HDR_MODE_SOFTWARE_FALLBACK,
        "required": required,
        "verified": verified,
        "passed": passed,
        "status": status,
        "observed": {
            "cpuDecode": cpu_decode,
            "decoderMode": decoder_mode,
            "decoderName": decoder_name,
            "zeroCopy": zero_copy,
            "decoderZeroCopy": decoder_zero_copy,
            "vaapiActive": vaapi_active,
        },
        "detail": detail,
    }


def evaluate_vaapi_dmabuf_hardware(
    playback: dict[str, Any],
    decoder: dict[str, Any],
    *,
    required: bool,
) -> dict[str, Any]:
    """Evaluate the VA-API DMA-BUF hardware positive decode assertion."""
    cpu_decode = playback.get("cpuDecode")
    zero_copy = playback.get("zeroCopy")
    decoder_mode = decoder.get("mode")
    decoder_name = decoder.get("name")
    decoder_zero_copy = decoder.get("zeroCopy")
    vaapi_active = decoder.get("vaapiActive")
    hw_configs = decoder.get("hardwareConfigs")
    fallback_reason = decoder.get("fallbackReason")

    verified = (
        cpu_decode is False
        and decoder_mode == "vaapi_dmabuf"
        and zero_copy is True
        and decoder_zero_copy is True
        and vaapi_active is True
        and isinstance(decoder_name, str)
        and bool(decoder_name)
        and isinstance(hw_configs, list)
    )
    passed = verified if required else True
    if verified:
        status = "passed"
        detail = f"VA-API DMA-BUF zero-copy hardware decode confirmed (cpuDecode=false, mode=vaapi_dmabuf, decoder={decoder_name})."
    else:
        status = "failed" if required else "unverified"
        reason_suffix = f", fallbackReason={fallback_reason!r}" if fallback_reason else ""
        detail = (
            "VA-API DMA-BUF hardware zero-copy decode not verified "
            f"(cpuDecode={cpu_decode!r}, mode={decoder_mode!r}, zeroCopy={zero_copy!r}, "
            f"decoderZeroCopy={decoder_zero_copy!r}, vaapiActive={vaapi_active!r}{reason_suffix})."
        )

    return {
        "mode": NATIVE_HDR_MODE_VAAPI_DMABUF,
        "required": required,
        "verified": verified,
        "passed": passed,
        "status": status,
        "observed": {
            "cpuDecode": cpu_decode,
            "decoderMode": decoder_mode,
            "decoderName": decoder_name,
            "zeroCopy": zero_copy,
            "decoderZeroCopy": decoder_zero_copy,
            "vaapiActive": vaapi_active,
            "fallbackReason": fallback_reason,
        },
        "detail": detail,
    }


def evaluate_output_color_space(
    playback: dict[str, Any],
    *,
    required: bool,
) -> dict[str, Any]:
    """Evaluate the native Rec.709 / BT.1886 / 100 nits SDR output color space assertion."""
    output_color_space = playback.get("outputColorSpace")
    verified = output_color_space == EXPECTED_SDR_OUTPUT_COLOR_SPACE
    passed = verified if required else True
    if verified:
        status = "passed"
        detail = f"Native SDR output color space confirmed ({EXPECTED_SDR_OUTPUT_COLOR_SPACE})."
    else:
        status = "failed" if required else "observed"
        detail = (
            f"Output color space is {output_color_space!r} "
            f"(expected {EXPECTED_SDR_OUTPUT_COLOR_SPACE!r} for native SDR output)."
        )

    return {
        "mode": NATIVE_HDR_MODE_OUTPUT_COLOR_SPACE,
        "required": required,
        "expected": EXPECTED_SDR_OUTPUT_COLOR_SPACE,
        "verified": verified,
        "passed": passed,
        "status": status,
        "observed": {
            "outputColorSpace": output_color_space,
        },
        "detail": detail,
    }


def evaluate_physical_hdr_scanout(
    playback: dict[str, Any],
    *,
    required: bool,
) -> dict[str, Any]:
    """Evaluate physical HDR scanout honestly without fabricating unverified host capabilities."""
    physical_hdr_active = playback.get("physicalHdrActive")
    output_color_space = playback.get("outputColorSpace")

    contradictory = (physical_hdr_active is True) and (
        output_color_space == EXPECTED_SDR_OUTPUT_COLOR_SPACE
        or not isinstance(output_color_space, str)
        or not output_color_space
    )
    verified = (physical_hdr_active is True) and not contradictory

    if contradictory:
        status = "failed"
        passed = False
        detail = (
            "Contradictory telemetry: physicalHdrActive=true while "
            f"outputColorSpace={output_color_space!r} is SDR or missing."
        )
    elif verified:
        status = "verified"
        passed = True
        detail = f"Physical HDR scanout reported active (physicalHdrActive=true, outputColorSpace={output_color_space})."
    else:
        status = "unverified"
        passed = not required
        if physical_hdr_active is False:
            detail = (
                "Physical HDR scanout is not verified on this host/compositor "
                "(physicalHdrActive=false)."
            )
        else:
            detail = (
                "Physical HDR scanout telemetry missing "
                f"(physicalHdrActive={physical_hdr_active!r}); scanout remains unverified."
            )

    return {
        "mode": NATIVE_HDR_MODE_PHYSICAL_HDR_SCANOUT,
        "required": required,
        "verified": verified,
        "passed": passed,
        "status": status,
        "observed": {
            "physicalHdrActive": physical_hdr_active,
            "outputColorSpace": output_color_space,
        },
        "detail": detail,
    }


def evaluate_native_hdr_probe(
    probe: dict[str, Any],
    pipeline: dict[str, Any],
    *,
    input_kind: str,
    modes: str | Sequence[str] | None = None,
) -> dict[str, Any]:
    """Evaluate a native Vulkan HDR probe with all four verification checks separated."""
    active_modes = parse_native_hdr_modes(modes)
    mode_set = set(active_modes)

    video = _report_section(pipeline, "video")
    engine = _report_section(video, "nativeEngine")
    details = _report_section(engine, "details")
    render_settings = _report_section(engine, "renderSettings")
    playback = _report_section(engine, "playback")
    decoder = _report_section(playback, "videoDecoder")
    source_color = _report_section(playback, "sourceColor")
    frame_color = _report_section(render_settings, "sceneGraphFrameColor")
    bit_depth = video.get("bitDepth")
    frames = playback.get("presentedFrames")

    base_checks = {
        "player completed with valid diagnostics": (
            probe.get("exitCode") == 0
            and not probe.get("timedOut")
            and pipeline.get("schemaVersion") == 1
        ),
        "HDR source detected": (
            video.get("hdrFormat") == "HDR10"
            and type(bit_depth) is int
            and bit_depth >= 10
            and source_color.get("primaries") == "bt2020"
            and source_color.get("transfer") == "smpte2084"
        ),
        "presented frame has BT.2020 PQ labels": (
            frame_color.get("primaries") == "bt2020"
            and frame_color.get("transfer") == "smpte2084"
            and frame_color.get("matrix") == "bt2020nc"
        ),
        "native Vulkan engine presented without fallback": (
            video.get("engine") == "libplacebo_native"
            and engine.get("active") is True
            and engine.get("selected") is True
            and details.get("backend") == "libplacebo_vulkan"
            and engine.get("fallbackReason") == ""
            and render_settings.get("sceneGraphEngine") == "libplacebo_native"
            and video.get("interopSyncMode") == "shared_vulkan_queue"
            and type(frames) is int
            and frames > 0
        ),
        "hardware GPU confirmed": (
            details.get("hardwareDevice") is True
            and details.get("softwareDevice") is False
        ),
    }

    checks = {
        "softwareFallback": evaluate_software_fallback(
            playback,
            decoder,
            required=(NATIVE_HDR_MODE_SOFTWARE_FALLBACK in mode_set),
        ),
        "vaapiDmabufHardware": evaluate_vaapi_dmabuf_hardware(
            playback,
            decoder,
            required=(NATIVE_HDR_MODE_VAAPI_DMABUF in mode_set),
        ),
        "outputColorSpace": evaluate_output_color_space(
            playback,
            required=(NATIVE_HDR_MODE_OUTPUT_COLOR_SPACE in mode_set),
        ),
        "physicalHdrScanout": evaluate_physical_hdr_scanout(
            playback,
            required=(NATIVE_HDR_MODE_PHYSICAL_HDR_SCANOUT in mode_set),
        ),
    }

    failures = [name for name, ok in base_checks.items() if not ok]
    check_failure_labels = {
        "softwareFallback": "software fallback decode not confirmed",
        "vaapiDmabufHardware": "VA-API DMA-BUF hardware decode not confirmed",
        "outputColorSpace": f"output color space is not {EXPECTED_SDR_OUTPUT_COLOR_SPACE}",
        "physicalHdrScanout": "physical HDR scanout not verified",
    }
    for key, label in check_failure_labels.items():
        if not checks[key]["passed"]:
            if key == "physicalHdrScanout" and checks[key]["status"] == "failed":
                failures.append("physical HDR scanout telemetry contradicts SDR output")
            else:
                failures.append(label)

    return {
        "passed": len(failures) == 0,
        "modes": active_modes,
        "inputKind": input_kind,
        "failures": failures,
        "baseChecks": base_checks,
        "checks": checks,
        "probe": probe,
        "sourceHdrFormat": video.get("hdrFormat"),
        "sourceBitDepth": bit_depth,
        "sourceColor": source_color,
        "sceneGraphFrameColor": frame_color,
        "engine": video.get("engine"),
        "sceneGraphEngine": render_settings.get("sceneGraphEngine"),
        "interopSyncMode": video.get("interopSyncMode"),
        "deviceName": details.get("deviceName"),
        "deviceUuid": details.get("deviceUuid"),
        "hardwareDevice": details.get("hardwareDevice"),
        "softwareDevice": details.get("softwareDevice"),
        "presentedFrames": frames,
        "fallbackReason": engine.get("fallbackReason"),
        "cpuDecode": playback.get("cpuDecode"),
        "zeroCopy": playback.get("zeroCopy"),
        "videoDecoder": decoder,
        "outputColorSpace": playback.get("outputColorSpace"),
        "physicalHdrActive": playback.get("physicalHdrActive"),
    }


def build_missing_media_result(
    input_kind: str,
    modes: str | Sequence[str] | None = None,
) -> dict[str, Any]:
    """Build a consistent failure payload when the requested HDR media file is unavailable."""
    active_modes = parse_native_hdr_modes(modes)
    return {
        "passed": False,
        "modes": active_modes,
        "inputKind": input_kind,
        "failures": ["HDR media unavailable"],
        "baseChecks": {},
        "checks": {},
    }


def _fmt(val: Any) -> str:
    if val is None or val == "":
        return "n/a"
    if isinstance(val, bool):
        return "true" if val else "false"
    return str(val)


def format_native_hdr_markdown(native_hdr: dict[str, Any]) -> list[str]:
    """Render the native HDR section for hil_scorecard.md."""
    modes = native_hdr.get("modes") or []
    lines = [
        "#### Experimental Vulkan Engine and HDR Source Playback",
        "",
        f"- **Passed**: {_fmt(native_hdr.get('passed'))}",
        f"- **Verification modes**: `{', '.join(modes) if modes else 'n/a'}`",
        f"- **Input**: {_fmt(native_hdr.get('inputKind'))}",
        f"- **Device**: {_fmt(native_hdr.get('deviceName'))}",
        f"- **Hardware GPU**: {_fmt(native_hdr.get('hardwareDevice'))}",
        f"- **Interop synchronization**: {_fmt(native_hdr.get('interopSyncMode'))}",
        f"- **Presented frames**: {_fmt(native_hdr.get('presentedFrames'))}",
        f"- **Output color space**: {_fmt(native_hdr.get('outputColorSpace'))}",
        f"- **Physical HDR active**: {_fmt(native_hdr.get('physicalHdrActive'))}",
    ]
    checks = native_hdr.get("checks")
    if isinstance(checks, dict) and checks:
        lines.extend([
            "",
            "| Check | Mode | Required | Verified | Status | Detail |",
            "|---|---|---|---|---|---|",
        ])
        for key in ("softwareFallback", "vaapiDmabufHardware", "outputColorSpace", "physicalHdrScanout"):
            entry = checks.get(key)
            if not isinstance(entry, dict):
                continue
            lines.append(
                f"| `{key}` | `{_fmt(entry.get('mode'))}` | `{_fmt(entry.get('required'))}` | "
                f"`{_fmt(entry.get('verified'))}` | `{_fmt(entry.get('status'))}` | {_fmt(entry.get('detail'))} |"
            )
        lines.append("")
    lines.extend(f"- Failed check: {check}" for check in (native_hdr.get("failures") or []))
    lines.append("")
    return lines
