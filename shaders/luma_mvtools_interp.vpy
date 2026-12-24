# LumaCinema Built-in VapourSynth MVTools 16-bit Optical-Flow 60fps Interpolation
# - Preserves full 10-bit / 16-bit HDR dynamic range end-to-end (ZERO 8-bit truncation or banding!)
# - Cross-GPU CPU optical flow with scene-change protection (thscd1/thscd2)
# - Auto-bypasses >1080p or >=48fps sources

import vapoursynth as vs

core = vs.core
clip = video_in  # noqa: F821 (injected by mpv vapoursynth bridge)
core.num_threads = 6

if clip.fps_num <= 0 or clip.fps_den <= 0:
    clip = core.std.AssumeFPS(clip, fpsnum=24000, fpsden=1001)
src_fps = float(clip.fps_num) / float(clip.fps_den)

if not hasattr(core, "mv") or clip.width > 1920 or clip.height > 1080 or src_fps >= 48.0:
    clip.set_output()
else:
    # Modern MVTools natively supports 16-bit integer YUV — preserve >8-bit HDR/10-bit precision cleanly!
    work = clip
    if work.format is not None:
        if work.format.bits_per_sample > 8 and work.format.bits_per_sample != 16:
            target_fmt = vs.YUV444P16 if (work.format.subsampling_w == 0 and work.format.subsampling_h == 0) else vs.YUV420P16
            work = core.resize.Bicubic(work, format=target_fmt)
        elif work.format.sample_type == vs.FLOAT:
            work = core.resize.Bicubic(work, format=vs.YUV420P16)
    sup = core.mv.Super(work, pel=1, hpad=16, vpad=16)
    bvec = core.mv.Analyse(sup, blksize=16, isb=True, chroma=True, search=3, searchparam=1)
    fvec = core.mv.Analyse(sup, blksize=16, isb=False, chroma=True, search=3, searchparam=1)
    out = core.mv.BlockFPS(work, sup, bvec, fvec, num=60, den=1, mode=3, ml=100.0, thscd1=300, thscd2=130)
    out.set_output()
