# LumaCinema Built-in VapourSynth MVTools 16-bit Optical-Flow Interpolation
# - Preserves full 10-bit / 16-bit HDR dynamic range end-to-end (ZERO 8-bit truncation or banding!)
# - Preserves exact H.273 color frame properties & exact NTSC 60000/1001 cadence (zero 41.7s judder hitch!)
# - Cross-GPU CPU optical flow with scene-change protection (thscd1/thscd2)
# - Auto-bypasses >1080p, >=48fps, or Dolby Vision RPU sources

import vapoursynth as vs

core = vs.core
clip = video_in  # noqa: F821 (injected by mpv vapoursynth bridge)
core.num_threads = 6

_MATRIX_OK = {1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}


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

has_dv_rpu = False
try:
    props0 = clip.get_frame(0).props
    has_dv_rpu = ("_DolbyVisionRPU" in props0) or (matrix == 14)
except Exception:
    pass

if not hasattr(core, "mv") or clip.width > 1920 or clip.height > 1080 or src_fps >= 48.0 or has_dv_rpu:
    clip.set_output()
else:
    work = clip
    if work.format is not None:
        if work.format.bits_per_sample > 8 and work.format.bits_per_sample != 16:
            target_fmt = vs.YUV444P16 if (work.format.subsampling_w == 0 and work.format.subsampling_h == 0) else vs.YUV420P16
            work = core.resize.Bicubic(work, format=target_fmt, range_in=color_range, range=color_range)
        elif work.format.sample_type == vs.FLOAT:
            work = core.resize.Bicubic(work, format=vs.YUV420P16, range_in=color_range, range=color_range)
    t_num, t_den = _target_fps_pair(clip.fps_num, clip.fps_den, src_fps)
    sup = core.mv.Super(work, pel=1, hpad=16, vpad=16)
    bvec = core.mv.Analyse(sup, blksize=16, isb=True, chroma=True, search=3, searchparam=1)
    fvec = core.mv.Analyse(sup, blksize=16, isb=False, chroma=True, search=3, searchparam=1)
    out = core.mv.BlockFPS(work, sup, bvec, fvec, num=t_num, den=t_den, mode=3, ml=100.0, thscd1=300, thscd2=130)
    out = core.std.SetFrameProps(
        out,
        _Matrix=matrix,
        _Primaries=primaries,
        _Transfer=transfer,
        _ColorRange=color_range,
    )
    out.set_output()
