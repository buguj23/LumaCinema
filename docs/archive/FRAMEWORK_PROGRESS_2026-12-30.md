# Bottom-layer framework verification

> **Status note (2026-12-31)**: This document is the archived 2026-12-30
> framework-phase verification log (`dc656dd` → `bb20b73`). Subsequent HDR-01
> native engine integration, live HDR10/HLG color controls, Dolby Vision
> fallback, native-OFF isolation, packaging provenance/Qt-SDK/ICU compliance,
> and current HEAD (`8078cc4`) CI status are tracked in
> [`HANDOFF_2026-12-30.md`](HANDOFF_2026-12-30.md),
> [`FINAL_PLAN_2026-12-30.md`](FINAL_PLAN_2026-12-30.md),
> [`NATIVE_PLACEBO_ENGINE.md`](NATIVE_PLACEBO_ENGINE.md), and
> [`LICENSING_AND_COMPLIANCE.md`](LICENSING_AND_COMPLIANCE.md).

## Cloud continuation and current mandate (December 30)

The user resumed cloud development and explicitly requests an experimental native
FFmpeg/libplacebo second engine, default off with the existing mpv path retained.
The final-handoff and deferred-engine sections below are historical snapshots,
not the current stop instruction. See HANDOFF_2026-12-30.md §0 for live status.
At bb20b73, Fast 52656677840 (all seven jobs, including transport LSan) and
Headless 52656677800 pass. Packaging 52656677836 fails for missing companion
runtime libraries on cache hits and a deprecated Flatpak runtime/unowned ID.
The current packaging correction retains every strict lint/test gate.
KDE's maintained qt6.12 SDK manifest declares the Freedesktop 26.08 base and
inherits codecs-extra:
https://github.com/KDE/flatpak-kde-runtime/blob/qt6.12/org.kde.Sdk.json.in .
The public Flathub org.kde.Sdk/x86_64/6.12 ref resolves to
5cf4fed44bfcc5ee8ad6c23b9668011c8fabf072fe49d15fa3293a5d539220d7.
No kde-6.12 image is listed in flathub-infra/actions-images; use the maintained
builder-lint base with explicit SDK installation rather than inventing a tag.

## Final handoff checkpoint (December 30)

The latest user instruction stops new feature development and requests only a
handoff. See [HANDOFF_2026-12-30.md](HANDOFF_2026-12-30.md) for the module inventory,
remaining risks, measured evidence, package artifacts and local continuation
commands. This documentation update changes no production code or test gates.

