#!/usr/bin/env python3
"""Deterministic, cached synthetic FFmpeg media fixture generator for LumaCinema CI & HIL.

Generates 6 lightweight media files (total < 1.6 MiB) without committing binary blobs to Git:
  1. h264_sdr_720p30.mkv      - BT.709 SDR video + 48 kHz audio + embedded SRT subtitle
  2. hevc_hdr10_10bit.mkv     - 10-bit BT.2020 ST.2084 PQ HDR10 with mastering-display metadata
  3. av1_10bit_360p.mkv       - 10-bit AV1 stream for capability probe & fallback verification
  4. flac_192k_24bit.flac     - 192 kHz / 24-bit lossless FLAC for Hi-Res PipeWire/ALSA probe
  5. corrupt_stream.mkv       - Intentionally malformed Matroska container for crash/hang safety
  6. upscale_orient_320x180.mkv - 320x180 BT.709 YUV420P split-band orientation clip (>1.3x upscale trigger)

Zero external Python dependencies (stdlib only). Automatically adapts to distros shipping
restricted FFmpeg builds (e.g. Fedora `ffmpeg-free`) while recording actual codecs in
`manifest.json`.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

GENERATOR_VERSION = 2

UPSCALE_ENCODER_CANDIDATES = (
    "libx264",
    "libopenh264",
    "libvpx-vp9",
    "mpeg4",
    "ffv1",
    "rawvideo",
)

FIXTURE_SPECS = (
    "h264_sdr_720p30.mkv",
    "hevc_hdr10_10bit.mkv",
    "av1_10bit_360p.mkv",
    "flac_192k_24bit.flac",
    "corrupt_stream.mkv",
    "upscale_orient_320x180.mkv",
)


def detect_ffmpeg_encoders(ffmpeg_bin: str = "ffmpeg") -> set[str]:
    proc = subprocess.run(
        [ffmpeg_bin, "-hide_banner", "-encoders"],
        check=True,
        capture_output=True,
        text=True,
    )
    encoders: set[str] = set()
    for line in proc.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) >= 2 and len(parts[0]) == 6 and parts[0][0] in ("V", "A", "S"):
            encoders.add(parts[1])
    return encoders


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run_ffmpeg(args: list[str], ffmpeg_bin: str = "ffmpeg") -> None:
    cmd = [ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error", *args]
    proc = subprocess.run(cmd, capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=120)
    if proc.returncode != 0:
        raise RuntimeError(f"ffmpeg failed ({proc.returncode}): {' '.join(cmd)}\n{proc.stderr.strip()}")


def ffprobe_json(path: Path, ffprobe_bin: str = "ffprobe") -> dict:
    proc = subprocess.run(
        [
            ffprobe_bin,
            "-v",
            "error",
            "-show_format",
            "-show_streams",
            "-of",
            "json",
            str(path),
        ],
        capture_output=True,
        text=True,
        timeout=30,
    )
    if proc.returncode != 0:
        return {"error": proc.stderr.strip(), "streams": [], "format": {}}
    return json.loads(proc.stdout)


def _pick_encoder(available: set[str], candidates: tuple[str, ...]) -> str:
    for enc in candidates:
        if enc in available:
            return enc
    raise RuntimeError(f"None of the required FFmpeg encoders are available: {', '.join(candidates)}")


def pick_upscale_encoder(available: set[str]) -> str:
    """Select an available video encoder for the 320x180 upscale clip, with patent-free fallbacks."""
    return _pick_encoder(available, UPSCALE_ENCODER_CANDIDATES)


def generate_all(
    out_dir: Path,
    *,
    force: bool = False,
    ffmpeg_bin: str = "ffmpeg",
    ffprobe_bin: str = "ffprobe",
) -> dict:
    out_dir = out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    manifest_path = out_dir / "manifest.json"

    if not force and manifest_path.is_file():
        try:
            existing = json.loads(manifest_path.read_text(encoding="utf-8"))
            if existing.get("generatorVersion") == GENERATOR_VERSION:
                files = existing.get("files", {})
                if all(
                    name in files
                    and (out_dir / name).is_file()
                    and (out_dir / name).stat().st_size == files[name].get("sizeBytes")
                    for name in FIXTURE_SPECS
                ):
                    return existing
        except (OSError, json.JSONDecodeError, KeyError):
            pass

    encoders = detect_ffmpeg_encoders(ffmpeg_bin)
    audio_lossy = _pick_encoder(encoders, ("aac", "libopus", "opus", "flac"))
    sub_enc = "srt" if "srt" in encoders or "subrip" in encoders else "ass"

    files_meta: dict[str, dict] = {}

    with tempfile.TemporaryDirectory(prefix="luma_fix_tmp_") as tmp_s:
        tmp = Path(tmp_s)
        srt_file = tmp / "sub.srt"
        srt_file.write_text(
            "1\n00:00:00,100 --> 00:00:02,800\nLumaCinema Headless Verification Subtitle\n",
            encoding="utf-8",
        )

        # 1. H.264 SDR 720p30 + audio + SRT subtitle
        h264_path = out_dir / "h264_sdr_720p30.mkv"
        h264_enc = _pick_encoder(encoders, ("libx264", "libopenh264", "libvpx-vp9", "mpeg2video"))
        h264_vargs: list[str] = ["-c:v", h264_enc, "-pix_fmt", "yuv420p"]
        if h264_enc == "libx264":
            h264_vargs += ["-preset", "ultrafast", "-crf", "26", "-g", "30"]
        elif h264_enc == "libvpx-vp9":
            h264_vargs += ["-deadline", "realtime", "-cpu-used", "8"]
        run_ffmpeg(
            [
                "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30:duration=3",
                "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=3",
                "-i", str(srt_file),
                "-map", "0:v", "-map", "1:a", "-map", "2:s",
                *h264_vargs,
                "-color_primaries", "bt709",
                "-color_trc", "bt709",
                "-colorspace", "bt709",
                "-c:a", audio_lossy, "-ac", "2",
                "-c:s", sub_enc,
                str(h264_path),
            ],
            ffmpeg_bin=ffmpeg_bin,
        )
        files_meta[h264_path.name] = {
            "path": str(h264_path),
            "profile": "video",
            "encoder": h264_enc,
            "expectedHdr": False,
            "sizeBytes": h264_path.stat().st_size,
            "sha256": sha256_file(h264_path),
        }

        # 2. HEVC 10-bit PQ HDR10 (BT.2020 + ST.2084 + mastering metadata)
        hdr_path = out_dir / "hevc_hdr10_10bit.mkv"
        hdr_enc = _pick_encoder(encoders, ("libx265", "libsvtav1", "libvpx-vp9"))
        hdr_vargs: list[str] = [
            "-c:v", hdr_enc,
            "-pix_fmt", "yuv420p10le",
            "-color_primaries", "bt2020",
            "-color_trc", "smpte2084",
            "-colorspace", "bt2020nc",
        ]
        if hdr_enc == "libx265":
            hdr_vargs += [
                "-preset", "ultrafast",
                "-x265-params",
                (
                    "log-level=error:hdr-opt=1:repeat-headers=1:"
                    "colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:"
                    "master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,50):"
                    "max-cll=1000,400"
                ),
            ]
        elif hdr_enc == "libsvtav1":
            hdr_vargs += [
                "-preset", "12",
                "-svtav1-params",
                "enable-hdr=1:color-primaries=9:transfer-characteristics=16:matrix-coefficients=9",
            ]
        elif hdr_enc == "libvpx-vp9":
            hdr_vargs += ["-profile:v", "2", "-deadline", "realtime", "-cpu-used", "8"]

        run_ffmpeg(
            [
                "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=24:duration=3",
                "-f", "lavfi", "-i", "sine=frequency=523.25:sample_rate=48000:duration=3",
                "-map", "0:v", "-map", "1:a",
                *hdr_vargs,
                "-c:a", audio_lossy, "-ac", "2",
                str(hdr_path),
            ],
            ffmpeg_bin=ffmpeg_bin,
        )
        files_meta[hdr_path.name] = {
            "path": str(hdr_path),
            "profile": "hdr",
            "encoder": hdr_enc,
            "expectedHdr": True,
            "sizeBytes": hdr_path.stat().st_size,
            "sha256": sha256_file(hdr_path),
        }

        # 3. AV1 10-bit 360p (fast synthetic stream for AV1 decode probe & Tier-4 fallback)
        av1_path = out_dir / "av1_10bit_360p.mkv"
        av1_enc = _pick_encoder(encoders, ("libsvtav1", "libaom-av1", "libvpx-vp9"))
        av1_vargs: list[str] = [
            "-c:v", av1_enc,
            "-pix_fmt", "yuv420p10le",
            "-color_primaries", "bt709",
            "-color_trc", "bt709",
            "-colorspace", "bt709",
        ]
        if av1_enc == "libsvtav1":
            av1_vargs += ["-preset", "12", "-crf", "40"]
        elif av1_enc == "libaom-av1":
            av1_vargs += ["-cpu-used", "8", "-usage", "realtime", "-crf", "40", "-b:v", "0"]
        elif av1_enc == "libvpx-vp9":
            av1_vargs += ["-profile:v", "2", "-deadline", "realtime", "-cpu-used", "8"]

        run_ffmpeg(
            [
                "-f", "lavfi", "-i", "smptebars=size=640x360:rate=24:duration=2",
                "-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo", "-t", "2",
                "-map", "0:v", "-map", "1:a",
                *av1_vargs,
                "-c:a", audio_lossy, "-ac", "2",
                str(av1_path),
            ],
            ffmpeg_bin=ffmpeg_bin,
        )
        files_meta[av1_path.name] = {
            "path": str(av1_path),
            "profile": "video",
            "encoder": av1_enc,
            "expectedHdr": False,
            "sizeBytes": av1_path.stat().st_size,
            "sha256": sha256_file(av1_path),
        }

        # 4. 192 kHz / 24-bit stereo lossless FLAC (audible dual-tone for LUFS / spectrum / rate probe)
        flac_path = out_dir / "flac_192k_24bit.flac"
        run_ffmpeg(
            [
                "-f", "lavfi",
                "-i", "aevalsrc=0.25*sin(2*PI*440*t)+0.15*sin(2*PI*880*t)|0.25*sin(2*PI*440*t)+0.15*sin(2*PI*660*t):s=192000:d=4",
                "-c:a", "flac",
                "-sample_fmt", "s32",
                "-bits_per_raw_sample", "24",
                str(flac_path),
            ],
            ffmpeg_bin=ffmpeg_bin,
        )
        files_meta[flac_path.name] = {
            "path": str(flac_path),
            "profile": "audio",
            "encoder": "flac",
            "expectedSampleRateHz": 192000,
            "expectedBitDepth": 24,
            "sizeBytes": flac_path.stat().st_size,
            "sha256": sha256_file(flac_path),
        }

        # 5. Intentionally malformed Matroska container (EBML magic + truncated invalid cluster)
        corrupt_path = out_dir / "corrupt_stream.mkv"
        ebml_magic = b"\x1a\x45\xdf\xa3\x9f\x42\x86\x81\x01\x42\xf7\x81\x01\x42\xf2\x81\x04"
        ebml_magic += b"\x42\xf3\x81\x08\x42\x82\x88matroska\x42\x87\x81\x04\x42\x85\x81\x02"
        corrupt_payload = ebml_magic + b"\x18\x53\x80\x67\xff" + (b"\xde\xad\xbe\xef" * 1024)
        corrupt_path.write_bytes(corrupt_payload)
        files_meta[corrupt_path.name] = {
            "path": str(corrupt_path),
            "profile": "corrupt",
            "encoder": "synthetic-corrupt",
            "expectedValid": False,
            "sizeBytes": corrupt_path.stat().st_size,
            "sha256": sha256_file(corrupt_path),
        }

        # 6. 320x180 BT.709 YUV420P split-band orientation clip for >=2x (>1.3x WHEN) neural shader regression.
        # Top half: warm bright (#dcc8a0, Y~0.79); bottom half: dark cool slate (#2c3e56, Y~0.24).
        upscale_path = out_dir / "upscale_orient_320x180.mkv"
        upscale_enc = pick_upscale_encoder(encoders)
        upscale_vargs: list[str] = ["-c:v", upscale_enc, "-pix_fmt", "yuv420p"]
        if upscale_enc == "libx264":
            upscale_vargs += ["-preset", "ultrafast", "-crf", "18", "-g", "24"]
        elif upscale_enc == "libvpx-vp9":
            upscale_vargs += ["-deadline", "realtime", "-cpu-used", "8"]
        elif upscale_enc == "mpeg4":
            upscale_vargs += ["-q:v", "4"]
        run_ffmpeg(
            [
                "-f", "lavfi", "-i", "color=c=#dcc8a0:size=320x90:rate=24:duration=6",
                "-f", "lavfi", "-i", "color=c=#2c3e56:size=320x90:rate=24:duration=6",
                "-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo", "-t", "6",
                "-filter_complex", "[0:v][1:v]vstack=inputs=2,format=yuv420p[v]",
                "-map", "[v]", "-map", "2:a",
                *upscale_vargs,
                "-color_primaries", "bt709",
                "-color_trc", "bt709",
                "-colorspace", "bt709",
                "-c:a", audio_lossy, "-ac", "2",
                str(upscale_path),
            ],
            ffmpeg_bin=ffmpeg_bin,
        )
        files_meta[upscale_path.name] = {
            "path": str(upscale_path),
            "profile": "upscale",
            "encoder": upscale_enc,
            "expectedHdr": False,
            "expectedWidth": 320,
            "expectedHeight": 180,
            "sizeBytes": upscale_path.stat().st_size,
            "sha256": sha256_file(upscale_path),
        }

    # Record ffprobe metadata for verification
    if shutil.which(ffprobe_bin):
        for name, meta in files_meta.items():
            if name == "corrupt_stream.mkv":
                continue
            probe = ffprobe_json(Path(meta["path"]), ffprobe_bin=ffprobe_bin)
            meta["streams"] = [
                {
                    "codec_type": s.get("codec_type"),
                    "codec_name": s.get("codec_name"),
                    "pix_fmt": s.get("pix_fmt"),
                    "width": s.get("width"),
                    "height": s.get("height"),
                    "color_primaries": s.get("color_primaries"),
                    "color_transfer": s.get("color_transfer"),
                    "sample_rate": s.get("sample_rate"),
                    "bits_per_raw_sample": s.get("bits_per_raw_sample"),
                }
                for s in probe.get("streams", [])
            ]

    manifest = {
        "generatorVersion": GENERATOR_VERSION,
        "outDir": str(out_dir),
        "files": files_meta,
    }
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def verify_manifest(manifest: dict, ffprobe_bin: str = "ffprobe") -> None:
    files = manifest.get("files", {})
    for name in FIXTURE_SPECS:
        assert name in files, f"Missing fixture entry: {name}"
        p = Path(files[name]["path"])
        assert p.is_file() and p.stat().st_size > 0, f"Fixture missing or empty: {p}"

    if not shutil.which(ffprobe_bin):
        return

    # 1. H.264 SDR check: video + audio + subtitle stream present
    h264_probe = ffprobe_json(Path(files["h264_sdr_720p30.mkv"]["path"]), ffprobe_bin)
    types = {s.get("codec_type") for s in h264_probe.get("streams", [])}
    assert {"video", "audio", "subtitle"}.issubset(types), f"h264 fixture streams incomplete: {types}"

    # 2. HDR10 check: 10-bit PQ + BT.2020
    hdr_probe = ffprobe_json(Path(files["hevc_hdr10_10bit.mkv"]["path"]), ffprobe_bin)
    v_hdr = next((s for s in hdr_probe.get("streams", []) if s.get("codec_type") == "video"), None)
    assert v_hdr is not None, "HDR10 fixture missing video stream"
    assert v_hdr.get("pix_fmt") == "yuv420p10le", f"Expected yuv420p10le, got {v_hdr.get('pix_fmt')}"
    assert v_hdr.get("color_transfer") == "smpte2084", f"Expected smpte2084 PQ, got {v_hdr.get('color_transfer')}"
    assert v_hdr.get("color_primaries") == "bt2020", f"Expected bt2020, got {v_hdr.get('color_primaries')}"

    # 3. AV1 10-bit check
    av1_probe = ffprobe_json(Path(files["av1_10bit_360p.mkv"]["path"]), ffprobe_bin)
    v_av1 = next((s for s in av1_probe.get("streams", []) if s.get("codec_type") == "video"), None)
    assert v_av1 is not None and v_av1.get("pix_fmt") == "yuv420p10le", f"AV1 10-bit check failed: {v_av1}"

    # 4. FLAC 192kHz / 24-bit check
    flac_probe = ffprobe_json(Path(files["flac_192k_24bit.flac"]["path"]), ffprobe_bin)
    a_flac = next((s for s in flac_probe.get("streams", []) if s.get("codec_type") == "audio"), None)
    assert a_flac is not None, "FLAC fixture missing audio stream"
    assert a_flac.get("codec_name") == "flac", f"Expected flac codec, got {a_flac.get('codec_name')}"
    assert int(a_flac.get("sample_rate", 0)) == 192000, f"Expected 192000 Hz, got {a_flac.get('sample_rate')}"
    assert int(a_flac.get("bits_per_raw_sample", 0)) == 24, f"Expected 24-bit, got {a_flac.get('bits_per_raw_sample')}"

    # 5. 320x180 upscale orientation clip check
    up_probe = ffprobe_json(Path(files["upscale_orient_320x180.mkv"]["path"]), ffprobe_bin)
    v_up = next((s for s in up_probe.get("streams", []) if s.get("codec_type") == "video"), None)
    assert v_up is not None, "Upscale orientation fixture missing video stream"
    assert int(v_up.get("width", 0)) == 320 and int(v_up.get("height", 0)) == 180, (
        f"Expected 320x180 upscale fixture, got {v_up.get('width')}x{v_up.get('height')}"
    )
    assert v_up.get("pix_fmt") == "yuv420p", f"Expected yuv420p for upscale fixture, got {v_up.get('pix_fmt')}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate and verify synthetic LumaCinema CI media fixtures.")
    parser.add_argument("--out-dir", type=Path, default=None, help="Output directory (defaults to cache or temp dir)")
    parser.add_argument("--force", action="store_true", help="Force regeneration even if cached")
    parser.add_argument("--check", action="store_true", help="Verify generated fixtures with ffprobe")
    parser.add_argument("--json", action="store_true", help="Print manifest JSON to stdout")
    args = parser.parse_args(argv)

    tmp_ctx = None
    if args.out_dir is None:
        if args.check:
            tmp_ctx = tempfile.TemporaryDirectory(prefix="luma_fixtures_check_")
            out_dir = Path(tmp_ctx.name)
        else:
            out_dir = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "luma-ci-fixtures"
    else:
        out_dir = args.out_dir

    try:
        manifest = generate_all(out_dir, force=args.force)
        if args.check:
            verify_manifest(manifest)
        if args.json:
            print(json.dumps(manifest, indent=2))
        else:
            total_kb = sum(m["sizeBytes"] for m in manifest["files"].values()) / 1024.0
            print(f"[OK] Generated/verified {len(manifest['files'])} fixtures in {out_dir} ({total_kb:.1f} KiB)")
            for name, meta in manifest["files"].items():
                print(f"     - {name:24s} ({meta['sizeBytes']/1024.0:6.1f} KiB, encoder={meta['encoder']})")
        return 0
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


if __name__ == "__main__":
    raise SystemExit(main())
