# Native FFmpeg/`libplacebo` Engine (`NativeVideoEngine`) — Frozen under Route A

> **ROUTE A FREEZE NOTICE (2027-01-01):** `NativeVideoEngine` (`FFmpeg` + `libplacebo`, HDR-01) is **formally frozen** and **compiled OFF by default** (`ENABLE_NATIVE_PLACEBO_ENGINE=OFF`) in all default CMake presets, CI workflows, and x86_64 distribution packages under the [Route A Architecture Amendment (`ARCHITECTURE_BOTTOM_LAYER.md`, Section 11)](ARCHITECTURE_BOTTOM_LAYER.md#11-route-a-architecture-amendment--stock-vulkan-mpv-wayland-subsurface--nativevideoengine-freeze-2027-01-01). It remains **default-off** with **no new feature investment** and is **no longer an active HDR-01 flagship milestone**.
>
> Route A defines a three-tier playback matrix:
> - **Tier 0 (Target primary single-window Wayland path — planned Route A milestone)**: `WaylandSubsurfaceMpvHost` hosting unmodified stock Vulkan `mpv 0.42+ --vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --hwdec=vulkan` inside a `wl_subsurface` beneath the transparent Qt Quick matte Bento UI.
> - **Tier 1 (Isolated fallback path)**: X11 `--wid` and embedded OpenGL fallback for non-Wayland or constrained environments.
> - **Frozen**: `NativeVideoEngine` (`FFmpeg` + `libplacebo`, `ENABLE_NATIVE_PLACEBO_ENGINE=OFF` by default, no new feature investment).
>
> To audit or reproduce legacy native-engine behavior locally, explicitly opt in at configure time with:
> `cmake -S . -B build -G Ninja -DENABLE_NATIVE_PLACEBO_ENGINE=ON -DLUMA_REQUIRE_NATIVE_PLACEBO_ENGINE=ON`
>
> **Honest boundary & licensing note:** Combined LumaCinema binaries are **NOT MIT-only**. The sections below are preserved as the **historical HDR-01 verification record** and honest boundary specification for the frozen `NativeVideoEngine` baseline (Rec.709 / BT.1886 / 100 nits SDR via CPU decode; physical HDR scanout, Dolby Vision P7 FEL/RPU, native hardware zero-copy decode, and sub-100ms cold start remain unverified and out of scope).

As of the historical 2026-12-30/31 checkpoints prior to the Route A freeze, application selection, capability diagnostics, a persisted QML switch, and production controller fallback tests were connected. The archived evidence below distinguishes local software-GPU coverage from hardware and distribution qualification. `folia-major` remains on hold.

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
The worker is the sole owner of this synchronous decoder; no FFmpeg decode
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

`playback.videoDecoder` records the FFmpeg decoder name, the configured software
mode and the hardware configurations advertised by that decoder. Configuration
entries describe FFmpeg interfaces. Device availability and successful hardware
decoding require separate runtime evidence. The native Vulkan HIL probe records
the decoder alongside the GPU that presented the frame.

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

Luma-owned code is MIT unless the applicable source file says otherwise. The
`NativeLibav.c` translation unit defines `PL_LIBAV_IMPLEMENTATION=1` and includes
libplacebo's public LGPL-2.1-or-later libav helper implementation. The shared
`libluma-placebo-libav.so.1` helper exports only `pl_map_avframe_ex` and
`pl_unmap_avframe`, the two functions used by the renderer. The application is
consequently not accurately described by its own MIT license alone. Runtime
libplacebo is LGPL-2.1-or-later and libass is ISC. FFmpeg and libmpv effective
binary licenses depend on each distribution's build choices. CMake installs the
complete LGPL-2.1 text and upstream libplacebo, libass, FFmpeg 6.1.1 and mpv 0.42.0
notice files. Debian, Fedora and Arch metadata now declare the LGPL-2.1 helper
implementation. These changes are notice/metadata coverage, not a completed
per-artifact legal review.

System-package builds dynamically link distribution libraries, which must be
matched against their source packages and archive license records. Flatpak pins
private libplacebo, libass and mpv source revisions, while FFmpeg is supplied by
its runtime/SDK. The bundle still needs an auditable exact-build source and
replace/relink route. AppImage copies the media-library dependency closure from
its Ubuntu build host, so its included notices and corresponding-source records
must match those exact binaries. Neither the Flatpak nor AppImage obligations
are proven complete here. No package is advertised as MIT-only.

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

## Native rendering and Qt surface module

NativePlaceboRenderer maps actual reference-owned FFmpeg frames with the upstream
public libav helper, renders through libplacebo, and composites the real libass
bitmap. Tone/gamut algorithms, parsed executable custom shader hooks and display
ICC profiles are real GPU operations; invalid settings fail rather than being
reported as applied. Settings are prepared transactionally and a successful
new render clears stale errors. Error logging is protected across library threads.

The current output contract is Rec.709 / BT.1886 / 100 nits SDR. Untagged SDR
source reference white matches that target instead of accidentally tone-mapping
libplacebo's default 203-nit reference. HDR10 and HLG retain their source metadata
and are actually tone-mapped. This module does not claim physical HDR scanout,
Dolby Vision RPU/FEL, hardware decode or decode-to-display zero-copy.

OpenGL wraps the caller-owned FBO on Qt's current context, inside the existing
external-command and GL-state boundary. Vulkan creates a real libplacebo device
before scenegraph initialization and supplies it to Qt through
QQuickGraphicsDevice::fromDeviceObjects. The single graphics queue disables
asynchronous compute/transfer. Native Vulkan output uses a three-slot RGBA16F
ring with a 192 MiB surface budget. A libplacebo hold/transition and binary
semaphore wait precede Qt sampling. Actual afterFrameEnd post-render fences
retire readers; the same independently tested VulkanRingLifecycle protects both
native and legacy interop. Normal frames do not call glFinish or wait idle.
Resize/teardown may wait for the queue. Native objects outlive the Qt window
that borrows their device/instance, including failed startup attempts.

VideoViewportItem dispatches an active NativeVideoBridge through the existing
IVideoSurfaceHost. Ready and presentation counters follow successful Qt texture
import/node installation, never just a successful renderer call. Unchanged
paused frames reuse textures; resize re-renders the retained frame without
pretending to decode another frame. Failure reports are bounded per generation,
cannot republish an old texture as native readiness, and permit a genuinely new
generation to recover. The dormant native bridge leaves the default mpv path intact.

Diagnostics expose the FFmpeg stream labels in `playback.sourceColor` and the
decoded frame labels for the confirmed texture in `renderSettings.sceneGraphFrameColor`.
Vulkan backpressure keeps those labels tied to the reused texture. A failed
render, scene graph invalidation or playback generation change clears the
presentation evidence. The color regression checks both sources of labels,
and the Vulkan HIL probe requires BT.2020/PQ labels on the confirmed frame.

Run the Vulkan HIL probe with a readable local HDR10 file using
`scripts/luma-hil-check.sh --check-native-hdr --native-hdr-media '/path/to/clip.mkv'`.
Select explicit assertion modes with `--native-hdr-mode <modes>`
(`software-fallback`, `vaapi-dmabuf`, `output-color-space`, `physical-hdr-scanout`;
defaults to `software-fallback,output-color-space` while recording all four checks
distinctly and keeping unverified physical HDR scanout honest).
Omit `--native-hdr-media` to use the synthetic HDR10 fixture. The evidence
JSON and scorecard record the input kind, and the regular HIL matrix runs with
its synthetic fixtures in both cases.

The dedicated tests require real Mesa OpenGL and Vulkan, not mock render success.
The portable in-tree Xvfb launcher uses displayfd, blocks TCP listening, has
explicit startup/execution deadlines, and gives test processes a credential-free
environment. Cross-distro and sanitizer jobs install actual FFmpeg, font and GPU
test prerequisites. Existing transport/decoder leak gates remain enabled; GPU
ASan/UBSan tests do not claim whole-process LeakSanitizer certification.
The playback class, PCM output, controller routing and startup switch are separate
integration modules; rendering alone is not HDR-01 end-to-end completion.

Local Qt 6.7.3 / FFmpeg 6.1 / libplacebo 6.338.2 evidence: 802 renderer checks,
192 native OpenGL surface checks and 196 native Vulkan surface checks pass.
Surface tests exercise 24 real decoded frames, correctly oriented quadrants,
post transitions, paused reuse/resize, seek generations, invalidation/rebuild,
one failure notification and genuine new-generation recovery. Warm FD counts
are 10 to 10 (OpenGL) and 8 to 8 (Vulkan). The earlier complete player build and all
11 CTest targets passed, as did the retained independent legacy mpv pixel/state
pollution/paused/resize driver. These are software-GPU ownership and pixel
tests, not physical display/hardware/power certification. New-SHA cloud
Qt 6.7/6.12, cross-distro and GPU sanitizer results remain to be reconciled.

## Bounded playback buffers and ordinary PCM

NativeFrameBudget provides a pre-decode reservation and shared lifetime lease
with exact byte/frame retirement, including ownership retained by a consumer.
The subsequent engine must carry that lease into its queue, bridge and renderer;
the buffer module alone does not prove whole-engine or whole-process accounting.
The default decoded ownership limits are 192 MiB and ten reference-owned frames.
NativePcmRing is a fixed-capacity lock-free SPSC ring of 96000 stereo frames
(384000 bytes, two seconds). Neither a slow consumer nor a diagnostic reader can
overwrite unretired samples or report capacity underflow.

NativeAudioOutput uses real PipeWire 48 kHz stereo S16 output. Its own realtime
process callback has no allocation, mutex, or Qt signal, and it never invokes
process-global pw_deinit. Format readiness follows actual negotiation rather
than an inactive connection. Volume/mute operate on submitted samples. Pause
deactivates the stream and freezes its clock; seek/track changes must recreate
output rather than reset indices under a live realtime reader. The audible clock
estimate accounts for graph delay, queued/buffered stream frames and accumulated
paused time. Unsupported PCM discontinuities and target/server loss are explicit
failures for the engine's fallback boundary. This is not professional DSP,
exclusive/bit-perfect/DSD/HBR output, physical DAC timing or daemon reconnection.

Local tests pass 1999 buffer checks, including 250000 actual concurrent PCM
frames, consumer-held reservations and concurrent snapshot reads. The real
isolated D-Bus/PipeWire/null-sink capture measures peaks 10000, 5000 and zero
for unity, half gain and mute. Paused output has zero settled process callbacks;
a 250 ms resume advances the estimated clock by about 259 ms. EOF drain,
timestamp discontinuity rejection, target/server loss and twelve create/destroy
cycles (FD 5 to 5) pass. New strict ASan/UBSan/LSan and cross-distro runtime gates
are registered, not yet claimed as successful. Later WAV capture and real registry
target-loss checks preserve the same signal tolerance across PipeWire graph versions.
The production application now routes controller playback and fallback through this
engine, and a persisted default-off setting is connected.

## Native scheduling and session-control module

NativeVideoEngine implements IVideoEngine with one worker owning the synchronous
FFmpeg decoder. Coalesced worker notifications and a GUI precise single-shot
timer schedule bounded video and PCM queues. Settled pause has no polling timer
or continuing decode. Seek/track changes invalidate generations, cancel I/O and
recreate PCM output, never resetting SPSC indices under an active realtime reader.
Stop cancels and joins the worker, clears the bridge and leaves consumer-held
frame ownership accounted. EOF retains the final frame until stop.

The six-frame queue, two-MiB PCM queue (including GUI pending), 384-KiB PCM ring
and shared 192-MiB/ten-frame lease bound admitted ownership. A conservative
80-MiB reservation precedes decode and shrinks to actual owned bytes. The lease
lives in AVFrame opaque_ref, so real FFmpeg/library clones cannot bypass the
budget after wrapper destruction or reload. A preexisting opaque_ref is rejected,
not overwritten. The final release wakes the waiting worker outside the budget
mutex. FFmpeg get_buffer2 checks extent and the 64-MiB frame limit before actual
buffer allocation. Codec DPB, format probing, driver memory and total process RSS
remain outside this decoded ownership contract.

Real PipeWire audible estimates drive A/V scheduling, with monotonic fallback
when no audio remains. Volume/mute affect actual PCM. Known leading audio offsets
up to two seconds insert real silence. First-frame startup requires actual bridge
presentation acknowledgement; stale generations or late EOF acknowledgements
cannot restart playback. ASS seek retains bounded event history and deduplicates
packets. An uncached seek reconstructs at most five seconds; longer reconstruction
requires diagnosed mpv fallback, not silent subtitle loss. Unsupported hardware
decode and professional audio/features are not native capabilities.

Local tests pass 554 engine, 796 decoder and 2003 buffer checks, plus all 14 CTest
targets and the independent legacy mpv pixel/polluted-GL/paused-resize regression.
Actual AVFrame clones prove ten-frame consumer backpressure survives stop/reload
and final release wakes a new generation. Twenty open/stop cycles keep FD 5 to 5;
real stalled loopback HTTP cancels in about 110 ms. Actual PCM/ASS/track/seek and
0.35-second audio offsets are tested. Scheduler tests deliberately acknowledge
frames with a surface fixture: these are not combined renderer/controller E2E.
The new Fast engine target enables ASan/UBSan/LSan but awaits cloud verification.
The app still defaults to mpv. Application switch and controller evidence is
recorded in the later integration section.

## Actual Qt runtime surface capability probe

Opt-in bridge state separates enabled, probed, available and playback readiness.
Default-off does not initialize a native renderer. A render-thread probe uses
the actual Qt OpenGL context or checks the identical Vulkan physical device,
logical device and graphics queue installed before scenegraph startup. It
initializes libplacebo, allocates a small real target and verifies QRhi import
and QSG wrapping, without a fabricated media frame or presentation count.
Repeated repaint does not reprobe. Invalidation/rebuild revokes the old revision;
stale asynchronous results cannot revive it. Late Vulkan opt-in without the
shared startup device reports the restart requirement instead of changing WSI.
Probe availability is not successful playback, physical HDR or decode zero-copy.

The probe test exposed double ownership after createTextureFromRhiTexture.
The returned QSGTexture owns the QRhiTexture, as documented by Qt, so the local
QRhi owner releases only after successful wrapping; failure retains RAII cleanup.
No test or assertion was removed. Actual GL/Vulkan tests pass 210/226 checks,
including dormant default-off, real resource imports, late-Vulkan denial and
rebuild reprobe; warm FD counts remain 10 to 10 and 9 to 9. The updated decoder
bridge suite passes 807 checks. Complete build/all 14 CTest/legacy mpv pixels,
polluted GL, pause/resize pass. Fast and distro jobs retain JSON/pixel evidence.
These new-SHA cloud results are pending; 25f493d's Fast/cross-distro/headless
already pass, including the separate engine ASan/UBSan/LSan step. Application
selection and fallback were added in a later integration block. The 14-test
count and the other local counts here are historical snapshots.

## Application-integration checkpoint

The app has the default-off --native-video-engine flag and
LUMA_NATIVE_VIDEO_ENGINE=1 opt-in, startup-shared Vulkan lifetime and an actual
probe-only Qt host that cannot acknowledge media frames. The controller waits for
a unique mpv stop reply before native playback and retains the current resolved
target/proxy lease for fallback. Native presentation acknowledgement, basic
controls, mpv-compatible public track IDs, runtime compatibility guards and
separated capability/playback diagnostics are connected. The QML settings toggle
persists through Hub settings. An unset preference preserves the startup choice,
which defaults to mpv. Revert 71b9eeb to restore the earlier settings UI.
Settings restore applies saved playback preferences before the persisted engine
switch, so saved shader/display/audio settings are evaluated before native starts.
Vulkan opt-in requires the startup-shared device. If a running Vulkan scenegraph
cannot share that device, restart with `--native-video-engine` to opt in at startup.
Native tone/gamut changes are sent to libplacebo. The UI values `bt.2390` and
`bt.2446a` translate to libplacebo identifiers `bt2390` and `bt2446a` at the
renderer boundary.

At the earlier checkpoint, the full local build and all 14 CTest targets passed.
The production app rendered
FFV1 through native OpenGL (11 presented frames) and shared-queue Vulkan
(8 presented frames, engine libplacebo_native, shared_vulkan_queue). Default-off
H.264 self-test reports libmpv_gl_interop, 38 decoded/10 rendered frames and no
native request/probe/selection/activity. The retained mpv real-pixel, polluted-GL,
pause/reuse/resize regression also passes. These are short llvmpipe tests, not
performance, physical HDR, hardware decode or zero-copy certification.

The first controller fallback attempt exposed a stale mpv END_FILE event and
failed to restore presentation. The controller now isolates stale mpv events,
waits for the real mpv render context before fallback load, retries one failed
load, and preserves the native paused seek position through an exact mpv seek.
The production H.264 E2E verifies native presentation, tone/gamut changes that
remain native, no-op aspect writes, pause, seek to 3 seconds, queued mpv-only aspect,
subtitle-font and speed settings, mpv presentation recovery, paused state, and
position preservation after fallback. The latest full native-ON run passed 15/15
CTest targets and the latest native-OFF run passed 7/7. OFF validation uses the
switch-path configuration on a host where libmpv-dev still supplies native
development dependencies. The ArtCNN preset triggered an internal `copy_image`
assertion in the older libmpv during fallback load. Native shader admission checks
resolved files and size budgets. Renderer validation checks the hook stages.
The ArtCNN failure remains open for reproduction on supported libmpv builds.

The initial local CTest failure was a missing ffmpeg executable; installing the
matching FFmpeg 6.1 command-line prerequisite permits the unchanged tests to pass.
The tested old mpv internal Matroska demux rejects the FFV1 fixture's V_FFV1
CodecID; that failed default-path evidence is retained separately from successful
H.264 default-path validation, not hidden by altering native FFV1 tests.

The controller fixture selects H.264/MP4 when the FFmpeg CLI exposes libx264 and
VP9/WebM when it exposes libvpx-vp9 without libx264. Both codecs passed the same
native presentation and mpv fallback assertions on the local setup.

The Fast E2E now exercises native PCM and speed-triggered mpv fallback through an
authenticated Range source. The player reports a local admission counter while
the lease is held. The test checks that counter, one metadata probe, the active
stream count, progress and release at stop. The silent AAC fixture covers PCM
consumption and clock progression. Runtime results are tracked in the handoff.

**Frozen / Superseded Historical WIP (Route A):** Historical pre-freeze WIP items
(recorded before the 2027-01-01 Route A freeze and **not scheduled for further
investment** — superseded by the stock Vulkan `mpv` architecture) included a
complete audit of every runtime preference and native operation, controller
waveform capture and track changes, sanitizer coverage for the changed controller
path, long-run soak, and hardware HDR qualification. Physical HDR scanout, Dolby
Vision P7 FEL/RPU, native hardware decode, decode-to-display zero-copy, and
movie-performance claims remain unverified and out of scope for this frozen
engine.

## Wrap-up hardening and real RTX 4060 hardware evidence (2026-12-30)

- **Exact entry-scoped fallback suppression & CLI precedence**: `MpvPlayerNative`
  replaces the 250 ms blind event-suppression timer with exact `activeFallbackEntry`
  entry filtering so real `MPV_EVENT_END_FILE` / reconfig events for the fallback
  mpv session are never swallowed, re-validates native compatibility right before
  startup, and preserves `--native-video-engine` CLI opt-in (`cliOverride`) across
  Hub preference restore while letting explicit UI toggles override it.
- **Runtime setter & PipeWire DSP guards**: `MpvPlayerController` validates the
  new shader preset / custom shader budget before mutating state, rejects
  `toneMode="detail"` during transitions, and routes PipeWire DSP/exclusive/passthrough
  activation during native playback through `deferNativeUnsupported` instead of
  writing silently to dormant `m_mpv`.
- **PipeWire 1.6.12 transient relink resilience**: `NativeAudioOutput` adds a
  300 ms `pw_loop_add_timer` grace debounce (zero extra threads, zero RT callback
  allocations) so transient desktop WirePlumber `STREAMING -> PAUSED -> STREAMING`
  quantum renegotiations do not abort playback, while permanent route loss
  (<= 300 ms) and `onGlobalRemoved` still fail promptly. `test_native_audio.py`
  now isolates `HOME` and pins its test PipeWire graph/null-sink to 48 kHz so
  host audiophile 44.1 kHz configs do not trigger resampler phase drift (verified
  bit-exact `10000 / 5000 / 0` peaks across 3 consecutive runs).
- **Real hardware validation (CachyOS / Linux 7.4.0 / RTX 4060 Laptop 620.85.02 /
  KWin Wayland / PipeWire 1.6.12 / Qt 6.12.1 / FFmpeg n9.1 / libplacebo 7.387.0)**:
  - `scripts/luma-hil-check.sh --renderers native --leak-cycles 5`: 6/6 pass
    (`RHI: vulkan`, `interopSyncMode: external_semaphore_fd`, `FBO Copies: 0`,
    `Per-Codec Caps: vk:9 va:0 nvdec:14 v4l2:0`, 5/5 leak cycles exited 0).
  - Production `--native-video-engine --self-test --media h264_sdr_720p30.mkv`:
    `engine: libplacebo_native`, `backend: libplacebo_vulkan`, `softwareDevice: false`,
    `fboCopies: 0`, `renderedFrames: 80`, `presentedFrames: 80`, `droppedFrames: 0`,
    `audio.backend: pipewire_native_pcm`, `consumedFrames: 127800`,
    `estimatedDelayMs: 13.47`, `underruns: 0`, `position == clockPosition == 2.64852s`.
  - Full local suite: CTest `15/15`, Rust `luma-hub` `118/118`, isolated E2E
    `verify_e2e.py` `9/9` (including audible 440/880 Hz dual-track authenticated
    proxy switch + fallback and real mouse click on `nativeEngineToggle`).
- **Licensing & native-OFF gate**: Per-package licensing and LGPL compliance are
  documented in `docs/LICENSING_AND_COMPLIANCE.md`; `.github/workflows/ci-fast.yml`
  (`cpp-native-off`) enforces zero native `DT_NEEDED` ELF linkage via `readelf -d`
  and runtime `--self-test` verification (`compiled == false`). Physical HDR
  scanout, Dolby Vision RPU/FEL, native hardware zero-copy decode, `aarch64`
  packaging, and deep audiophile DAC/exclusive qualification remain explicitly
  out of scope for this milestone.

## HDR10/HLG live color controls, Dolby Vision fallback & clean native-OFF (`84c4692..8078cc4`, 2026-12-31)

- **Live HDR10 (PQ) & HLG tone/gamut pixel regressions (`luma_native_color_controls`)**:
  `tests/native_color_controls.py` runs the production player in isolated Xvfb
  on self-generated 10-bit BT.2020/PQ and BT.2020/HLG FFV1 color-bar fixtures
  (with explicit FFmpeg `setparams` color tags and 600 ms baseline stability
  checking), asserts live `spline` vs `bt2390` grayscale differences, gamut
  saturation differences with neutral preservation, monotonic HLG grayscale
  distinct from PQ under identical settings, and pixel return to baseline, while
  matching screenshots against applied scene-graph settings revisions (`samples.jsonl`
  and screenshots retained across Fast and Cross-Distro CI).
- **End-to-end color, decoder & engine diagnostics**:
  - `video.nativeEngine.playback.sourceColor`: stream-level primaries/transfer/matrix/range read by FFmpeg.
  - `video.nativeEngine.playback.videoDecoder`: opened FFmpeg decoder name, configured software mode, and advertised hardware configs (advertised configs do not claim active hardware decode).
  - `video.nativeEngine.renderSettings.sceneGraphFrameColor`: exact FFmpeg frame color tags for the texture confirmed by Qt's scene graph (preserved across Vulkan backpressure reuse, cleared on failure/invalidation/generation change).
  - `video.nativeEngine.renderSettings.sceneGraphEngine`: confirmed scene-graph engine identity (`libplacebo_native` / `libplacebo_native_opengl`).
  - General color diagnostics report `Rec.709 / BT.1886` rendering target when native runs without ICC, preserving probed panel gamut; `SettingsView.qml` displays distinct source (PQ/HLG) vs composed SDR output lines and hides them on mpv fallback.
- **Dolby Vision frame-level fallback (`04d259c`)**: `NativeMediaDecoder` checks
  FFmpeg frame-level Dolby Vision RPU / parsed metadata before publishing frames
  and triggers diagnosed mpv fallback even if container/stream headers omit DV.
- **Hardware Vulkan HDR10 HIL probe (`65a017d`..`de403b8`)**:
  `scripts/luma-hil-check.sh --check-native-hdr [--native-hdr-media <file>]`
  verifies hardware discrete/integrated Vulkan GPU (recording device UUID),
  >=10-bit BT.2020/PQ stream + presented frame tags, `sceneGraphEngine == libplacebo_native`,
  and the Rec.709/BT.1886/100 nits SDR output contract. Real RTX 4060 Laptop
  execution passed (`passed: true`, UUID `ef48281f8574a841ff7733d604211ce5`,
  `51` presented frames, `shared_vulkan_queue`, 10-bit HEVC `bt2020`/`smpte2084`
  stream and frame tags matched, `outputColorSpace: rec709_bt1886_100nits_sdr`,
  `physicalHdrActive: false`).
- **Clean native-OFF CI without native media dev packages (`1934a66`)**:
  `.github/scripts/stage-ubuntu-libmpv.sh` stages only `libmpv2` + extracted
  public `libmpv-dev` headers so `cpp-native-off` verifies `libplacebo-dev`,
  `libav*-dev`, and `libass-dev` are absent before configuring. The `5b2cabc`
  link regression (`NativeFrameColor::diagnostics()` referenced from
  `NativeVideoBridge::renderSettingsDiagnostics()` when `LUMA_HAS_NATIVE_PLACEBO=0`)
  has been guarded with `#if LUMA_HAS_NATIVE_PLACEBO` and verified locally via
  clean Native-OFF link + `readelf -d` zero native `DT_NEEDED`.
