# LumaCinema Built-in VapourSynth Practical-RIFE 4.26/4.25 Motion Interpolation Filter
# Backend priority:
#   1. vs-mlrt TensorRT (vstrt) FP16 — if installed
#   2. NCNN-Vulkan (librife.so) FP16 + 32px border pad + built-in scene-change detection
#      (preferred over ORT CUDA when TensorRT is unavailable — much faster on this stack)
#   3. vs-mlrt ONNX Runtime CUDA (vsort) FP16 — opt-in via LUMA_RIFE_BACKEND=ort or when
#      NCNN-Vulkan is unavailable
#   4. Zero-crash passthrough when unavailable, >1080p, >=48fps, PQ/HLG HDR (default bypass unless
#      LUMA_RIFE_ALLOW_HDR=1), or Dolby Vision IPTPQc2 / HDR10+ dynamic RPU metadata
# Propagates explicit H.273 matrix/primaries/transfer/range on interpolated SDR output
# and uses NTSC fractional 60000/1001 cadence for 23.976/29.97fps film.

from fractions import Fraction
import glob
import os
import sys
import vapoursynth as vs

core = vs.core
clip = video_in  # noqa: F821 (injected by mpv vapoursynth bridge)

_MATRIX_OK = {1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}
_NCNN_MODELS = (
    "rife-v4.26_ensembleFalse",
    "rife-v4.25-lite_ensembleFalse",
    "rife-v4.25_ensembleFalse",
)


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
    # H.273 / VapourSynth _ColorRange: 0 = full (PC), 1 = limited (TV)
    color_range = nums[3] if len(nums) > 3 and nums[3] in (0, 1) else 1
    return matrix, primaries, transfer, color_range


def _pick_vulkan_gpu():
    env = os.environ.get("LUMA_RIFE_GPU") or os.environ.get("RIFE_GPU")
    if env:
        try:
            return int(env)
        except ValueError:
            pass
    # NCNN enumerates Vulkan physical devices (often discrete GPU first), which does NOT
    # match /sys/class/drm/cardN ordering on hybrid laptops (e.g. card1=iGPU, card2=dGPU
    # while Vulkan reports GPU0=dGPU, GPU1=iGPU). Query vulkaninfo --summary for the real index.
    try:
        import re
        import subprocess

        res = subprocess.run(
            ["vulkaninfo", "--summary"],
            capture_output=True,
            text=True,
            timeout=2,
        )
        gpus = {}
        cur = None
        for line in res.stdout.splitlines():
            m = re.match(r"\s*GPU(\d+)\s*:", line)
            if m:
                cur = int(m.group(1))
                gpus[cur] = {"vendor": "", "type": ""}
                continue
            if cur is None:
                continue
            mv = re.search(r"vendorID\s*=\s*(0x[0-9a-fA-F]+)", line)
            if mv:
                gpus[cur]["vendor"] = mv.group(1).lower()
            mt = re.search(r"deviceType\s*=\s*(\S+)", line)
            if mt:
                gpus[cur]["type"] = mt.group(1).upper()
        # Prefer a discrete NVIDIA/AMD GPU; this is the same priority ncnn recommends.
        for idx in sorted(gpus):
            g = gpus[idx]
            if "DISCRETE" in g["type"] and g["vendor"] in ("0x10de", "0x1002"):
                return idx
        for idx in sorted(gpus):
            if gpus[idx]["vendor"] in ("0x10de", "0x1002"):
                return idx
    except Exception:
        pass
    # ncnn default is GPU 0; never guess a DRM-derived index that may point at the iGPU.
    return 0


def _find_ncnn_model():
    roots = sorted(glob.glob("/usr/lib/python3*/site-packages/vapoursynth/plugins/models"))
    roots += [
        "/usr/lib/vapoursynth/models",
        "/usr/local/lib/vapoursynth/models",
        "/usr/lib64/vapoursynth/models",
    ]
    for model_name in _NCNN_MODELS:
        for root in roots:
            candidate = os.path.join(root, model_name)
            if os.path.isdir(candidate):
                return candidate
    return ""


