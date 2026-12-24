# LumaCinema Built-in VapourSynth Practical-RIFE 4.25/4.26 Motion Interpolation Filter
# - Runs RGBS optical-flow inference with scene-change detection (sc=True) to prevent anime jelly artifacts
# - Preserves exact H.273 matrix/primaries/transfer/range (passed via mpv user_data) into YUV444P16 output
# - Auto-bypasses >1080p or >=48fps sources and gracefully passes through if librife is unavailable

import os
import subprocess
import vapoursynth as vs

core = vs.core
clip = video_in  # noqa: F821 (injected by mpv vapoursynth bridge)

_MATRIX_OK = {1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}
_MODEL_CANDIDATES = (
    "/usr/lib/vapoursynth/models/rife-v4.25_ensembleFalse",
    "/usr/lib/vapoursynth/models/rife-v4.26_ensembleFalse",
    "/usr/lib/vapoursynth/models/rife-v4.25-lite_ensembleFalse",
    "/usr/local/lib/vapoursynth/models/rife-v4.25_ensembleFalse",
)


def _pick_vulkan_gpu():
    env = os.environ.get("LUMA_RIFE_GPU") or os.environ.get("RIFE_GPU")
    if env:
        try:
            return int(env)
        except ValueError:
            pass
    try:
        out = subprocess.check_output(
            ["vulkaninfo", "--summary"], text=True, stderr=subprocess.DEVNULL, timeout=3
        )
        idx = 0
        for line in out.splitlines():
            s = line.strip()
            if s.startswith("GPU") and "=" not in s.split()[0]:
                try:
                    idx = int(s.split("GPU", 1)[1].split(":", 1)[0])
                except ValueError:
                    continue
            if "deviceName" in s and ("NVIDIA" in s.upper() or "RADEON" in s.upper()):
                return idx
    except Exception:
        pass
    return 0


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


def _find_model():
    for path in _MODEL_CANDIDATES:
        if os.path.isdir(path):
            return path
    return ""


for plugin in ("/usr/lib/vapoursynth/librife.so", "/usr/local/lib/vapoursynth/librife.so"):
    if os.path.isfile(plugin):
        try:
            core.std.LoadPlugin(plugin)
        except Exception:
            pass

core.num_threads = 4
core.max_cache_size = 1536

if clip.fps_num <= 0 or clip.fps_den <= 0:
    clip = core.std.AssumeFPS(clip, fpsnum=24000, fpsden=1001)
src_fps = float(clip.fps_num) / float(clip.fps_den)
model_dir = _find_model()

if not hasattr(core, "rife") or not model_dir or clip.width > 1920 or clip.height > 1080 or src_fps >= 48.0:
    clip.set_output()
else:
    matrix, primaries, transfer, color_range = _parse_h273(globals().get("user_data", ""))
    if clip.format is not None and clip.format.color_family != vs.RGB:
        rgb = core.resize.Bicubic(clip, format=vs.RGBS, matrix_in=matrix)
    elif clip.format is not None and (clip.format.bits_per_sample != 32 or clip.format.sample_type != vs.FLOAT):
        rgb = core.resize.Bicubic(clip, format=vs.RGBS)
    else:
        rgb = clip

    interp = core.rife.RIFE(
        rgb,
        model_path=model_dir,
        fps_num=60,
        fps_den=1,
        gpu_id=_pick_vulkan_gpu(),
        gpu_thread=1,
        tta=False,
        uhd=False,
        sc=True,
        skip=False,
    )
    out = core.resize.Bicubic(interp, format=vs.YUV444P16, matrix=matrix)
    out = core.std.SetFrameProps(
        out,
        _Matrix=matrix,
        _Primaries=primaries,
        _Transfer=transfer,
        _ColorRange=color_range,
    )
    out.set_output()
