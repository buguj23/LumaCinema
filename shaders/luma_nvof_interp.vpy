# LumaCinema Built-in VapourSynth VK_NV_optical_flow Hardware Optical-Flow Interpolation
# - Uses NVIDIA Optical Flow Accelerator (VK_NV_optical_flow) for full-resolution bidirectional
#   motion estimation at a fraction of the VRAM/power of Python ORT CUDA RIFE
# - Preserves original integer format & bit depth (8/10/12/14/16-bit YUV/Gray/RGB) end-to-end
# - Per-pixel bidirectional warp + scene-cut guard; preserves H.273 color frame properties
# - Auto-bypasses >1080p, >=48fps, Dolby Vision RPU, or missing NVIDIA OFA hardware

import glob
import os
import sys
import vapoursynth as vs

core = vs.core
clip = video_in  # noqa: F821 (injected by mpv vapoursynth bridge)

_MATRIX_OK = {1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}


def _log_nvof(message):
    print(f"[LumaCinema NVOF] {message}", file=sys.stderr)


def _parse_h273(raw):
    parts = [p.strip() for p in str(raw or "").replace(",", "/").split("/") if p.strip()]
    nums = []
    for p in parts:
        try:
            nums.append(int(p))
        except ValueError:
            nums.append(None)
    matrix = nums[0] if nums and nums[0] in _MATRIX_OK else 1
    primaries = nums[1] if len(nums) > 1 and nums[1] not in (None, 0, 2) else 1
    transfer = nums[2] if len(nums) > 2 and nums[2] not in (None, 0, 2) else 1
    color_range = nums[3] if len(nums) > 3 and nums[3] in (0, 1) else 1
    return matrix, primaries, transfer, color_range


def _target_fps_pair(fps_num, fps_den, src_fps):
    is_ntsc = (fps_den == 1001) or (abs(src_fps - 23.976) < 0.02) or (abs(src_fps - 29.97) < 0.02)
    if abs(src_fps - 25.0) < 0.05:
        return 50, 1
    if is_ntsc:
        return 60000, 1001
    return 60, 1


def _find_nvof_plugin():
    here = os.path.dirname(os.path.abspath(__file__))
    # Resolve install prefix from <prefix>/share/lumacinema/shaders -> <prefix> (LNX-11)
    prefix = os.path.abspath(os.path.join(here, "..", "..", ".."))
    candidates = []
    env = os.environ.get("LUMA_NVOF_PLUGIN", "").strip()
    if env:
        candidates.append(env)
    # Same-prefix candidates FIRST so stale /usr/local libs never hijack ~/.local or /usr installs!
    candidates += [
        os.path.join(here, "libluma_nvof.so"),
        os.path.join(os.path.dirname(here), "libluma_nvof.so"),
        os.path.join(prefix, "lib", "lumacinema", "libluma_nvof.so"),
        os.path.join(prefix, "lib64", "lumacinema", "libluma_nvof.so"),
    ]
    candidates += sorted(
        glob.glob(os.path.join(prefix, "lib", "*-linux-*", "lumacinema", "libluma_nvof.so"))
    )
    # System multiarch & standard fallbacks
    candidates += sorted(
        glob.glob("/usr/lib/*-linux-*/lumacinema/libluma_nvof.so")
    )
    candidates += [
        "/usr/lib/lumacinema/libluma_nvof.so",
        "/usr/lib64/lumacinema/libluma_nvof.so",
        "/usr/local/lib/lumacinema/libluma_nvof.so",
        "/usr/lib/vapoursynth/libluma_nvof.so",
        "/usr/lib64/vapoursynth/libluma_nvof.so",
        "/usr/local/lib/vapoursynth/libluma_nvof.so",
    ]
    try:
        pkg_dir = os.path.dirname(os.path.abspath(vs.__file__))
        candidates.append(os.path.join(pkg_dir, "plugins", "libluma_nvof.so"))
    except Exception:
        pass
    seen = set()
    for c in candidates:
        if not c:
            continue
        norm = os.path.abspath(c)
        if norm in seen:
            continue
        seen.add(norm)
        if os.path.isfile(norm):
            return norm
    return ""