def _compute_multi(src_fps):
    # Exact clean cadence multipliers to preserve NTSC 1000/1001 cadence without 41.7s hitch:
    # 23.976 (24000/1001) * 5/2 = 60000/1001 (59.94 fps)
    # 24.000 * 5/2 = 60.00 fps; 25 * 2 = 50 fps; 29.97 * 2 = 59.94 fps
    if src_fps < 24.5:
        return Fraction(5, 2)
    return Fraction(2, 1)


def _target_fps_pair(fps_num, fps_den, src_fps):
    # Preserve exact 1000/1001 NTSC fractional cadence for NCNN-Vulkan RIFE (fixes 41.7s periodic judder!)
    is_ntsc = (fps_den == 1001) or (abs(src_fps - 23.976) < 0.02) or (abs(src_fps - 29.97) < 0.02)
    if abs(src_fps - 25.0) < 0.05:
        return 50, 1
    if is_ntsc:
        return 60000, 1001
    return 60, 1


def _attach_scene_change_props(src_yuv, target_rgb):
    # Lightweight 480x270 8-bit luma motion check (~0.2ms/frame) so anime cuts never morph/jelly
    if not hasattr(core, "mv"):
        return target_rgb
    try:
        proxy = core.resize.Bilinear(src_yuv, width=480, height=270, format=vs.YUV420P8)
        sup = core.mv.Super(proxy, pel=1, sharp=0, rfilter=0)
        vec = core.mv.Analyse(sup, blksize=16, isb=False, search=0)
        sc = core.mv.SCDetection(proxy, vec, thscd1=240, thscd2=130)
        return core.std.CopyFrameProps(target_rgb, sc, props=["_SceneChangeNext"])
    except Exception:
        return target_rgb


core.num_threads = 4
core.max_cache_size = 768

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
out_fmt = (
    vs.YUV444P16
    if (clip.format is not None and clip.format.subsampling_w == 0 and clip.format.subsampling_h == 0)
    else vs.YUV420P16
)

def _select_onnx_model(vsmlrt, rife_v2_dir, model_pref):
    v4_26 = getattr(vsmlrt.RIFEModel, "v4_26", None)
    v4_26_heavy = getattr(vsmlrt.RIFEModel, "v4_26_heavy", None)
    v4_25_lite = getattr(vsmlrt.RIFEModel, "v4_25_lite", None)
    v4_25 = getattr(vsmlrt.RIFEModel, "v4_25", None)

    if model_pref == "heavy":
        candidates = (
            ("rife_v4.26_heavy.onnx", v4_26_heavy),
            ("rife_v4.26.onnx", v4_26),
            ("rife_v4.25.onnx", v4_25),
            ("rife_v4.25_lite.onnx", v4_25_lite),
        )
    elif model_pref == "full":
        candidates = (
            ("rife_v4.26.onnx", v4_26),
            ("rife_v4.25.onnx", v4_25),
            ("rife_v4.26_heavy.onnx", v4_26_heavy),
            ("rife_v4.25_lite.onnx", v4_25_lite),
        )
    elif model_pref == "lite":
        candidates = (
            ("rife_v4.25_lite.onnx", v4_25_lite),
            ("rife_v4.26.onnx", v4_26),
            ("rife_v4.25.onnx", v4_25),
            ("rife_v4.26_heavy.onnx", v4_26_heavy),
        )
    else:
        candidates = (
            ("rife_v4.26.onnx", v4_26),
            ("rife_v4.26_heavy.onnx", v4_26_heavy),
            ("rife_v4.25_lite.onnx", v4_25_lite),
            ("rife_v4.25.onnx", v4_25),
        )

    for filename, enum_val in candidates:
        if enum_val is not None and os.path.isfile(os.path.join(rife_v2_dir, filename)):
            return filename, enum_val
    return "", None