Actual code HEAD is 01912499c006eb616b162e4b52457b441a5dba3e, clean at takeover.
All four branch workflows on this exact code SHA are confirmed successful:
[Fast 52639222697](https://github.com/buguj23/LumaCinema/actions/runs/52639222697),
[Cross-Distro 52639222917](https://github.com/buguj23/LumaCinema/actions/runs/52639222917),
[Headless 52639222815](https://github.com/buguj23/LumaCinema/actions/runs/52639222815),
and [Packaging 52639222796](https://github.com/buguj23/LumaCinema/actions/runs/52639222796).
Fast includes both real-pixel surface regressions and authenticated
external/embedded stream transitions. Packaging confirms all five native packages,
Flatpak and AppImage, with real companion signal evidence for each native distro.
Tag-only publication did not run; no tag or release was created. The separate
ci-images.yml workflow is not registered in the queried GitHub workflows API and
has no verified branch run. A new documentation push will have its own runs;
these code-SHA results must not be relabeled as results of that new SHA.

The f7e958a/28797ed/223bcd7 Fast failures below are historical and remain useful
evidence. The scaler correction at 9d6e3c9 passed all four workflows and the current
code SHA passes them again. This closes those reported cloud regression failures
in the tested environments, not physical-GPU ring synchronization, native HDR,
DAC accuracy, whole-application leak checks or measured idle power. The ignored
50 ms ring fence timeouts and completion of subsequent Qt sampling remain open.
Existing nonblocking package lint and sanitizer coverage limits are documented
honestly in the handoff. Further audio tuning and frontend/lyric expansion remain
deferred. No further cloud development starts after the handoff is pushed.

## Scope and execution order

The December 30 user amendment supersedes audio-first work. Preserve the managed
audio implementation; prioritize capability grading, real engine/surface seams,
frame scheduling and idle power, bounded memory, extension/configuration contracts,
then unified diagnostics. Audio detail and visual/lyrics work remain separate
milestones. Never advertise a reserved interface as an implemented engine.

Only `refactor/bottom-layer-v2` is modified. No subagents, tags, releases, main
updates or history rewriting. Local heavy builds are avoided; compile/test/package
validation runs in GitHub Actions. Historical workstation benchmarks are not
cloud-host measurements.

## Resumed working tree

Actual starting HEAD was `dc656dd`, not `cfcdef8`. One unfinished range-cache
change was retained and completed rather than discarded. The earlier four
CamillaDSP capability/telemetry/license changes are already present in the
committed branch; audio work is not rolled back.

`5d275d1` fixes the three completed Cross-Distro job failures on run
52579645084. Those jobs failed before tests: dropping DAC override prevented
root from accessing the runner-owned Cargo home. Assign toolchain/cache
ownership to the actual test UID before dropping capabilities; retain all
unreadable-directory tests and their assertions.

## Range-cache implementation

The streaming proxy now writes borrowed `Arc<Vec<u8>>` slices instead of
allocating/copying each cached payload into another vector. A retained slice
keeps its storage alive across cache eviction/release. Close drains and aborts
both foreground and prefetch tasks, releases cached entries, and forbids restart
or readahead after close. Configuration and contiguous reads have explicit
limits; an upstream source cannot return more than its requested chunk length.

Validation: local Rust formatting and `git diff --check`; full Rust tests,
Clippy, portable SQLite and release build are cloud gates. The dedicated
`streaming_cache_reuses_payload_storage` test performs 256 actual 2 MiB reads
and an equal-size `to_vec` baseline, prints measured elapsed times, asserts
storage identity, one upstream fetch, LRU budget and release behavior. Its
timing is diagnostic, not a flaky relative-speed assertion or a claimed
whole-player RSS/zero-copy benchmark. Fast run [52580650341](https://github.com/buguj23/LumaCinema/actions/runs/52580650341)
passed all seven jobs. Its debug-build cache sample measured shared reads at
386 us and the copying baseline at 13,139 us for 256 x 2 MiB. Storage identity
assertions established zero payload copies, avoiding 536,870,912 copied bytes
in this microbenchmark. This is not a network-throughput or RSS measurement.

## Engine, capability and frame framework

`MpvPlayerController` now implements `IVideoEngine` rather than leaving a
disconnected declaration. Self-test video playback exercises the interface.
Hardware-decode and shader applications use the real embedded/external transports;
the external engine identity waits for observed `current-vo`, rather than
unconditionally claiming libplacebo. Native Placebo/subsurface playback remains
unimplemented. Runtime NVK profiles are no longer vetoed by a historical
H.264-only driver rule, and an unprobed 12-bit profile cannot inherit 10-bit
capability.

Direct HDR subscribes to mpv property changes, including output identity and
frame estimates, instead of issuing periodic full-state IPC polls. The real
mpv integration gate verifies initial events, pause, seek, idle event silence
and reconnect. No fake binary stands in for this gate.

Schema v1 gains additive capability grades with available/selected/active/reason.
DMA-BUF sharing, compositor ZERO_COPY, HDR transfer, presentation feedback and
Qt-owned WSI explicit sync remain separate facts. Protocol advertisement never
counts as successful activation. Physical HDR/color accuracy is still a HIL
gate.

Frame statistics use bounded stack scratch space instead of allocating per
query; cadence snapshots do not sort full statistics. Hardware-clock flags
are separate from protocol feedback. Invalid rates and out-of-order timestamps
cannot cause undefined numeric conversions or reverse the timing baseline.

Local controlled microbenchmark: GCC C++23 `-O2`, the same harness and Qt 6.4.2
Core runtime, 10,000 statistics queries over a 240-sample window. Baseline is
`61ff2be` FramePacer, not the historical workstation measurements. Five
interleaved baseline/current timings (us):

| Sample | Baseline | Current | Baseline allocations | Current allocations |
|---|---:|---:|---:|---:|
| 1 | 14,212 | 12,559 | 10,000 | 0 |
| 2 | 13,096 | 11,754 | 10,000 | 0 |
| 3 | 13,566 | 11,952 | 10,000 | 0 |
| 4 | 13,211 | 11,984 | 10,000 | 0 |
| 5 | 13,376 | 11,821 | 10,000 | 0 |

Both paths produced checksum 83,633.3. The allocation reduction is deterministic
and is a CTest assertion; timing is descriptive, with no speed-ratio CI gate.
These numbers do not measure player RSS, GPU latency, energy use or long-run
stability. Full Qt 6.7/6.12 builds and sanitizers remain cloud validation gates.

## Cloud dependency failures

Cross-Distro run 52580650323 failed before project compilation on Fedora/Arch
because Cargo still used the runner-owned shared home after DAC capabilities
were dropped. Use a dedicated test-owned CARGO_HOME and explicitly verify its
writability under the same capability restrictions, retaining every test.
openSUSE failed dependency downloads with HTTP 403/404; switch repository
transport to HTTPS, retaining signed metadata and every build/test dependency.
The same SHA's Packaging run 52580650327 passed all eight build/package jobs,
including both DEBs, both RPMs, Arch, Flatpak and AppImage; release publication
jobs are intentionally not triggered on this non-tag branch. Headless run
52580650350 also succeeded. New SHA verification must not inherit these results.

## Configuration and extension block

Schema v1 settings descriptors, bounded scalar validation, transactional batches
and three real profiles are wired through Rust RPC, SQLite, HubClient and the
settings page restoration path. Registered fields use actual player bounds;
legacy scalar keys remain compatible. Tests cover malformed inputs, profile
defaults, a real SQL abort/rollback and database persistence.

Shader manifests accept only `gpu-shader` permission, validate bounded real
assets and canonical-path confinement, then feed the embedded/external custom
shader transport. Diagnostics report selection, not unverified GPU execution.
Tests cover traversal, symlink escape and unsupported permissions. The CfL
alias/settings mismatch is fixed; the existing SSim resolver is now accepted
by the player setter. See [CONFIGURATION_EXTENSIONS.md](CONFIGURATION_EXTENSIONS.md).
Local Rustfmt and standalone Qt Core shader-manager syntax checks pass; full
Rust/Qt/QML/E2E validation remains the cloud gate.

## Paused-frame reuse and callback ownership

The scene-graph host reuses its existing software or GPU texture when libmpv
has no update and the pixel size is unchanged. UI post-processing parameters
still update the real material; resize and libmpv updates force rendering.
Schema v1 adds `video.renderedFrames` and `video.reusedRenderFrames` from the
surface host, not estimates inferred from FPS. E2E captures six paused A/B
split repaints, retains the original nonblack/standard/tone pixel assertions
and checks actual reuse/render counter deltas. This is a cloud gate, not an
assumed performance result.

The frame callback now owns an immutable shared snapshot instead of copying
`std::function` each dispatch. Pending render-update GUI events are coalesced.
The same GCC/Qt Core local microbenchmark measured five 10,000-dispatch samples:

| Sample | Copy baseline (us) | Snapshot (us) | Copy allocations | Snapshot allocations |
|---|---:|---:|---:|---:|
| 1 | 163 | 153 | 10,000 | 0 |
| 2 | 181 | 156 | 10,000 | 0 |
| 3 | 150 | 147 | 10,000 | 0 |
| 4 | 144 | 147 | 10,000 | 0 |
| 5 | 144 | 147 | 10,000 | 0 |

Both callbacks execute exactly 10,000 times, and clear prevents subsequent
invocation. The deterministic gain is allocation elimination; timings do not
establish a consistent speedup. Atomic shared pointers are not guaranteed
lock-free or wait-free. This does not measure whole-player RSS or energy.

### Hardware synchronization gate remains open

Review found that the existing Vulkan ring's 50 ms fence waits ignore timeout,
and its pre-sampling submit fence is not proof of completion of subsequent
Qt sampling. Changing the waits to zero alone would not fix that lifetime
problem; an immediate GUI retry would also risk a busy loop on a hung GPU.
That unfinished change was withdrawn, not advertised as a safe optimization.
A separate implementation must protect the actual end-of-frame queue reads,
handle device loss and bounded retry, and pass real GPU validation. Cloud
software-renderer tests do not exercise DMA-BUF hardware interop.
`zeroGlFinishStall` means no `glFinish` calls, not zero fence waits or certified
GPU resource safety. Native zero-copy/HDR hardware certification remains open.

## Aggregate hub memory and backpressure

Per-stream LRU bounds did not bound the sum of 64 registered caches. The proxy
now reserves each normalized cache's limit under the registry write lock. Its
aggregate ceiling is one eighth of startup `MemAvailable`, clamped to 8–256 MiB
(256 MiB when the metric is unavailable). Admission exceeding the byte or
stream limit returns an explicit capacity error; it no longer evicts an
unexpired playing stream to make space. Release and expired-entry pruning
return reservations and close the old cache before starting new audio preload.

Each cache limits distinct pending fetch tasks to 64, retaining singleflight
promotion and seek cancellation. Readahead stops at that limit; foreground
overflow reports backpressure instead of spawning another task. Concurrent
upstream fetches cannot exceed the cache's chunk capacity. `sources.proxy_stats`
adds real aggregate reserved/budget bytes, per-cache budget and pending counts.
These are cache reservations, not measured RSS or a cap on all process memory;
in-flight HTTP buffers, consumer-held slices, SQLite and decoded frames are
separate allocations. Cgroup-specific budgeting and idle TTL reclamation without
new registration remain later improvements.

The real authenticated loopback HTTP test races 16 registrations against a
64 KiB aggregate budget, requires exactly eight admissions, checks an existing
206 response after rejection, then releases and reuses the reservation. A
cache pressure test verifies 64 pending reads, explicit overflow and close
cancellation of every waiter. Rustfmt parses the implementation locally; full
Rust/Clippy/runtime gates run in cloud CI. No mock provider is shipped.

## Small empty-mount data protection

The historical BE-01 safeguard still allowed an empty custom mount with fewer
than three old records to erase progress and favorites. Directory names are not
mount evidence. Empty or unreadable roots now retain all existing records, even
one or two, regardless of path. Explicit media deletion remains available; an
intentionally emptied directory requires that action rather than destructive
inference from an empty scan. The regression exercises real SQLite progress and
favorites, a completely empty temporary directory and explicit deletion. Local
Rustfmt and diff checks pass; execution is a cloud Rust test gate.

## Shared OpenGL state and paused-frame regression

Takeover resumed at `03c56ae`, clean. Packaging run 52595192000 and
Cross-Distro run 52595191978 passed; Fast run 52595192015 failed the Qt 6.12
A/B assertion. Its actual `_ab_std.png` contains a black comb/wedge in the left
calibration panel, not merely a slow frame or an over-strict brightness budget.
The Qt 6.7 job passed on that SHA; software-renderer success is not deterministic
evidence of correct shared-state ownership.

The new paused-frame early return bypassed the old post-render OpenGL reset.
The libmpv [OpenGL API contract](https://github.com/mpv-player/mpv/blob/master/include/mpv/render_gl.h)
requires default GL state before **all** render-context calls (including update),
not just the render call. Qt scene-graph rendering can leave its own VAO, buffer,
scissor and blend state. Establish defaults before touching the shared context
and use a scope guard to reset it on every exit, including unchanged-frame reuse
and errors. Vulkan's separate EGL context is not reset through Qt's GL helpers.

Existing E2E brightness, nonblack and reuse-count assertions remain unchanged.
The calibration test additionally requires spatially uniform RGB samples in both
panels, allowing four quantization levels but rejecting the recorded black
corruption. This is a renderer fix, with no QML/configuration migration; reverting
its isolated commit restores the prior implementation. Full Qt 6.7/6.12, E2E
and cross-compositor validation is required on the new SHA.

## Container-aware cache admission

The startup cache budget now reads the current process's cgroup membership and
mount mapping, supporting cgroup v2 and the v1 memory controller. It walks the
visible hierarchy to include ancestor limits, memory.high reclaim thresholds
and current usage, then caps the existing host budget at one eighth of the
smallest remaining cgroup allowance. An exhausted known limit yields zero cache
admission, not an 8 MiB minimum that exceeds the container's allowance. Missing
usage under a known limit also fails closed. Unlimited/unavailable controllers
retain the bounded host fallback. Reads run once on a blocking worker, not on
the async runtime's streaming path; there is no memory-probe polling timer.

Default stream chunk/cache sizes shrink to fit the aggregate ceiling. Explicit
oversized profiles still receive capacity errors rather than evicting playing
streams. sources.proxy_stats adds nullable hostAvailableBytesAtStart and
cgroupHeadroomBytesAtStart; these are startup observations, not live RSS or a
guarantee against later memory-pressure changes. Limits hidden above a cgroup
namespace cannot be inferred. The budget governs cache reservations, not every
allocation or consumer-held buffer in the process.

Tests cover host-unit/overflow parsing, v1/v2 and escaped/namespaced mount paths,
ancestor and soft limits, exhausted/missing counters, and an actual authenticated
HTTP stream under a 16 KiB aggregate ceiling. Linux interface references:
[cgroup v2 memory](https://docs.kernel.org/admin-guide/cgroup-v2.html#memory),
[v1 memory](https://docs.kernel.org/admin-guide/cgroup-v1/memory.html), and
[proc mountinfo](https://man7.org/linux/man-pages/man5/proc_pid_mountinfo.5.html).

The five dependency-free memory-probe tests also compile and run locally with
Rust 1.90.0. The live probe reports its actual observations; it is not a memory
benchmark. Full hub integration, Clippy and release builds remain cloud gates.

## Deadline-driven stream reclamation

Expired entries now close their caches and return reservations even if no new
stream is registered. One reaper sleeps until the earliest actual expiry and
is notified when registry/request activity changes. It has no periodic tick;
an empty registry or exclusively active requests waits on notifications alone.
Request leases protect a response that outlives its TTL, and completing or
cancelling the last response restarts the idle allowance. Constant-time token
comparison and explicit release semantics remain intact. Connections are owned
by the listener task's JoinSet rather than detached forever on proxy teardown.

Integration regressions retain real caches beyond registry eviction to verify
zero resident chunks, zero pending fetches and refusal of further reads. Another
case holds two overlapping request leases across multiple TTL periods and checks
that only releasing the final lease permits reclamation. These exercise actual
authenticated loopback HTTP sources, not production stub providers. No measured
whole-process zero-wakeup or power claim follows from a timer-free idle design.

### Qt RHI command-state boundary

Fast run 52599698235 disproves that resetting native GL state alone solves the
image corruption: Qt 6.12 retains the same damaged calibration image and Qt 6.7
captures black video. Headless passes on that SHA; this does not supersede the
failing E2E evidence. No brightness or spatial assertion is relaxed.

Qt 6's scene graph also caches state in its RHI command buffer. Its documented
beginExternalCommands/endExternalCommands pair replaces Qt 5's window-level
reset for external rendering; the separate QQuickOpenGLUtils reset supplies
libmpv's default native state but does not invalidate the RHI cache. The shared
OpenGL path now brackets the entire external section with both mechanisms,
including paused reuse and error returns. The private EGL/Vulkan path is not
treated as Qt's shared OpenGL context. No upstream implementation is copied.
Sources: [Qt public contract](https://doc.qt.io/qt-6/qquickwindow.html#beginExternalCommands)
and [Qt 6.7 RHI implementation](https://github.com/qt/qtbase/blob/v6.7.3/src/gui/rhi/qrhigles2.cpp).
This remains subject to new-SHA pixel-level verification. Revert this isolated
renderer commit to restore the preceding path; no UI/configuration migration.

### Slow-client bounds

Active leases deliberately protect real responses, but must not let a stopped
reader pin a cache indefinitely. Loopback writes now have a 30-second progress
deadline per chunk/response header. An incomplete write closes the connection;
it is never reported as a successfully transmitted body. Header parsing uses a
single 10-second deadline for the entire header, so trickled bytes cannot reset
the allowance. A delimiter arriving past the 16 KiB limit is rejected as well.
Duplex backpressure/slow-header tests and a real TCP proxy-destruction test cover
these bounds without requiring a 30-second test sleep.

### Machine-readable E2E evidence

E2E artifacts now include measurements.json on success and failure, with the
commit SHA, rendering environment, observed memory/thread/timing measurements,
paused-render counters, calibration metrics and a best-effort pipeline snapshot.
Only measured stages are included; a failed early test cannot look like a
completed performance run. No process environment dump or credential is stored.
The calibration decoder has independent RGB/RGBA round-trip, differing-panel
and black-comb corruption tests in the Fast lint job. Existing visual and
resource thresholds remain unchanged.

## RPC pre-parser integer safety

Current-code review found a new concrete defect in the existing fast response-ID
scanner: decimal accumulation used signed int multiplication before validating
the range. A valid JSON number outside int range could trigger undefined behavior
before Qt's JSON parser rejected it. Checked accumulation now falls back to the
full parser without truncating/aliasing another pending ID. The existing real
Unix-socket unit harness receives 32-bit-overflow, 64-bit and 80-digit IDs followed
by a valid response, requiring exactly one correct callback on the same socket.
The normal CTest and ASan/UBSan jobs execute this regression.

Local GCC C++23, Qt Core 6.4.2 and UBSan reproduce signed overflow at
2147483640 + 8 in the exact baseline function extracted from 53e7b7e. The same
harness against the corrected function passes all four oversized IDs, INT_MAX,
an ordinary valid ID and a nested result ID without a sanitizer report. This is
a targeted function regression, not a claim that the complete player has no UB.

## Render result diagnostics

The surface host previously ignored libmpv's render return value and counted
failed calls as rendered frames. Failed renders no longer publish a new slot
or advance the shared-GL write index, record renderFailures/lastRenderError and
emit a warning only when the error changes. Schema v1 adds those fields and
surfacePixelFormat; failed rendering cannot claim active DMA-BUF presentation.
The software upload path no longer reports sharedGpuFrames merely because its
one-slot CPU image exists. E2E retains player-state and pipeline evidence and
requires zero render failures for the calibration/reuse test.

On a11295a, Qt 6.12 E2E and all four Cross-Distro jobs pass. Qt 6.7 still captures
black video, including the earlier SMPTE capture; zero crimson in a black image
is not positive color evidence. The calibration nonblack gate correctly fails,
and investigation continues. Hardware interop safety and physical HDR remain
open; these diagnostics are not hardware certification.

## Deterministic E2E assets and shared first-frame telemetry

The E2E playlist no longer fetches a deliberately nonexistent example.com logo.
Its existing loopback fixture server serves the actual in-tree SVG, with an HTTP
regression checking MIME type, length and payload. The full E2E now asserts the
canonical qmlErrorCount is zero rather than allowing network image warnings to
hide among selected stderr markers. Four local image/fixture tests pass.

First-frame timing previously connected its signal only inside --self-test,
leaving the same diagnostic permanently -1 in normal verification mode. The
shared report now subscribes independently of that mode, and full E2E requires
an observed timestamp. This is startup-to-first-render telemetry, not measured
display latency. Qt builds and runtime checks remain cloud gates.

Fast run 52606549849 on b26065e fails the nonblack calibration on both Qt
versions; the earlier Qt 6.12 passes are not proof of a deterministic fix.
Cross-Distro and Headless pass. Full run-log archives remain downloadable even
when one Azure artifact-storage endpoint times out. E2E now also emits bounded
player/render/process evidence in failure logs, retains the fixture player's
stderr, and enables existing mpv/Qt/Mesa diagnostics in CI. It requires observed
video dimensions as well as loaded/paused status; pixel thresholds are unchanged.

## Multi-adapter extension negotiation

Startup no longer assumes a scored discrete GPU is the device Qt chooses. Qt
honors QT_VK_PHYSICAL_DEVICE_INDEX/software preference and otherwise may select
another enumerated adapter. Candidate interop extensions are now the union of
the desired extensions observed across enumerated devices. Qt filters them
against its actual selected device before creation; the ring still requires
real functions, matching devices and successful resources. Availability is not
reported as activation. This avoids hiding an integrated adapter's supported
features merely because a different discrete adapter scored higher.

Source review: [Qt 6.7 Vulkan device selection and extension filtering](https://github.com/qt/qtbase/blob/v6.7.3/src/gui/rhi/qrhivulkan.cpp).
No Qt implementation was copied. Cloud Vulkan/software fallbacks exercise this
configuration path; a real hybrid-GPU validation remains a hardware gate.

## Native verification artifact retention

Packaging run 52606549933 on b26065e passes every native and optional package
job. Its Fedora/openSUSE logs contain the real CamillaDSP gain/cleanup/cycle
results, but RPM's automatic rmbuild deletes the test artifact directory before
upload. CI now directs that existing harness's output to the checkout rather
than the disposable RPM build tree, and treats missing RPM evidence as an error.
No audio implementation or assertion is changed.

The Fedora run measured PCM peak 10000 -> 2512 at -12 dB, plus bypass, disable,
process crash and source/target disappearance. Twelve restart cycles retained
35 FDs, with driver RSS 27280 -> 27824 KiB. openSUSE retained 34 FDs with RSS
80436 -> 81312 KiB. These short driver tests are not full-player or DAC/latency
measurements. The installed companion reports 4.1.0-alpha.1 (0f5d56a).

### Bounded surface tracing

609336f's failure evidence confirms loaded video dimensions, successful libmpv
render calls, RGBA16F surfaces and zero QML errors on both Qt versions, but black
composited video. LUMA_SURFACE_TRACE=1 opts into at most 64 one-pixel FBO reads
per surface instance, logging actual center RGBA and GL error status. This is a
diagnostic readback that can stall the GPU, disabled by default; do not use its
timings as production performance evidence. E2E temporarily enables it to isolate
decoder/FBO content from composition without weakening image assertions.
No QML or configuration migration is involved; revert the isolated diagnostic
commit to remove the tracing hook.

4d7e13e's Qt 6.7 E2E passes all pixel/reuse checks; Qt 6.12 fails, with every
traced FBO center at RGBA 0/0/0/255 and GL error 0, including the flat calibration
clip. The black content therefore exists before Qt samples the imported texture.
The Qt reset helper does not reset face culling, although RHI pipelines modify
it and libmpv expects default GL state. Disable culling explicitly at the shared
context boundary; opt-in tracing records the inherited value to verify this
hypothesis in the new run. This is not yet a claimed all-platform resolution.

### Real shared-state regression

493ed2f's Fast E2E jobs pass on both Qt 6.7.3 and 6.12.1; its Cross-Distro
52612105502 and Headless 52612105521 also pass. One successful iteration does
not yet prove the intermittent failure resolved; Packaging and the Fast
sanitizer job are still running at this checkpoint.

A new BUILD_TESTING executable runs the production VideoViewportItem with a
real libmpv decoder, a generated YUV4MPEG calibration clip and both production
presentation materials. Its subclass deliberately enables front-and-back
culling, one-pixel scissor, depth testing, a zero color mask and zero blending
immediately before each production scene-graph synchronization. Actual window
pixels must stay nonblack/uniform, twenty paused repaints must reuse textures
without rerendering libmpv, and resizing must render a valid new surface.
The two Fast E2E jobs run this independently of the existing full-player test
and retain screenshots. Neither pixel thresholds nor the original E2E assertions
are relaxed. Compilation/execution of the new executable is a cloud gate;
local checks cover YAML, image-fixture tests and diff/credential review.

## Stream admission failure propagation

Resume checkpoint: local HEAD 2ef8900 with three unfinished stream-resolution
files; remote 493ed2f has **all four** primary workflows successful, including
Fast 52612105352 and Packaging 52612105376. These results do not validate the
new regression executable until it runs on the new SHA.

HubClient now preserves JSON-RPC error codes, rejects malformed/empty stream
results and propagates capacity, transport and business failures. Only an
explicit method-not-found (-32601) response permits older-hub header resolution;
that legacy request must itself succeed. The player stops the old decoder and
keeps the failed request/error available for retry instead of directly loading
the upstream URL after proxy admission failed. This preserves the hub's cache
backpressure decision. Intentional direct HLS/live/non-range behavior remains
the hub's responsibility; legacy header compatibility does not satisfy the
modern credential-only-in-hub guarantee.

Real Unix-socket regression covers rejected capacity, invalid RPC, malformed
success, legacy success/failure, valid proxy and connection loss. Test callback
state is owned so an unexpected timeout cannot create a dangling capture.
Local YAML, image-fixture and diff checks pass; Qt compilation, runtime and
sanitizers are cloud gates. No frontend or configuration migration is involved.

## Shared stream ownership across playback transports

Cold external playback now uses the same asynchronous hub admission as embedded
playback. The session retains the original upstream identity separately from the
short-lived playback URL, so returning from a cold external launch reacquires a
valid lease instead of replaying a just-released proxy URL. Loopback upstream
servers are resolved normally; a hostname alone is not evidence of our proxy.
Stale callbacks release their successful lease, and global stop/replacement/
teardown suppress the launcher's return-to-embedded callback. Application quit
releases the active lease before flushing the hub RPC queue. Diagnostics expose
only phase and a proxy-active boolean, never the token or upstream credentials.

Fast E2E adds a real authenticated HTTP Range server, actual hub and external mpv,
cold external -> embedded -> seek -> external transitions, upstream-auth checks,
one-live-lease checks and zero leases after stop. This is a cloud gate, not yet a
claimed pass at commit time. Python compilation and existing pixel-fixture tests
pass locally. Live/non-range streams and older-hub header compatibility still
permit direct playback; the earlier UI resolveAndPlay header API also remains.
The strict credential confinement claim applies to the modern proxied path,
not all legacy playback entry points. No frontend layout/configuration changed.

## Surface regression follow-up

Fast run 52619761577 passed both full E2E scenarios, unit tests and ASan/UBSan,
but the new independent surface regression exposed Qt 6.12 black output and
Qt 6.7 paused resize failure. These are open failures until the new run passes.
Qt's resetOpenGLState implementation resets color/depth/blend/scissor state but
does not reset cull-face selection or winding (checked in Qt 6.12.1 upstream
src/quick/util/qquickopenglutils.cpp). The external render boundary now restores
the full culling baseline on entry and exit. Resize failure captures and bounded
FBO trace are retained so an unsuccessful fix remains diagnosable. Pixel/reuse/
resize assertions are unchanged.

92c1284 built and passed CTest/sanitizers on both Qt versions, but Fast
52621474988 still fails. Qt 6.12's independent surface regression passes;
Qt 6.7's resized FBO itself reads black with no GL error, and both full-player
pixel gates fail before the transport regression is reached. Culling restoration
alone is therefore not a demonstrated fix. A failed independent surface run now
records an additional apitrace and compressed call dump, preserving the original
exit status even if diagnostic capture succeeds. Trace files are CI artifacts,
not production instrumentation or performance measurements.

The pending-resolution phase also rejects old embedded file/end/pause phase
notifications. A held real upstream HEAD request exercises the launch guard
before admission completes; the fixture then releases the response normally.

f7e958a's Fast 52622818676 still fails pixel checks; Cross-Distro 52622818623
and Headless 52622818743 pass. Diagnostic apitrace attempts to load mpv program
binaries (for example call 3267), rejects them with GL_INVALID_ENUM/link false,
then source-compiles and obtains valid calibration pixels. This is evidence for
isolating persistent program caching, not proof of a specific Mesa defect.
Embedded libmpv now disables its disk program cache while retaining in-memory
compiled passes; the same production option is exercised by the real surface
test. No user's cache files are deleted. Cold shader-creation cost is unmeasured.

The trace also exposed a test race: the reuse baseline was read after requesting
a repaint, so a fast render could finish before the baseline was sampled. Read
the baseline first. The production renderer now uses MPV_RENDER_UPDATE_FRAME,
not the mere arrival of an update callback, to identify frame work. Callback
wakeups still service mpv update work; resize/first-surface rendering remains
mandatory. Existing pixel and exact paused-render-count assertions remain.

28797ed disproves the shader-cache hypothesis: Qt 6.7's diagnostic trace still
captures black output with disk caching disabled. Restore the existing cache
policy; keep the independently valid update-flag and test-order corrections.
The next trace retains the first 8000 calls' input blobs to inspect actual plane,
uniform and vertex uploads rather than guessing additional GL defaults.

The new real transport scenario now reaches launch on Qt 6.7 and exposes an
independent fallback defect: external gpu-next rejects the detected lavapipe
device unless gpu-sw is explicitly permitted. Carry actual software-renderer
capability into launch parameters, enable that mpv fallback only for this case,
and use CPU decoding. Hardware routes retain their existing device guard.
This is capability-driven behavior, not a distro/CI-name special case.

## Continued Fast failure audit at 223bcd7

Actual takeover HEAD was 223bcd7, clean. Fast
[52626102002](https://github.com/buguj23/LumaCinema/actions/runs/52626102002)
passed Rust, both Qt CTest builds, static checks and ASan/UBSan, but failed the
Qt 6.7 real surface regression and both authenticated transport scenarios.
Packaging 52626102073, Cross-Distro 52626102097 and Headless 52626102034 succeeded.
These results do not establish a reliable shared-GL implementation.

The transport failure is independently explained by mpv 0.37's
[Vulkan context implementation](https://github.com/mpv-player/mpv/blob/v0.37.0/video/out/vulkan/context.c):
its pl_vulkan_params does not assign allow_software from gpu-sw. mpv 0.40
[does pass it](https://github.com/mpv-player/mpv/blob/v0.40.0/video/out/vulkan/context.c).
The libplacebo v6
[public device selection contract](https://github.com/haasn/libplacebo/blob/v6.338.2/src/include/libplacebo/vulkan.h)
explicitly says a device name/UUID overrides the software-device guard. Pass the
actual probed Vulkan device name for the software route, keeping CPU decode;
when Vulkan is absent, select external OpenGL with the software-device allowance.
No vendor, distro or CI-name branch is involved. Source was inspected for API
behavior only; no upstream implementation was copied.

Local color/image tests, Python syntax and diff/credential review are the
available lightweight gates. The existing real authenticated HTTP, hub, player
and external mpv transport test remains the execution gate in both Qt E2E jobs;
unit assertions alone cannot prove a successful external launch.

## Presentation telemetry integrity (continued takeover)

Actual resume HEAD is bcb012d with unfinished frame telemetry and diagnostic
replay changes. Its Packaging 52629863503, Cross-Distro 52629863509 and Headless
52629863464 pass. Fast 52629863557 passes the full E2E on both Qt versions,
including the authenticated external/embedded proxy transitions; the independent
Qt 6.7 surface test still captures black video. This failure remains open.

FramePacer now retains every finite positive interval, including gaps >=500 ms,
rather than silently dropping the largest stalls from p99/max. Stale/equal
presentation timestamps are rejected before changing scanout/clock/refresh
evidence. ZERO_COPY reflects the latest accepted presentation rather than a
majority of old frames. Schema v1 adds maxFrameMs, frameTimingSampleCount,
longFrameIntervalCount, outOfOrderFeedbackCount and frameTimingSource. The window
remains bounded at 300 samples; gap/stale counters are cumulative until reset.
Intervals may include intentional inactivity and are not GPU execution times.

External playback clears embedded-only measurements in the report: the external
process has no measured presentation timestamps/render counts/interop state here.
Its real decoder/drop/output telemetry is retained. The authenticated transition
test requires this separation after an embedded-to-external switch.

Local GCC C++23 -O2 -Wall -Wextra -Werror with Qt Core 6.4.2 executes the production
FramePacer and exact cadence/presentation regressions from bottom_layer_tests.cpp
(including 800 ms gap, stale flag/refresh changes and reset): pass. Full Qt player,
JSON and transport tests remain cloud gates for the next SHA. No frontend layout
or configuration migration is involved.

## Embedded scaler memory initialization evidence

Resume HEAD is 92f6e98 with an unfinished embedded scaling policy and diagnostic
replay. Fast [52632364572](https://github.com/buguj23/LumaCinema/actions/runs/52632364572)
fails the independent surface regressions; Cross-Distro 52632364710 and Headless
52632364647 pass. The old green runs do not supersede the current pixel failures.

The retained Qt 6.7 trace from 28797ed contains a concrete upstream input defect:
call 3514 uploads a 2 x 256 RGBA16F scaler LUT, with 2048 source floats, including
162 nonfinite values. Each row has six initialized taps and two padding floats;
the first rows have NaN in the seventh channel. mpv 0.37's
[LUT allocation](https://github.com/mpv-player/mpv/blob/v0.37.0/video/out/gpu/video.c)
uses uninitialized storage rounded to RGBA rows, while its
[weight generator](https://github.com/mpv-player/mpv/blob/v0.37.0/video/out/filter_kernels.c)
writes only the actual taps. Linear sampling can mix adjacent packed texels and
propagate NaN into used channels. This is stronger evidence than the previous
program-cache hypothesis, but still needs new-SHA runtime confirmation.

Embedded libmpv now uses ewa_lanczos for scale, cscale and dscale. Its scalar
radial LUT avoids the separable RGBA padding while preserving antialiased
scaling. The independent real-decoder test uses the same policy and requires
valid pixels through paused upscaling, downscaling and return to native size.
External gpu-next has its own scaler implementation. No upstream code is copied.
The CI surface test uses MALLOC_PERTURB_=1 to stop depending on zeroed allocator
reuse; failure replay retains raster-state/framebuffer evidence and the original
test exit status. All existing pixel, paused-reuse and full E2E gates remain.
No frontend layout or configuration migration; revert the isolated commit to
restore the preceding scaling policy. EWA cold/steady GPU cost is unmeasured.

## Precise decode profile admission (single-session continuation)

Actual resumed HEAD is 9d6e3c9 with two unfinished decode-policy files. Fast
[52634510971](https://github.com/buguj23/LumaCinema/actions/runs/52634510971),
Cross-Distro 52634510975 and Headless 52634511068 succeed on that SHA, including
both full E2E and independent real-pixel surface regressions. This closes the
latest reported Fast failure at that SHA; it does not certify physical GPU
interop. Packaging [52634511202](https://github.com/buguj23/LumaCinema/actions/runs/52634511202)
also succeeds: all eight build/package jobs pass. Tag-only publication jobs are
not triggered on this branch; no release or tag is created.

The retained policy changes distinguish 10/12-bit failure keys, reject depths
without probed profiles, and require AV1Profile2 for 12-bit AV1. H264High10 and
VVCMain10 cannot admit 12-bit input. HEVCMain12 remains usable when explicitly
reported. The H.264 Vulkan 8-bit/Hi10P guard already exists; the additional
Vulkan helper correction rejects unprobed 9-bit inputs instead of treating
them as 8-bit. No hardware backend is enabled merely from a codec name.

The current [libva profile enum](https://github.com/intel/libva/blob/master/va/va.h)
was fetched from the primary repository: HEVCMain12=23, H264High10=36,
VVCMain10=37, VVCMultilayerMain10=38, AV1Profile2=39. Only API facts were used;
no upstream implementation was imported. Profile/chroma/size limits and
NVDEC/V4L2 per-format probing remain further work, not implied by this fix.

Local GCC C++23 -O2 -Wall -Wextra -Werror with the isolated Qt Core 6.4.2
runtime executes the production planner and exact decode regression body plus
the Vulkan helper boundary cases: 27 assertions pass. Full CTest, both Qt
versions and sanitizers remain the new-SHA cloud gate.
No frontend or configuration migration is involved.

## Authoritative Vulkan/EGL adapter pairing (continued single-session review)

Actual starting HEAD for this continuation was 1b0107e, clean. The preceding
9d6e3c9 has all four branch workflows successful; the current HEAD also passed
both complete Qt E2E scenarios, Cross-Distro and Headless before this change.
The old 223bcd7/28797ed/f7e958a failures therefore remain historical evidence,
not the current branch's result. New changes need their own cloud validation.

Current-code review found that VulkanRingInterop's supposedly deterministic
pairing still accepted the highest-scoring EGL device using renderer-name or
vendor similarities, even with no matching UUID/DRM node. Two identical GPUs
can therefore select the wrong EGL context. Pairing now requires a nonzero
exact UUID or the same known DRM render/primary device number. Contradictory
comparable IDs reject sharing; all-zero/one-sided evidence is not a match.
EGL device extension matching uses whole tokens, avoiding the render-node
extension name falsely implying support for the primary-node query. Regular
files cannot masquerade as DRM nodes. The existing software-upload fallback
remains the real rendering path when sharing cannot be verified.

The explicit EGL_DRM_RENDER_NODE_FILE_EXT query supports systems where the
render node is accessible but the primary node is not. The older
EGL_EXT_device_drm endpoint may return either; it is classified against the
known Vulkan device numbers. Source: the Khronos
[EGL_EXT_device_drm_render_node specification](https://github.com/KhronosGroup/EGL-Registry/blob/main/extensions/EXT/EGL_EXT_device_drm_render_node.txt).
Only API/interface facts were used; no upstream implementation was copied.

Schema v1 adds video.interopFallbackReason from the actual surface failure,
also used as the DMA-BUF capability reason. It cannot advertise activation
while reporting fallback, and external playback excludes this embedded-only
reason. Eleven production identity boundary assertions are included in CTest.
The exact test body also compiles locally with GCC C++23 -O2 -Wall -Wextra
-Werror. ASan/UBSan executed all assertions, but local LeakSanitizer terminates
with its documented ptrace limitation; this is an environment failure, not a
successful leak check. Standalone UBSan is the local execution gate; full Qt
compilation, rendering and distro validation run in cloud CI. Physical hybrid
GPU pairing and synchronization remain HIL gates, not proven by these tests.
No frontend layout/configuration migration is involved.

## Native libplacebo engine and upstream fork decision

A second FFmpeg/libplacebo engine can improve ownership of presentation, HDR
metadata and frame queues, but importing or forking a renderer does not supply
demux/decoder state transitions, clocks, subtitles, output device matching or
Wayland surface ownership. Current ring sampling-lifetime concerns must be
resolved and tested before extending the native GPU path. I therefore retain
the real engine/surface seam and external gpu-next now, and defer a native
engine until its resource lifecycle and physical-GPU validation can be owned.
No placeholder engine is advertised.

Do not fork libplacebo at this stage: no demonstrated missing public API or
required renderer fix justifies a downstream maintenance branch. Depend on its
LGPL public interface when the second engine is implemented, with independently
written integration and its own redistribution notices. mpv/FFmpeg forks are
also unnecessary. The measured old-mpv scaler issue is handled by a validated
public configuration, without copying GPL implementation. libmpv's absent
caller-owned Vulkan API remains a real boundary. This decision does not claim
native Dolby Vision P7 FEL, physical HDR accuracy or end-to-end zero-copy.

## HTTP range integrity and credential-safe failures

Review of the real HttpByteSource found that any HTTP 206 response was accepted
without validating Content-Range. A server returning another offset, a short
body or a changed file length could silently poison an aligned cached chunk.
Read responses now require the exact requested start/end, a consistent known
total and the complete bounded body. Oversized chunked bodies and truncated
reads fail before cache insertion. A 416 within known metadata is an error,
not fabricated EOF. Metadata accepts an empty resource only with bytes */0.

Requests use Accept-Encoding: identity, and nonidentity responses are rejected
so HTTP byte coordinates cannot be confused with compressed representation
bytes. Strong metadata ETags are sent as If-Match; changed response ETags are
rejected. Servers without a strong validator still cannot provide full entity
immutability guarantees; reopening is needed when the resource changes. The
bounded offset-zero prefix fallback for a server returning 200 is retained.
End-coordinate arithmetic also avoids underflow at u64::MAX.

reqwest errors are formatted after without_url(), preventing the original
authentication query from escaping the hub via probe/read failures. Real
loopback HTTP tests exercise HEAD + range GET, outgoing identity/If-Match
headers, clamped EOF reads, thirteen invalid response/connection cases, valid
200-prefix behavior and empty/nonempty metadata probes. These tests run in the
existing Fast and Cross-Distro cargo suites, not a fake production provider.

Local Rustfmt parses/formats the complete implementation, and the exact
production Content-Range parser plus its boundary test compiles/runs with the
isolated Rust 1.90 toolchain (-D warnings). Full reqwest/Tokio execution remains
the new-SHA cloud gate. No throughput/energy benefit is claimed for integrity
validation, and no frontend/configuration changes are involved.
