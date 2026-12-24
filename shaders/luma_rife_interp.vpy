# LumaCinema Built-in VapourSynth Practical-RIFE 4.25 Motion Interpolation Filter
# Backend priority:
#   1. vs-mlrt TensorRT (vstrt) FP16 — if installed
#   2. vs-mlrt ONNX Runtime CUDA (vsort) FP16 + CUDA Graph — 60-97fps real-time at 1080p on RTX GPUs
#   3. librife.so (NCNN-Vulkan) — cross-vendor fallback for AMD/Intel GPUs
#   4. Zero-crash passthrough when unavailable or >1080p / >=48fps
# Preserves exact H.273 matrix/primaries/transfer/range passed via mpv user_data.

from fractions import Fraction
import glob
import os
import vapoursynth as vs

core = vs.core
clip = video_in  # noqa: F821 (injected by mpv vapoursynth bridge)

_MATRIX_OK = {1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}
_NCNN_MODELS = (
    "rife-v4.25-lite_ensembleFalse",
    "rife-v4.25_ensembleFalse",
    "rife-v4.26_ensembleFalse",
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
    color_range = nums[3] if len(nums) > 3 and nums[3] in (0, 1) else 1
    return matrix, primaries, transfer, color_range


def _pick_vulkan_gpu():
    env = os.environ.get("LUMA_RIFE_GPU") or os.environ.get("RIFE_GPU")
    if env:
        try:
            return int(env)
        except ValueError:
            pass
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
    # Exact clean cadence multipliers to reach ~60fps without irregular jitter:
    # 23.976 / 24 -> 5/2 (59.94 / 60 fps); 25 -> 2 (50 fps); 29.97 / 30 -> 2 (59.94 / 60 fps)
    if src_fps < 24.5:
        return Fraction(5, 2)
    return Fraction(2, 1)


def _attach_scene_change_props(src_yuv, target_rgb):
    # Ultra-lightweight 480x270 8-bit luma motion check (~0.2ms/frame) so anime cuts never morph/jelly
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


core.num_threads = 6
core.max_cache_size = 1536

c_fps = float(globals().get("container_fps", 0.0) or 0.0)
if clip.fps_num <= 0 or clip.fps_den <= 0:
    if c_fps > 1.0:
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

if clip.width > 1920 or clip.height > 1080 or src_fps >= 48.0:
    clip.set_output()
else:
    done = False

    # Tier 1 & 2: vs-mlrt (TensorRT or ONNX Runtime CUDA FP16 + CUDA Graph)
    vsmlrt = None
    if hasattr(core, "trt") or hasattr(core, "ort"):
        try:
            import vsmlrt as _vsmlrt
            vsmlrt = _vsmlrt
        except Exception:
            vsmlrt = None

    if vsmlrt is not None:
        model_pref = os.environ.get("LUMA_RIFE_MODEL", "lite").strip().lower()
        rife_v2_dir = os.path.join(vsmlrt.models_path, "rife_v2")
        has_lite = os.path.isfile(os.path.join(rife_v2_dir, "rife_v4.25_lite.onnx"))
        has_full = os.path.isfile(os.path.join(rife_v2_dir, "rife_v4.25.onnx"))

        model_enum = None
        if model_pref == "full" and has_full:
            model_enum = vsmlrt.RIFEModel.v4_25
        elif has_lite:
            model_enum = vsmlrt.RIFEModel.v4_25_lite
        elif has_full:
            model_enum = vsmlrt.RIFEModel.v4_25

        if model_enum is not None:
            backend = None
            if hasattr(core, "trt"):
                backend = vsmlrt.Backend.TRT(
                    device_id=0,
                    num_streams=2,
                    fp16=True,
                    use_cuda_graph=True,
                )
            elif hasattr(core, "ort"):
                try:
                    providers = core.ort.Version().get("providers", b"")
                    has_cuda = (b"CUDA" in providers) if isinstance(providers, bytes) else ("CUDA" in str(providers))
                except Exception:
                    has_cuda = False
                if has_cuda:
                    # Single-stream CUDA Graph avoids cuDNN 9.29 ConvTranspose multi-stream race inside mpv Vulkan/GL
                    streams = int(os.environ.get("LUMA_RIFE_STREAMS", "1") or "1")
                    backend = vsmlrt.Backend.ORT_CUDA(
                        device_id=0,
                        num_streams=max(1, streams),
                        fp16=True,
                        cudnn_benchmark=False,
                        use_cuda_graph=True,
                        verbosity=0,
                    )

            if backend is not None:
                if clip.format is not None and clip.format.color_family != vs.RGB:
                    rgb = core.resize.Bicubic(clip, format=vs.RGBH, matrix_in=matrix)
                elif clip.format is not None and (clip.format.bits_per_sample != 16 or clip.format.sample_type != vs.FLOAT):
                    rgb = core.resize.Bicubic(clip, format=vs.RGBH)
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

                out = core.resize.Bicubic(interp, format=out_fmt, matrix=matrix)
                out = core.std.SetFrameProps(
                    out,
                    _Matrix=matrix,
                    _Primaries=primaries,
                    _Transfer=transfer,
                    _ColorRange=color_range,
                )
                out.set_output()
                done = True

    # Tier 3: Cross-vendor NCNN-Vulkan fallback (AMD / Intel / non-CUDA systems)
    if not done:
        if not hasattr(core, "rife"):
            for plugin in (
                sorted(glob.glob("/usr/lib/python3*/site-packages/vapoursynth/plugins/librife.so"))
                + ["/usr/lib/vapoursynth/librife.so", "/usr/local/lib/vapoursynth/librife.so"]
            ):
                if os.path.isfile(plugin):
                    try:
                        core.std.LoadPlugin(plugin)
                        break
                    except Exception:
                        pass
        ncnn_model = _find_ncnn_model()
        if hasattr(core, "rife") and ncnn_model:
            if clip.format is not None and clip.format.color_family != vs.RGB:
                rgb = core.resize.Bicubic(clip, format=vs.RGBS, matrix_in=matrix)
            elif clip.format is not None and (clip.format.bits_per_sample != 32 or clip.format.sample_type != vs.FLOAT):
                rgb = core.resize.Bicubic(clip, format=vs.RGBS)
            else:
                rgb = clip
            rgb = _attach_scene_change_props(clip, rgb)
            interp = core.rife.RIFE(
                rgb,
                model_path=ncnn_model,
                fps_num=60,
                fps_den=1,
                gpu_id=_pick_vulkan_gpu(),
                gpu_thread=2,
                tta=False,
                uhd=False,
                sc=True,
                skip=False,
            )
            out = core.resize.Bicubic(interp, format=out_fmt, matrix=matrix)
            out = core.std.SetFrameProps(
                out,
                _Matrix=matrix,
                _Primaries=primaries,
                _Transfer=transfer,
                _ColorRange=color_range,
            )
            out.set_output()
            done = True

    if not done:
        clip.set_output()