def _try_load_plugin():
    if hasattr(core, "nvof") and hasattr(core.nvof, "Interpolate"):
        return True
    path = _find_nvof_plugin()
    if not path:
        _log_nvof("bypass=plugin-missing (build libluma_nvof.so or set LUMA_NVOF_PLUGIN)")
        return False
    try:
        core.std.LoadPlugin(path=path)
    except Exception as exc:
        _log_nvof(f"bypass=plugin-load-failed path={path} error={exc}")
        return False
    if not (hasattr(core, "nvof") and hasattr(core.nvof, "Interpolate")):
        _log_nvof(f"bypass=plugin-symbol-missing path={path}")
        return False
    return True


def _nvof_ready():
    if not hasattr(core, "nvof"):
        return False
    try:
        # Constructing on a tiny one-frame clip verifies hardware + Vulkan OFA availability early.
        probe = core.std.BlankClip(format=vs.YUV420P8, width=32, height=32, length=2,
                                   fpsnum=24000, fpsden=1001)
        out = core.nvof.Interpolate(probe, dst_num=48000, dst_den=1001, scene_score=0)
        out.get_frame(1)
        return True
    except Exception as exc:
        _log_nvof(f"bypass=vulkan-unavailable error={exc}")
        return False


c_fps = float(globals().get("container_fps", 0.0) or 0.0)
if clip.fps_num <= 0 or clip.fps_den <= 0:
    if abs(c_fps - 23.976) < 0.02:
        clip = core.std.AssumeFPS(clip, fpsnum=24000, fpsden=1001)
    elif abs(c_fps - 29.97) < 0.02:
        clip = core.std.AssumeFPS(clip, fpsnum=30000, fpsden=1001)
    elif c_fps > 1.0:
        clip = core.std.AssumeFPS(clip, fpsnum=int(round(c_fps * 1000)), fpsden=1000)
    else:
        clip = core.std.AssumeFPS(clip, fpsnum=24000, fpsden=1001)

src_fps = float(clip.fps_num) / float(clip.fps_den)
matrix, primaries, transfer, color_range = _parse_h273(globals().get("user_data", ""))

has_dv_rpu = (matrix == 14)
fmt = clip.format
unsupported = (
    fmt is None
    or src_fps >= 48.0
    or clip.width > 1920
    or clip.height > 1080
    or has_dv_rpu
    or fmt.bits_per_sample < 8
    or fmt.bits_per_sample > 16
)

if unsupported or not _try_load_plugin() or not _nvof_ready():
    reasons = []
    if fmt is None:
        reasons.append("variable-format")
    if src_fps >= 48.0:
        reasons.append("already-high-fps")
    if clip.width > 1920 or clip.height > 1080:
        reasons.append("over-1080p")
    if has_dv_rpu:
        reasons.append("dolby-vision-rpu")
    if fmt is not None and (fmt.bits_per_sample < 8 or fmt.bits_per_sample > 16):
        reasons.append("bit-depth")
    if reasons:
        _log_nvof(f"bypass={','.join(reasons)}")
    clip.set_output()
else:
    work = clip
    if fmt.sample_type == vs.FLOAT:
        target_fmt = (vs.YUV444P16 if (fmt.color_family == vs.YUV and fmt.subsampling_w == 0 and fmt.subsampling_h == 0)
                      else vs.YUV420P16)
        work = core.resize.Bicubic(work, format=target_fmt, range_in=color_range, range=color_range)
    t_num, t_den = _target_fps_pair(clip.fps_num, clip.fps_den, src_fps)
    try:
        scene_score = int(os.environ.get("LUMA_NVOF_SCENE_SCORE", "45"))
    except ValueError:
        scene_score = 45
    try:
        out = core.nvof.Interpolate(work, dst_num=t_num, dst_den=t_den, scene_score=scene_score)
        out = core.std.SetFrameProps(
            out,
            _Matrix=matrix,
            _Primaries=primaries,
            _Transfer=transfer,
            _ColorRange=color_range,
        )
        _log_nvof(f"active src={clip.width}x{clip.height}@{clip.fps_num}/{clip.fps_den} -> {t_num}/{t_den} fps")
        out.set_output()
    except Exception as exc:
        _log_nvof(f"bypass=interpolate-error error={exc}")
        clip.set_output()
