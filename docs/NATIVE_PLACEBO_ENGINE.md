# Experimental native FFmpeg/libplacebo engine

## Contract and implementation order

HDR-01 now requires a real second in-process engine, not an mpv option alias or
a stub. The original mpv embedded and external gpu-next paths remain available
and remain the default. Native engine activation is explicit and reversible.
This document distinguishes implementation modules from end-to-end completion.

1. Native media decoder, bounded frame ownership and monotonic clock.
2. Native libplacebo OpenGL/Vulkan rendering through IVideoSurfaceHost.
3. Native playback scheduling, PCM output, session controls and mpv fallback.
4. Settings/diagnostics, real pixels, pause/resize/seek/EOF, failure and soak tests.

The engine implements IVideoEngine. Presentation remains owned by the existing
VideoViewportItem/IVideoSurfaceHost seam. It never rebinds WSI or color-management
objects on Qt's wl_surface. No upstream fork or GPL implementation copy is used.

## Decoder module

NativeMediaDecoder calls FFmpeg demux/decode APIs directly, owns codec/demux/packet
objects with deterministic destruction, and returns reference-owned AVFrames.
The worker will be the sole owner of this synchronous decoder; no FFmpeg decode
work belongs on the GUI or render thread. Decode concurrency is at most two.

Inputs are local media or an explicitly marked, loopback HTTP hub proxy. Direct
remote URLs, live/header-bearing inputs, nested playlists and non-media demuxers
fail with a reason rather than bypassing the hub's confinement. Absolute I/O
deadlines and an atomic cancellation callback bound stalled opens/reads/seeks.
URI values are not included in native diagnostics.

At this module boundary, the admitted media limits are 128 streams, 512 chapters,
8 MiB compressed packets, 64 MiB reference-accounted decoded frames, dimensions
up to 8192, 16 audio channels, and 8–384 kHz PCM input. The PCM transport uses
48 kHz stereo S16 with complete resampler drain. This is an ordinary experimental
PCM path, not bit-perfect/exclusive/DSD/HBR certification. Existing professional
audio controls must retain mpv or trigger diagnosed fallback.

Text subtitles use the actual FFmpeg subtitle decoder and libass rasterization,
with bounded events/text/bitmap geometry. Bitmap or unsupported subtitles,
container rotation, interlaced input, and Dolby Vision requiring a layer/RPU path
are explicitly rejected at this stage. These are fallback boundaries, not native
capabilities. HDR10/HLG color metadata is retained in the AVFrame for libplacebo.

NativePlaybackClock anchors to std::chrono::steady_clock, maintains pause/speed
continuity, and rejects nonfinite values. NativeVideoBridge retains a shared
frame only for the active generation, dropping stale producer results after
stop/reload. Queue/consumer budgets and real audio-clock evidence are later
modules; decoded-frame accounting is not whole-process or GPU peak accounting.

## Dependencies and license boundary

The optional build probes libplacebo >= 6.338.2, FFmpeg >= 6 (libavcodec/format
major 60, libavutil 58, swresample 4), and libass >= 0.17. Missing dependencies
retain mpv; dependency presence is not proof of usable GPU or presentation.
The Flatpak pins libplacebo 7.387.0 from upstream. NativeLibav.c includes the
upstream LGPL public libav helper implementation in a C translation unit; it
does not vendor or relabel that implementation as MIT.

Luma-owned glue is MIT. libplacebo is LGPL-2.1-or-later, libass ISC, and FFmpeg's
effective license depends on its distribution build; the existing system mpv
may be GPL. Final binary distribution must satisfy the applicable combined
licenses, notices, corresponding source and replacement/relink obligations.
Do not advertise the combined application binary as MIT-only.

## Current evidence

The decoder/clock/bridge module builds against Qt 6.7.3, FFmpeg 6.1 and libplacebo
6.338.2 locally. Its standalone test exercises actual FFV1/PCM and ASS media,
48 complete decoded frames, 384000 PCM bytes, retained AVFrame buffers, seek,
invalid input/track/seek rejection, cancellation, clock continuity, generation
rejection, 44.1-to-48 kHz resampler drain, actual timed subtitle pixels and
nested-playlist denial (793 checks). The timed subtitle test caught and fixed
ASS packets whose display duration exists only in AVPacket rather than
AVSubtitle. Fast CI requires the native dependencies and adds a real
ASan/UBSan/LSan decoder target without weakening the existing transport gate.
This is not yet native engine rendering or whole-player completion.