def _log_rife(message):
    print(f"[LumaCinema RIFE] {message}", file=sys.stderr)


# Safe bypass for >1080p, >=48fps, Dolby Vision IPTPQc2 (matrix==14), or PQ/HLG HDR by default.
# (Do not probe src_clip.get_frame(0) during script init: mpv's VS bridge rejects frame
# requests during init and returns a black dummy frame, which only logs warnings.)
allow_hdr_rife = os.environ.get("LUMA_RIFE_ALLOW_HDR", "0").strip() == "1"
is_pq_or_hlg = transfer in (16, 18)
bypass_reasons = []
if clip.width > 1920 or clip.height > 1080:
    bypass_reasons.append(f"resolution({clip.width}x{clip.height})")
if src_fps >= 48.0:
    bypass_reasons.append(f"fps({src_fps:.2f})")
if matrix == 14:
    bypass_reasons.append("dolby_vision_ipt")
if is_pq_or_hlg and not allow_hdr_rife:
    bypass_reasons.append(f"hdr_transfer({transfer})")

if bypass_reasons:
    _log_rife(f"bypass={','.join(bypass_reasons)}")
    clip.set_output()
else:
    done = False

    # Tier order: vs-mlrt TensorRT > NCNN-Vulkan > vs-mlrt ONNX Runtime CUDA.
    # NCNN-Vulkan is frequently 2-20x faster than vsort's ORT CUDA path on hybrid
    # systems and avoids ORT's CUDA teardown crash on process exit. Force ORT with
    # LUMA_RIFE_BACKEND=ort if desired.
    if not hasattr(core, "rife"):
        for plugin in (
            sorted(glob.glob("/usr/lib/python3*/site-packages/vapoursynth/plugins/librife.so"))
            + [
                "/usr/lib/vapoursynth/librife.so",
                "/usr/local/lib/vapoursynth/librife.so",
                "/usr/lib64/vapoursynth/librife.so",
            ]
        ):
            if os.path.isfile(plugin):
                try:
                    core.std.LoadPlugin(plugin)
                    break
                except Exception:
                    pass
    ncnn_model = _find_ncnn_model()
    force_ort = os.environ.get("LUMA_RIFE_BACKEND", "").strip().lower() in ("ort", "vsmlrt", "cuda")
    prefer_ncnn = (not hasattr(core, "trt")) and bool(ncnn_model) and hasattr(core, "rife") and not force_ort

    # Tier 1 & 3: vs-mlrt (TensorRT or ONNX Runtime CUDA FP16 + CUDA Graph)
    vsmlrt = None
    if hasattr(core, "trt") or hasattr(core, "ort"):
        try:
            import vsmlrt as _vsmlrt
            vsmlrt = _vsmlrt
        except Exception:
            vsmlrt = None

    if vsmlrt is not None and not prefer_ncnn:
        model_pref = os.environ.get("LUMA_RIFE_MODEL", "auto").strip().lower()
        rife_v2_dir = os.path.join(vsmlrt.models_path, "rife_v2")
        selected_model_name, model_enum = _select_onnx_model(vsmlrt, rife_v2_dir, model_pref)

        if model_enum is not None:
            backend = None
            backend_name = ""
            if hasattr(core, "trt"):
                backend = vsmlrt.Backend.TRT(
                    device_id=0,
                    num_streams=2,
                    fp16=True,
                    use_cuda_graph=True,
                )
                backend_name = "vs-mlrt-trt"
            elif hasattr(core, "ort"):
                try:
                    providers = core.ort.Version().get("providers", b"")
                    has_cuda = (b"CUDA" in providers) if isinstance(providers, bytes) else ("CUDA" in str(providers))
                except Exception:
                    has_cuda = False
                if has_cuda:
                    streams = int(os.environ.get("LUMA_RIFE_STREAMS", "1") or "1")
                    use_cg = os.environ.get("LUMA_RIFE_CUDA_GRAPH", "0").strip() == "1"
                    backend = vsmlrt.Backend.ORT_CUDA(
                        device_id=0,
                        num_streams=max(1, streams),
                        fp16=True,
                        cudnn_benchmark=False,
                        use_cuda_graph=use_cg,
                        verbosity=0,
                    )
                    backend_name = "vs-mlrt-ort-cuda"

            if backend is not None:
                if clip.format is not None and clip.format.color_family != vs.RGB:
                    rgb = core.resize.Bicubic(
                        clip, format=vs.RGBH, matrix_in=matrix, range_in=color_range, range=0
                    )
                elif clip.format is not None and (clip.format.bits_per_sample != 16 or clip.format.sample_type != vs.FLOAT):
                    rgb = core.resize.Bicubic(clip, format=vs.RGBH, range_in=color_range, range=0)
                else:
                    rgb = clip

                rgb = _attach_scene_change_props(clip, rgb)
                pad_w = (32 - (rgb.width % 32)) % 32
                pad_h = (32 - (rgb.height % 32)) % 32
                if pad_w or pad_h:
                    rgb = core.std.AddBorders(rgb, right=pad_w, bottom=pad_h)

                interp = vsmlrt.RIFE(
                    rgb,
                    multi=_compute_multi(src_fps),
                    scale=1.0,
                    model=model_enum,
                    backend=backend,
                    video_player=True,
                    _implementation=2,
                )
                if pad_w or pad_h:
                    interp = core.std.Crop(interp, right=pad_w, bottom=pad_h)

                out = core.resize.Bicubic(
                    interp, format=out_fmt, matrix=matrix, range_in=0, range=color_range
                )
                out = core.std.SetFrameProps(
                    out,
                    _Matrix=matrix,
                    _Primaries=primaries,
                    _Transfer=transfer,
                    _ColorRange=color_range,
                )
                _log_rife(f"selected={selected_model_name} backend={backend_name}")
                out.set_output()
                done = True

    # Tier 2: Cross-vendor NCNN-Vulkan fallback (with 32px border padding + NTSC fractional fps)
    if not done:
        if hasattr(core, "rife") and ncnn_model:
            if clip.format is not None and clip.format.color_family != vs.RGB:
                rgb = core.resize.Bicubic(
                    clip, format=vs.RGBS, matrix_in=matrix, range_in=color_range, range=0
                )
            elif clip.format is not None and (clip.format.bits_per_sample != 32 or clip.format.sample_type != vs.FLOAT):
                rgb = core.resize.Bicubic(clip, format=vs.RGBS, range_in=color_range, range=0)
            else:
                rgb = clip
            rgb = _attach_scene_change_props(clip, rgb)
            pad_w = (32 - (rgb.width % 32)) % 32
            pad_h = (32 - (rgb.height % 32)) % 32
            if pad_w or pad_h:
                rgb = core.std.AddBorders(rgb, right=pad_w, bottom=pad_h)
            t_num, t_den = _target_fps_pair(clip.fps_num, clip.fps_den, src_fps)
            gpu_id = _pick_vulkan_gpu()
            interp = core.rife.RIFE(
                rgb,
                model_path=ncnn_model,
                fps_num=t_num,
                fps_den=t_den,
                gpu_id=gpu_id,
                gpu_thread=2,
                tta=False,
                uhd=False,
                sc=True,
                skip=False,
            )
            if pad_w or pad_h:
                interp = core.std.Crop(interp, right=pad_w, bottom=pad_h)
            out = core.resize.Bicubic(
                interp, format=out_fmt, matrix=matrix, range_in=0, range=color_range
            )
            out = core.std.SetFrameProps(
                out,
                _Matrix=matrix,
                _Primaries=primaries,
                _Transfer=transfer,
                _ColorRange=color_range,
            )
            _log_rife(f"selected={os.path.basename(ncnn_model)} backend=ncnn-vulkan(gpu={gpu_id})")
            out.set_output()
            done = True

    if not done:
        _log_rife("bypass=no_backend_or_model")
        clip.set_output()
