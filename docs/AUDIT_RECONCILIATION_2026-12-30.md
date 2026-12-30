# LumaCinema Historical Audit Reconciliation Matrix — 2026-12-30

> **Code Baseline Verified**: `refactor/bottom-layer-v2` @ `HEAD = b108697` (strictly inspected via `git show b108697:<path>` & `git grep ... b108697`; zero unverified historical commit-title claims).
> **Historical Sources Reconciled**:
> 1. **Report 1 (`R1`)**: `LumaCinema_全维度深度问题审计报告.md` (baseline `b094526`, 2026-12-24 — 209 items across 19 dimensions)
> 2. **Report 2 (`R2`)**: `LumaCinema_深度审计与质感性能升级报告_2026-12-25.md` (baseline `51210b0`, 2026-12-25 — P0/P1 perf, runtime bugs, 10-bit color, LUFS, SSRF/MCP, scale ceilings, scanner/DB)
> 3. **Linux Ecosystem Audit (`LNX`)**: `docs/DIAGNOSTIC_REPORT_2026-12-28.md` (`LNX-01`..`LNX-21`, baseline `2bae56f`, 2026-12-28)
>
> **Verification Boundary**: "Verified Fixed" requires concrete code/test evidence at `b108697`. Cloud headless CI (`ci-fast.yml`, `ci-distro-matrix.yml`, `ci-headless-matrix.yml`, `ci-packaging.yml` on `0191249`) proves compilation, unit/integration tests, real-pixel software OpenGL/Vulkan surface tests, and PipeWire signal routing — it does **not** certify physical GPU DMA-BUF interop, physical HDR display accuracy, or hardware DAC bit-perfect latency.

---

## 0. Post-Wave 3A Closure Update

### Current pause checkpoint — HDR-01 stays open

Ana's latest 13:04 instruction supersedes the earlier continuous-development
mandate: pause cloud development, preserve and verify in-flight changes, update
handoff, commit/push only refactor/bottom-layer-v2, then stop. No new module or
linux.do work; folia-major integration/absorption is explicitly on hold.

The previously uncommitted controller/startup integration is preserved as WIP:
default-off CLI/environment selection, actual Qt probe host, mpv stop acknowledgement,
native controls, proxy-lease routing and separate native diagnostics. Local full
build/all 14 CTest targets pass without weaker assertions; actual application
GL/Vulkan native playback, default-off H.264 mpv and retained legacy pixel/state/
pause/resize regression are verified. The first CTest attempt lacked the ffmpeg
executable; installing the matching verification prerequisite fixes that environment.

The actual H.264 controller test verifies native playback and paused seek to 0.35s,
but speed-triggered native-to-mpv fallback fails: selection/transition/actions clear,
yet sessionPhase becomes error and hasVideoFrame does not recover within 8s.
True JSON invariants do not establish successful fallback. Runtime unsupported
setters/DSP guards, configuration UI, authenticated-proxy/PCM controller E2E,
compile-OFF build and soak remain open. HDR-01 is not closed or fully delivered.
Native output remains Rec.709/BT.1886/100 nits SDR, not physical HDR certification.

All four workflows on 7dd0a567d9bc61d686e5a194cc4b7d5319410868 are independently
verified completed/success (Fast 52682067646, distro 52682067744, headless
52682067636, packaging 52682067621). The pause-checkpoint SHA needs its own CI
results; those prior green runs do not certify the newly preserved integration.
The following implementation records and tables retain their historical baselines.

Wave 3A changes are now committed on `refactor/bottom-layer-v2` (see `git log` after `b108697`). Escalations above that were addressed in Wave 3A:
- `HANDOFF §6 #6` (Vulkan ring 3-slot read retirement, timeout backpressure, device-loss teardown) — **fixed** in `fix(vulkan): protect 3-slot hardware ring reads...` with `player/tests/vulkan_ring_tests.cpp` (329 checks, dual-GPU RTX 4060 + Intel UHD, Qt 6.7/6.12, ASan/UBSan).
- `BE-12` (poisoned-mutex SQLite ROLLBACK), `QUAL-05` (private Unix socket dir/mode), `TM-05` (CPU HDR linearize before scale) — **fixed** in `feat(hub): add config migration...` with regression tests.
- `HANDOFF §2,§7` decode capability gaps (chroma, coded extent, NVDEC/VA-API/V4L2) — **fixed** in `feat(decode): probe exact chroma/bit-depth/extent caps...` with `player/tests/decode_probe_tests.cpp` (97 checks).
- `DEL-01` / packaging supply-chain gates — **fixed** in the packaging commit (fail-closed CamillaDSP notices + strict lint governance; verifier's symlink-find and lintian-root fixes applied).

At the Wave 3A snapshot, Section 1 still had QUAL-07, FE-05 and HDR-01 open.
The Wave 3B updates below supersede that snapshot; physical HIL remains open.

### Wave 3B — QUAL-07 implementation and cloud verification

`VerificationServer` now uses the real `VerificationTransport` with 16-client
admission, bounded individual input/output buffers, 16 requests per event turn,
and absolute partial-request/write deadlines plus valid-request idle renewal.
The standalone real Unix-socket regression covers fragmentation, batched frames,
fair yielding, malformed-input leases, slow readers, reentrant shutdown, and
40 connect/disconnect cycles (FD 6 to 6). Local Qt Core/Network 6.4 driver:
359 checks pass, including ASan/UBSan. This isolated older Qt build is not whole
player certification. Local LSan cannot suspend threads under container seccomp
(ptrace errno 1); the new Fast CTest explicitly enables LSan in GitHub Actions.
Fast run 52656677840 on `bb20b73` succeeds (7/7 jobs), including the
standalone ASan/UBSan/LSan transport CTest. Headless 52656677800 and
Cross-Distro 52656677824 also succeed. QUAL-07's stated transport bounds
are now verified in these environments; this is not whole-player LSan or
physical desktop certification. The original table and summary counts remain
a historical `b108697` snapshot.

The current user mandate supersedes HDR-01's previous deferral: implement a
real default-off FFmpeg/libplacebo second engine through the existing seams,
retain mpv and diagnose capability/runtime fallback. HDR-01 remains open
until native decoding, clock, rendering and ownership are integrated and tested.

FE-05 now removes the imperative assignment to the bound SettingsView property
and retains Main as its state owner through the existing sectionSelected signal.
Real E2E verifies mouse category selection followed by warm-route sub-section
changes using a snapshot of both actual production properties. Python syntax
passes locally. Fast 52666277726 on `987c14a` passes both Qt 6.7/6.12 real E2E
jobs, including the mouse and warm-route state assertions. FE-05's binding
defect is verified fixed in these environments. The frontend-only fix and its
verification hooks form an independently revertible commit. The historical
table/counts below remain a `b108697` snapshot, not current closure counts.

### Wave 3B — native engine modules, not yet application closure

NativeMediaDecoder, NativePlaceboRenderer and the Qt GL/Vulkan surface are real
FFmpeg/libplacebo implementations. NativeVideoEngine now implements IVideoEngine
with one decoder worker, generation-safe pause/seek/tracks/EOF/cancellation,
bounded queues and real ordinary PipeWire PCM. The global 192 MiB/ten-frame
lease follows AVFrame opaque_ref through actual av_frame_clone ownership, even
after stop/reload. FFmpeg get_buffer2 rejects oversized buffers before allocation.
Codec DPB/demux probe allocations are not whole-process memory certification.
ASS events are bounded/deduplicated; uncached subtitle seeks exceeding a five
second reconstruction window require mpv instead of silently missing dialogue.

Local Qt 6.7.3/FFmpeg 6.1/libplacebo 6.338.2 tests pass: engine 554, decoder 796,
buffers 2003 checks; all 14 CTest targets and retained legacy mpv pixel/state/
pause/resize regression pass. Twenty open/stop cycles keep FD 5 to 5; real stalled
HTTP cancellation takes about 110 ms. The engine scheduler's surface acknowledgement
is an explicit fixture, not combined GPU/application end-to-end certification.
Independent renderer and Qt surface tests exercise real software GPU pixels.
The new engine ASan/UBSan/LSan Fast target still requires new-SHA cloud execution.

HDR-01 remains open: the application is still default mpv, without native switch,
runtime surface capability selection, controller/proxy lease routing or ordered
fallback E2E. Native output is Rec.709/BT.1886/100 nits SDR, with real HDR10/HLG
tone mapping; physical HDR/Dolby Vision RPU/FEL/hardware decode are not claimed.
The former deferral is superseded, not a reason to leave a stub.

The native bridge now has a real opt-in Qt render-thread capability probe: actual
libplacebo initialization plus target allocation/QRhi import/QSG wrapping, strict
same-device/queue Vulkan identity, default-off dormancy, revision-safe invalidation
and explicit late-Vulkan restart refusal. GL/Vulkan 210/226 checks and all 14 CTest
pass locally; warm FD 10 to 10/9 to 9. Probe availability is deliberately separate
from renderReady and active playback. Application controller/startup selection
remains open. Fast 52680577026 on 25f493d verifies the previous engine module's
ASan/UBSan/LSan gate; cross-distro 52680576947/headless 52680577038 also pass.
The new surface-probe SHA still needs cloud verification, not inherited green status.

---

## 1. Actionable Escalations for Wave 3B (Genuinely Open / Partially Fixed P0 & P1 Defects at `b108697`)

Items below are **verified still open or partially open** in actual source at `HEAD = b108697` and require remediation (or verification of concurrent Wave 3A fixes):

| Priority | Source ID | Defect Summary | Exact File:Line at `b108697` | Recommended Action |
|---|---|---|---|---|
| **P0** | `HANDOFF §6 #6` | `VulkanRingInterop` uses 2 slots, ignores `VK_TIMEOUT`/`GL_TIMEOUT_EXPIRED`/`VK_ERROR_DEVICE_LOST` on 50 ms waits, and submits an empty pre-sampling fence that does not prove Qt finished reading slot `i`. | `player/src/gpu/VulkanRingInterop.cpp:805,869-995` | **In flight (Wave 3A `@vulkan-ring`)** — upgrade to 3-slot `afterFrameEnd` read-retirement + real backpressure/device-loss teardown; verify & land in Wave 3B. |
| **P1** | `BE-12` (partial) | Poisoned SQLite mutex recovery (`unwrap_or_else(\|e\| e.into_inner())`) does **not** check `!conn.is_autocommit()` or `ROLLBACK` any uncommitted transaction left by a panic, permanently breaking subsequent `conn.transaction()?` writes until hub restart. | `hub/src/db/mod.rs:476-502` | **Fix in Wave 3B** — on `Err(poisoned)`, execute `let _ = guard.execute_batch("ROLLBACK");` if `!guard.is_autocommit()` and add a regression test. |
| **P1** | `QUAL-05` (partial) | `UnixListener::bind(&sock_path)` binds under default process umask and then calls `let _ = std::fs::set_permissions(&sock_path, 0o600)` (ignoring error + brief TOCTOU window if parent dir is shared). | `hub/src/api/mod.rs:130-135` | **Fix in Wave 3B** — enforce `0700` parent directory before `bind()` and fail/log if `set_permissions(0o600)` fails. |
| **P1** | `QUAL-07` (partial) | `VerificationServer` enforces 1 MiB `kMaxVerifyLineBytes` (`L142`) but has **no max concurrent connection limit** and **no idle-client timeout** when `--enable-verify` is active. | `player/src/verify/VerificationServer.cpp:138-179` | **Fix in Wave 3B** — cap concurrent local verification clients (e.g., 16) and disconnect idle/stalled sockets cleanly. |
| **P1** | `FE-05` | `Main.qml:1084` binds `activeSection: win.activeSettingsSection`, but clicking any category in `SettingsView.qml:186` executes imperative `settingsView.activeSection = modelData.id`, permanently destroying the binding and breaking subsequent `Ctrl+K` sub-route jumps while Settings is warm. | `player/qml/Main.qml:1084`, `player/qml/views/SettingsView.qml:186` | **Fix in Wave 3B** — emit `sectionRequested(id)` from `SettingsView` and update `win.activeSettingsSection` in `Main.qml`. |
| **P1** | `TM-05` (partial) | CPU HDR thumbnail/barcode tonemap fallback fixes `r=tv -> r=pc` and DV Profile 5 detection, but **still downscales (`scale=W:-2:flags=bilinear`) before `zscale=t=linear:npl=100`** (nonlinear PQ downscaling causes highlight edge ringing). | `hub/src/scanner/mod.rs:972,2123` | **Fix in Wave 3B** — apply `zscale=t=linear` before `scale` in the CPU HDR fallback chain. |
| **P1** | `HANDOFF §2,§7` | Per-codec chroma subsampling (`4:2:2`/`4:4:4`), max coded extent (`4K`/`8K`), and runtime NVDEC/VA-API/V4L2 caps probing incomplete at `b108697`. | `player/src/platform/CapabilityProbe.cpp`, `player/src/video/DecodePolicyEngine.cpp` | **In flight (Wave 3A `@decode-probe`)** — verify & land in Wave 3B. |
| **P1** | `DEL-01` / `HANDOFF §3-4` | At `b108697`, `build-deb.sh:92` allowed silent warning-only bypass on missing CamillaDSP MPL/GPL/SOURCE notices, and `lintian`/`dpkg-shlibdeps`/`rpmlint`/`namcap`/`flatpak-builder-lint` used blanket `\|\| true`. | `packaging/debian/build-deb.sh:85-95,147,192`, `.github/workflows/ci-packaging.yml` | **Fixed in Wave 3A (`@pkg-hil-audit`)** — fail-closed mandatory CamillaDSP notices + strict lint governance with narrow justified overrides. |
| **P0** | `HDR-01` | Embedded playback still uses legacy `libmpv` OpenGL render API (imported into Qt RHI / VulkanRingInterop); native embedded `libplacebo` / Dolby Vision RPU remains unimplemented (external Direct HDR `gpu-next` is the active HDR/DV path). | `player/src/display/VideoViewportItem.cpp`, `player/src/backend/MpvPlayerController.cpp` | **Deferred architectural boundary** (`HANDOFF §6 #1, #8`) — keep honest diagnostics (`nativePlaceboEngine: unavailable`), do not fork upstream. |

---

## 2. Reconciliation Summary Counts (Across High-Priority Items Reconciled Below)

| Audit Batch | Total Tracked | Verified Fixed | Partially Fixed | Open | Superseded |
|---|---:|---:|---:|---:|---:|
| Report 1 (`b094526`) — P0 Items | 20 | 18 | 1 | 1 | 0 |
| Report 1 (`b094526`) — P1 & Critical P2 Items | 63 | 46 | 15 | 2 | 0 |
| Report 2 (`51210b0`) — P0 & P1 Items | 23 | 20 | 2 | 0 | 1 |
| Linux Ecosystem (`LNX-01`..`LNX-21`) | 21 | 17 | 4 | 0 | 0 |
| **Total Reconciled High-Priority Rows** | **127** | **101** | **22** | **3** | **1** |

---

## 3. Report 1 (`LumaCinema_全维度深度问题审计报告.md` @ `b094526`) — P0 Items

| Original ID | Category / Severity | Current File Path (`b108697`) | Status | Concrete Code / Test Evidence (`b108697`) | Remaining Risk |
|---|---|---|---|---|---|
| `CLR-01` | Color / P0 | `shaders/luma_direct_pipeline.glsl`, `tests/test_color_math.py` | **Verified Fixed** | Exact BT.2020 Oklab inverse matrix verified to `< 2e-10` round-trip error by `tests/test_color_math.py` (enforced in `ci-fast.yml` `lint-static`). | Low; covered on every push. |
| `CLR-02` | Color / P0 | `shaders/luma_direct_pipeline.glsl:57-146`, `player/src/backend/MpvPlayerController.cpp` | **Verified Fixed** | Uses display-output transfer (`outTransfer`: BT.1886 / PQ / HLG with ITU-R BT.2100 OOTF `hlgSystemGamma()`), no longer misclassifies SDR output via source `gamma=="pq"`. | Physical HDR display output still requires HIL verification. |
| `TM-01` | Tone Mapping / P0 | `player/src/backend/MpvPlayerController.cpp:2278`, `shaders/luma_direct_pipeline.glsl:271` | **Verified Fixed** | `mpvInverseTmActive` suppresses shader `sdrBoost` when libplacebo `--inverse-tone-mapping=yes` is active, and `luma_direct_pipeline.glsl:271` gates `sdrBoost` to `outTransfer < 0.5`. | None on double-ITM path; physical HDR visual check remains HIL. |
| `UI-01` | UI / P0 | `player/qml/views/LibraryView.qml:40-49,184-189,440` | **Verified Fixed** | Sort and folder popovers hoisted out of `posterGrid.header` to `libView` root scope with mapped coordinates (`sortPopupX/Y`, `folderPopupX/Y`). | None observed; QML test coverage could be expanded. |
| `LOG-01` | Lifecycle / P0 | `player/src/main.cpp:475-498` | **Verified Fixed** | `luma::HubClient hub` declared strictly before `player` (`L475` comment + `L498`) so `~MpvPlayerController()` flushes progress while `hub` is alive. | None on clean exit path. |
| `LOG-02` | Auth / P0 | `player/src/backend/PlaybackSession.hpp`, `player/src/backend/MpvPlayerController.cpp:547,1117-1127`, `tests/verify_e2e.py` | **Verified Fixed** | `PlaybackSession` stores original upstream target separately from redacted `safePath` (`m_currentPath`); authenticated HTTP Range proxy leases shared across embedded/external transitions (tested in `ci-fast.yml` Qt 6.7 & 6.12 E2E). | Legacy direct HLS/live/non-Range header paths remain outside proxy confinement (`HANDOFF §6 #9`). |
| `LOG-03` | State / P0 | `player/src/backend/MpvPlayerController.cpp:1119` | **Verified Fixed** | `loadMediaDirectHdr` calls `resetSessionMetadata(false)` before beginning load so stale `m_mediaInfo`/tracks cannot leak across titles. | Cold-start Direct HDR without pre-probe relies on mpv `gpu-next` auto negotiation (`target-colorspace-hint`). |
| `FEAT-01` | Playback / P0 | `player/src/backend/DirectHdrLauncher.cpp:218-225` | **Verified Fixed** | `stretch` passes `--keepaspect=no` and `1:1` passes `--video-unscaled=yes` (illegal `--video-aspect-override=stretch` removed). | None. |
| `BE-01` | Data Loss / P0 | `hub/src/db/mod.rs:404-427,1192-1216` | **Verified Fixed** | `is_forbidden_scan_root()` rejects `""`, `/`, `/usr`, `/etc`, `/home`, `/mnt`, `/media`, `/tmp`, `/run`, etc.; empty/unreadable mount scans retain all existing records even for small 1–2 item libraries (commit `690d3e8`, Rust unit test). | Deliberately emptied folders require explicit item deletion rather than empty-scan inference. |
| `BE-02` | Crash / P0 | `hub/src/scanner/mod.rs:1034,1418,1776-1781` | **Verified Fixed** | `timestamp_sec.is_finite()` checked and scrubber bucket uses `.saturating_mul(2)` (`L1781`). Note `L1445` (`(start_ts * 2.0).round() as u64`) is safe because `start_ts` is bounded by `duration`. | Low. |
| `BE-03` / `SEC-01` / `QUAL-01` | Security / P0 | `hub/src/mcp/mod.rs:328-415,1469-1540` | **Verified Fixed** | Duplicate `Content-Length`, `Transfer-Encoding`, `Host`, `Origin`, `Content-Type`, and `Authorization` headers explicitly rejected with HTTP 400; covered by Rust integration tests (`L1469`, `L1537`). | Hand-rolled HTTP/1.1 parser still used instead of `hyper`, so edge-case RFC 9112 vigilance remains important. |
| `BE-04` / `SEC-02` / `QUAL-02` | Security / P0 | `hub/src/db/mod.rs:579,602,3298-3340`, `hub/src/keyring.rs:5-142` | **Verified Fixed** | Data dir `0700` (`L579`), DB/WAL/SHM `0600` (`L602`), Secret Service + Portal ChaCha20-Poly1305 encrypted vault (`keyring.rs`), and session-only RAM fallback (`memory`) instead of silent SQLite plaintext (`LNX-07`; tested at `db/mod.rs:4968`). | Explicit opt-in `allow_plaintext_fallback` still exists when user forces persistence without keyring; real desktop keyring/portal requires HIL check. |
| `SEC-03` | Security / P0 | `hub/src/providers/jellyfin_emby.rs:20-28`, `hub/src/vfs/mod.rs:276` | **Verified Fixed** | `jellyfin_auth_header_value()` strips quotes/CR/LF control characters; unit test at `vfs/mod.rs:276` asserts `"tok\"\r\nX-Injected: 1"` cannot inject headers. | None. |
| `HDR-01` | HDR Arch / P0 | `player/src/display/VideoViewportItem.cpp`, `player/src/backend/MpvPlayerController.cpp` | **Open** | Embedded player still uses `libmpv` GL render API (imported via GL/Vulkan interop); native embedded `libplacebo` / DV RPU engine is deferred (`HANDOFF §6 #1,#8`). External Direct HDR (`gpu-next`) handles native HDR/DV. | Architectural trade-off; keep `nativePlaceboEngine: unavailable` honest in diagnostics. |
| `E2E-01` | UX / P0 | `scripts/install-local.sh:12`, `player/src/ipc/HubClient.cpp:68-70,181-183` | **Verified Fixed** | `install-local.sh` defaults `WITH_SYSTEMD=1` (enables user `luma-hub.service`) and `HubClient` implements exponential-backoff reconnect timer (`L68,L181`) + autospawn support. | Verify user-systemd activation on non-systemd distros. |
| `QUAL-03` | Crash / P0 | `player/src/audio/PipeWireController.cpp`, `player/src/audio/AudioMeterTap.cpp` | **Verified Fixed** | `git grep pw_deinit b108697 -- player/` returns **0 hits**; global `pw_deinit()` teardown removed so shared-process `libmpv` PipeWire state cannot be torn down prematurely. | None. |
| `DEL-01` | Legal / P0 | `LICENSE`, `LICENSES/LGPL-3.0-or-later.txt`, `shaders/presets/UPSTREAM_LICENSES.md`, `packaging/debian/build-deb.sh` | **Partially Fixed** | Root `LICENSE`, `LICENSES/LGPL-3.0-or-later.txt`, and corrected `UPSTREAM_LICENSES.md` (marking CuNNy/FSRCNNX/SSimDownscaler `LGPL-3.0-or-later`) exist at `b108697`. **Gap at `b108697`**: `build-deb.sh:92` still allowed warning-only bypass for missing CamillaDSP notices — **closed in Wave 3A**. | Verify all 5 native package jobs enforce CamillaDSP notices on next CI run. |
| `DEL-02` | Desktop / P0 | `packaging/io.lumacinema.LumaCinema.desktop:14` | **Verified Fixed** | `x-scheme-handler/http` and `x-scheme-handler/https` removed; only media MIME types and `x-scheme-handler/rtsp` remain; passes `desktop-file-validate`. | None. |
| `DEL-03` | Delivery / P0 | `scripts/install-local.sh:10-64` | **Verified Fixed** | Detects root vs user prefix safely (`EXPLICIT_PREFIX` / `EUID` handling), enables systemd user unit by default (`WITH_SYSTEMD=1`), and cleans up cleanly on `--uninstall`. | Local installer still outside CI packaging matrix; keep aligned with CMake install rules. |
| `CLN-01` | Legal/Repo / P0 | `tests/ref_myplayergo` | **Verified Fixed** | `git ls-tree b108697 tests/ref_myplayergo` returns **0 files**; third-party competitor screenshots removed from HEAD. | Historical Git objects may still exist in old commits if history was not rewritten. |

---

## 4. Report 1 (`b094526`) — High-Priority P1 & Critical P2 Items

| Original ID | Category / Severity | Current File Path (`b108697`) | Status | Concrete Code / Test Evidence (`b108697`) | Remaining Risk |
|---|---|---|---|---|---|
| `UI-02` | UI / P1 | `player/qml/player/PlayerView.qml:23,66-68,173` | **Verified Fixed** | Error banner and context menu hoisted above `topBar`/`controlBar` in `PlayerView` root scope with dynamic height clamping. | Verify edge clamping at 960×600 with high DPI scaling. |
| `UI-03` | UI / P1 | `player/qml/views/IptvView.qml:224-255` | **Verified Fixed** | IPTV group selector migrated to horizontal `ListView` (`L251-254`, `orientation: ListView.Horizontal`) so 100+ groups cannot collapse channel list. | None. |
| `UI-04` | UI / P1 | `player/qml/player/PlayerControlBar.qml`, `player/qml/views/LibraryView.qml` | **Partially Fixed** | Responsive 960×600 adjustments landed in `v0.7.0`, but `LibraryView.qml` remains 2,134 LOC and fractional scaling (1.25×/1.5×) still needs real-desktop HIL visual verification (`HANDOFF §7`). | Medium UI polish risk (deferred per `HANDOFF §7`). |
| `FE-01` | QML / P1 | `player/CMakeLists.txt:258-340`, `player/qml/**/*.qml`, `.github/workflows/ci-fast.yml:105-113` | **Verified Fixed** | `setContextProperty` count in `main.cpp` is **0**; all C++ singletons registered via `QML_SINGLETON`/`QML_ELEMENT` in `qt_add_qml_module`; `47/47` QML files declare `pragma ComponentBehavior: Bound`; `qmllint -M LumaCinema` runs as a blocking gate in `ci-fast.yml` (Qt 6.12). | Keep Qt 6.7 compatibility intact (Qt 6.7 lacks `-M` flag). |
| `FE-02` | QML / P1 | `player/qml/components/RoundedImage.qml:12,36-77` | **Verified Fixed** | Quantized `bucketRadius` avoids resize cache thrash; `fillMode` (`L77`) honors `root.fillMode` for non-provider remote images instead of forcing `Image.Stretch`. | Poster memory scaling under large libraries still needs HIL measurement. |
| `FE-03` | QML / P1 | `player/qml/views/LibraryView.qml:1693-1890` | **Verified Fixed** | Split into 3 separate `Component` delegates (`posterDelegateComp`, `lightTableDelegateComp`, `listDelegateComp`) so hidden view modes are no longer instantiated simultaneously per cell. | None. |
| `FE-04` | QML / P1 | `player/qml/player/MediaInfoSheet.qml:90`, `player/qml/player/StatsOverlay.qml` | **Verified Fixed** | `MediaInfoSheet` explicitly converted to static bound rows (`L90`: zero 1 Hz `Repeater` churn); `StatsOverlay` uses stable bound items. | Low. |
| `FE-05` | QML / P1 | `player/qml/Main.qml:1084`, `player/qml/views/SettingsView.qml:186` | **Open** | `Main.qml:1084` binds `activeSection: win.activeSettingsSection`, while `SettingsView.qml:186` still executes imperative `settingsView.activeSection = modelData.id`, breaking the binding on first click so `Ctrl+K` settings sub-route jumps stop working. | **Escalated for Wave 3B fix.** |
| `FE-08` | QML / P2 | `player/qml/components/GlassIsland.qml:145` | **Partially Fixed** | `reducedMotion` guards added across components (`SegmentedControl.qml:54,55,147`), but `GlassIsland.qml:145` still sets click blocker `enabled: root.visible && root.opacity > 0.12`, blocking clicks during close fade-out. | Low UX friction; easy Wave 3B/frontend cleanup. |
| `FE-11` / `CLR-06` | Color / P3 | `player/src/core/RoundedImageProvider.hpp:91-100` | **Verified Fixed** | Converts decoded poster `QImage` color space explicitly to `QColorSpace::DisplayP3` or `QColorSpace::SRgb`. | None. |
| `BE-05` | Concurrency / P1 | `hub/src/db/mod.rs:1730-1775` | **Verified Fixed** | `prune_orphan_thumbnails` snapshots active paths under a short read lock, releases the DB lock before disk I/O (`L1735-1749`), and skips `.tmp.` / `.cover.` and freshly written files (`< 60s` grace). | None. |
| `BE-06` | Data / P1 | `hub/src/db/mod.rs:1222-1290` | **Verified Fixed** | Tracks `(size_bytes, mtime_sec)`; when `file_replaced = size_changed || mtime_changed` (`L1289`), resets `enrichment_done = 0` (`L1251`) and refreshes artwork/badges. | None. |
| `BE-07` | Perf / P1 | `hub/src/db/mod.rs:643,1473,1487-1535`, `hub/src/scanner/mod.rs:632` | **Verified Fixed** | `enrichment_done` column tracks probed items (`L643`) and `mark_enrichment_done()` prevents infinite 5 s re-probing of coverless audio/movies. | None. |
| `BE-08` | Search / P1 | `hub/Cargo.toml:12,18`, `hub/src/db/mod.rs:924-975` | **Partially Fixed** | Trigram FTS5 detection + `LIKE` fallback + `iptv_channels_fts` implemented (`L924-1065`); optional `bundled-sqlite` Cargo feature exists (`Cargo.toml:12`) and is checked in CI, though native distro builds still default to system `libsqlite3` (which works on modern Debian 13/Fedora 42/Arch/openSUSE). | Distros with SQLite built without FTS5 trigram rely on bounded `LIKE` fallback. |
| `BE-09` | Async I/O / P1 | `hub/src/scanner/mod.rs:621-650,944-951,1550-1570,2394` | **Partially Fixed** | Heavy scan/probe/DB work moved to `spawn_blocking` (and optional `io_uring` statx), but 7 lightweight `std::fs::rename`/`remove_file` calls still run directly inside `async fn` (`L944,947,951,1550,1556,1570,2394`). | Minor risk if cache dir sits on slow FUSE/NFS; easy cleanup to `tokio::fs`. |
| `BE-10` | Security / P1 | `hub/src/api/mod.rs:17,144-149,290,2235-2247`, `hub/src/mcp/mod.rs:13-16,40,610` | **Verified Fixed** | 1 MiB `MAX_RPC_LINE_BYTES` on Unix RPC (`api/mod.rs:17,290`), 1 MiB `read_bounded_line` on MCP HTTP & `--mcp-stdio` (`mcp/mod.rs:610`), connection & concurrency semaphores (`api/mod.rs:144-149`, `mcp/mod.rs:40`), and 16 MiB `file.take(...)` + URL-decode on local M3U (`api/mod.rs:2229-2246`). | None. |
| `BE-11` | Reliability / P1 | `hub/src/api/mod.rs:2337-2352`, `hub/src/db/mod.rs:774-854` | **Partially Fixed** | Settings transactions (`settings.set`/`settings.apply`), schema migrations (`user_version` tx), and main mutating endpoints propagate real DB errors; some best-effort cleanup calls (`L1538`, `L2545`) still use `let _ =`. | Low for best-effort cleanup; core persistence paths report errors. |
| `BE-12` | Stability / P1 | `hub/src/db/mod.rs:476-502,1677,2188-2189` | **Partially Fixed** | `NaN`/`Infinity` rejected via `.is_finite()` (`L1677,L2188-2189`), **but** `lock_conn()`/`lock_reader()`/`lock_slow_reader()` (`L476-502`) still call `.unwrap_or_else(\|e\| e.into_inner())` without rolling back uncommitted SQLite transactions after a panic. | **Escalated for Wave 3B fix.** |
| `BE-13` | Security / P1 | `hub/src/mcp/mod.rs:671-682,1613` | **Verified Fixed** | `is_read_only_effective()` always reads current `mcp_read_only` from SQLite first (`L673-678`), updating the atomic cache and falling back only on DB error/unset; covered by `--mcp-stdio` unit test (`L1613`). | None. |
| `BE-14` | Network / P2 | `hub/src/providers/jellyfin_emby.rs:46-124` | **Partially Fixed** | Fixed auth probe (`/Users/Me` & authenticated `/System/Info` instead of `/System/Info/Public`), **but** Jellyfin/Emby playback progress write-back (`/Sessions/Playing*`) and remote subtitle fetch remain unimplemented (`HANDOFF §7`). | Deferred network milestone per `HANDOFF §7`. |
| `BE-15` | Network / P2 | `hub/src/providers/webdav.rs:95-270` | **Verified Fixed** | `parse_webdav_multistatus` honors `<propstat><status>` 200 OK filtering, rejects non-`http`/`https` `<href>` schemes, and normalizes paths/SSRF checks. | Digest auth / SMB/NFS/SFTP remain future network providers (`HANDOFF §7`). |
| `BE-16` | Parser / P2 | `hub/src/db/mod.rs:3512-3590` | **Verified Fixed** | M3U parser resets `pending_group`, supports `#EXTGRP`/`#KODIPROP`/`tvg-id`/`x-tvg-url`/`catchup`, and blocks `file://` logo URLs (`L3558`). | Live EPG XMLTV guide fetching remains future UI/network work. |
| `BE-17` / `OLD-03` | Metadata / P2 | `hub/src/scanner/nfo.rs:67-184,422-445`, `hub/src/db/mod.rs:1230` | **Verified Fixed** | Combination NFO trailing-URL slicing (`slice_nfo_xml_block`), root-confined `tvshow.nfo` merge (`find_and_parse_nfo_in_root`), and DB persistence of `genres_json`, `director`, `studio`, `actors_json`, `tmdb_id`, `imdb_id` (`L1230`); unit tested (`nfo.rs:422`). | None. |
| `BE-18` | Privacy / P2 | `hub/src/db/mod.rs:1491,1528,1546,2140,2306,2379` | **Verified Fixed** | `redact_url_credentials()` applied consistently across 22 DB call sites (including `toggle_watched`, `delete_media`, `remove_history_item_with_snapshot`, `update_probed_metadata`). | None. |
| `BE-19` | Logic / P2 | `hub/src/db/mod.rs:3955,4589` | **Verified Fixed** | `is_live_stream_url()` refined with unit test (`L4589`) so `/Concerts/Live/Show.mkv` and VOD `.ts`/`.flv` files are not misclassified as live streams. | None. |
| `LOG-04` | UX / P1 | `player/qml/player/PlayerControlBar.qml:17,84-85,217-227`, `player/qml/player/PlayerView.qml:19,23` | **Verified Fixed** | `moreMenuOpen` wired into `PlayerView.chromePinned` (`L23`) and closed on overlay dismissal / visibility / drawer change. | None. |
| `LOG-05` | UI / P1 | `player/qml/Main.qml:1308` | **Verified Fixed** | Mini-player pill checks `Player.paused ? "暂停中 · " : (Player.isAudioOnly ? "后台无损播放 · " : ...)` correctly. | None. |
| `LOG-06` | Logic / P1 | `player/qml/player/SkipButton.qml` | **Verified Fixed** | `showingUndo` / `undoPos` reset on track/path change (`onCurrentPathChanged`). | None. |
| `LOG-08` | Logic / P1 | `player/qml/player/HdrEnhanceDrawer.qml:547-548` | **Verified Fixed** | Fixed identical-branch ternary and reflects actual `Player.mvtoolsAvailable` / `Player.rifeAvailable` state. | None. |
| `LOG-10` | Logic / P1 | `player/qml/views/LibraryView.qml:1712-1723`, `player/qml/views/FavoritesView.qml:145,159` | **Verified Fixed** | Batch favorite toggle on grouped series (`setFavoriteBatch`) and `FavoritesView` now wires `onContextMenuRequested` + `onPlayEpisodeQueue`. | None. |
| `LOG-12` | Logic / P1 | `player/qml/views/HistoryView.qml:36` | **Verified Fixed** | `HistoryView` trusts `it.isWatched` directly; removed `pos <= 1.0` false-watched heuristic. | None. |
| `LOG-13` | Logic / P1 | `player/src/core/MediaLibraryModel.cpp:152-204` | **Verified Fixed** | Series resume selects by `lastPlayedAt` (`L168`) rather than highest episode number; incremental non-resetting updates. | None. |
| `LOG-16` | Parser / P2 | `player/src/core/MediaHelpers.hpp:19,102,145-228` | **Verified Fixed** | `isSafeShaderFilename` hardened; `Subs/` matching restricted to stem/single-video folder (`L102`); `.lrc` supports UTF-8/UTF-16/GB18030 (`L164`) and global `[offset:ms]` (`L188-193`). | None. |
| `LOG-17` | IPC / P2 | `player/src/backend/DirectHdrLauncher.cpp:483,706,722` | **Verified Fixed** | Single persistent ordered FIFO IPC socket + `observe_property` event subscription (`subscribeStateAsync`), verified by real mpv test `tests/test_mpv_observation.py`. | None. |
| `LOG-18` | Concurrency / P2 | `player/src/core/SingleInstanceGuard.cpp:44,94-132` | **Verified Fixed** | Non-blocking exclusive `flock(LOCK_EX \| LOCK_NB)` protects socket creation (`L115-132`), and ACK timeout returns `false` (`L95`) instead of dropping media. | None. |
| `FEAT-02` | Playback / P1 | `player/src/backend/MpvPlayerController.cpp:980-1021,1561-3625` | **Verified Fixed** | All 15 reported playback controls (`frameStep`, `frameBackStep`, `setHwdecEnabled` via `applyHwDecRouting`, tracks, chapters, audio device, shaders, interpolation, `cycleAbLoop`/`clearAbLoop` via `resetAbLoopSilent`, PipeWire config) route to `m_directLauncher` when `m_directHdrActive` is true. | External process still cannot share embedded-only surface counters (intentionally separated in diagnostics). |
| `FEAT-03` | UI / P1 | `player/qml/components/GlassIsland.qml:9-35,100`, `player/qml/player/PlayerControlBar.qml:237`, `player/qml/views/SettingsView.qml:519` | **Verified Fixed** | `Theme.blurDisabled` now switches `PlayerControlBar` (`#ff0a0b0e`) and `GlassIsland` (`solidColor`) cleanly, and `GlassIsland` actually gates live backdrop blur on `!Theme.blurDisabled`. | Native Wayland compositor blur (`ext_background_effect_manager_v1`) activation still depends on compositor runtime (`LNX-09`). |
| `FEAT-04` | Audio / P1 | `player/src/audio/PipeWireController.cpp:23,57,345-358`, `player/src/audio/dsp/AudioDspPipeline.cpp` | **Partially Fixed** | True-peak limiter added (`L358`), SOFA HRTF directory support wired (`L23`), and CamillaDSP external DSP pipeline passes 5-distro signal tests; legacy `bs2b` fallback still used when no SOFA file / CamillaDSP is active. | Audiophile DSP/SOFA/bit-perfect hardware tuning deferred per `HANDOFF §1,§7`. |
| `FEAT-05` | Desktop / P1 | `player/src/platform/Mpris2Adapter.cpp:68-72,261-273`, `player/src/platform/IdleInhibitCoordinator.cpp:19-82` | **Verified Fixed** | Dynamic `CanGoNext`/`CanGoPrevious`/`CanSeek` properties (`L68-72,261-273`); single-ownership `IdleInhibitCoordinator` supports Wayland `idle_inhibit_v1`, Freedesktop Portal Inhibit, and `/org/freedesktop/ScreenSaver` (verified by `tests/dbus_mocks.py` & `invariants.noDoubleInhibit`). | Real desktop portal/DE runtime behavior remains a HIL check. |
| `FEAT-06` | Desktop / P1 | `player/src/core/DesktopBridge.hpp:101,124-144` | **Verified Fixed** | `revealInFileManager()` uses async D-Bus reply verification and falls back to `xdg-open` on error/unavailable service (`L144`). | None. |
| `CLR-03` | Color / P1 | `player/shaders/luma_post.frag:23-29` | **Verified Fixed** | Uses cinema BT.1886 (gamma 2.4) EOTF/inverse EOTF (`bt1886ToLinear` / `linearToBt1886`), plus explicit embedded `dither-depth=8` fruit dithering (`MpvPlayerController.cpp:680`). | None. |
| `CLR-05` | Verify / P1 | `player/src/verify/VerificationServer.cpp:240-241` | **Verified Fixed** | Reports both `meanLuminance` and physical `linearMeanLuminance` (`L241`). | None. |
| `CLR-08` | Render / P2 | `player/src/display/VideoViewportItem.cpp:392-393,581-588` | **Verified Fixed** | Explicitly passes `internal_format = glInternalFmt` (`GL_RGBA16F`) to `mpv_opengl_fbo` (`L588`). | None. |
| `TM-02`..`TM-04` | Tone Mapping / P1 | `shaders/luma_direct_pipeline.glsl:238-289,361` | **Partially Fixed** | Constant-hue Oklab soft gamut clipping (`L238`) and perceptual-space CAS (`applyCASPerceptual`, `L289,L361`) implemented; verify `chromaRoll` (`L280: smoothstep(0.75, 1.0, lab.x)`) normalization across peak nits in PQ mode during physical HDR HIL. | Physical HDR calibration remains a HIL gate. |
| `TM-05` | Color / P1 | `hub/src/scanner/mod.rs:790-791,972,1901,2123,2216` | **Partially Fixed** | Output range fixed to `r=pc` (`r=tv` 0 hits) and `side_data_list` detects Dolby Vision Profile 5 (`L791,L1901`), **but** CPU tonemap fallback still runs `scale` before `zscale=t=linear` (`L972,L2123`). | **Escalated for Wave 3B fix.** |
| `HDR-05` | Metadata / P1 | `hub/src/scanner/mod.rs:738,769,788` | **Verified Fixed** | `probe_media_info` emits `"8K"`, `"12-bit"`, and `"HLG"` badges (`L738,L769,L788`). | None. |
| `MDL-01`..`MDL-05` | Interpolation / P1 | `shaders/luma_rife_interp.vpy:4,24,112-156`, `shaders/luma_mvtools_interp.vpy:3-76`, `player/src/backend/MpvPlayerController.cpp:2592,2915-2928` | **Partially Fixed** | NTSC `60000/1001` cadence, 32 px NCNN padding, `rife-v4.26` probing (`L2592`), DV RPU bypass (`mvtools:L57`), and `LUMA_ALLOW_EMBEDDED_RIFE` safety guard (`L2916`) are implemented; RIFE on HDR PQ/HLG input remains inherently sRGB-trained and GPU selection / bypass UI telemetry can still be sharpened. | Experimental feature; keep embedded guard enabled by default. |
| `COMP-01`..`COMP-05` | Shaders / P1 | `player/src/backend/MpvPlayerController.cpp:579-586,775,2800,3237-3238`, `player/src/video/ShaderChainManager.cpp` | **Partially Fixed** | `SSimDownscaler` disables `linear-downscaling` (`L579-586`); CAS softly attenuated on neural upscalers (`L775`); VRAM headroom (`heavyAiAllowed`) gates/warns on RIFE + ArtCNN (`L2800,L3237`); shader execution still unverified on real OpenGL drivers (`HANDOFF §5`). | Hardware shader-compile/VRAM stress remains a HIL check. |
| `E2E-02` | CLI / P1 | `player/src/main.cpp:445-455`, `player/qml/Main.qml:22` | **Verified Fixed** | `main.cpp` collects all `normalizedMediaArgs` and `Main.qml:22` initializes `currentRoute: Player.hasMedia ? "player" : "library"`. | None. |
| `E2E-03` | IPTV / P1 | `player/qml/views/IptvView.qml:15,444,460,527` | **Verified Fixed** | `IptvView` reads `logoUrl` (`L460`) and passes `userAgent` + `referrer` (`L15,L444,L527`) to playback. | None. |
| `UX-01` | A11y / P1 | `player/qml/**/*.qml` | **Partially Fixed** | Improved from 10/38 (26%) to **22/47 (47%)** QML files with `Accessible.*` (including `SegmentedControl.qml:106-107`); 25 QML files and modal focus traps remain incomplete. | Deferred frontend polish (`HANDOFF §7`). |
| `UX-02` | UX / P1 | `player/qml/views/HistoryView.qml:20,476-480`, `hub/src/db/mod.rs:2379` | **Verified Fixed** | History deletion supports undo snapshot (`remove_history_item_with_snapshot`, `L476: "删除记录（可撤销）"`); destructive clear uses `ConfirmDialog`. | Verify form-retention on RPC failure in `IptvView`/`ServersView` during UI pass. |
| `QUAL-04` | Security / P1 | `hub/src/main.rs:66-106,315-326` | **Verified Fixed** | Uses OS CSPRNG `getrandom::fill()` (`L95`), atomic temp file with `0600` mode (`L106`), repairs pre-existing `mcp.token` permissions (`L88`), unit tested (`L315-326`). | None. |
| `QUAL-05` | Security / P1 | `hub/src/main.rs:29-34`, `hub/src/api/mod.rs:130-135` | **Partially Fixed** | `/tmp/lumacinema-uid-<uid>` verifies `symlink_metadata` ownership (`main.rs:29-34`), **but** `UnixListener::bind()` (`api/mod.rs:130-135`) still has a post-bind `chmod 0600` window and ignores `set_permissions` error. | **Escalated for Wave 3B fix.** |
| `QUAL-06` | Security / P1 | `hub/src/providers/iptv.rs:12-116`, `hub/src/providers/webdav.rs:7,244`, `hub/src/vfs/mod.rs:310-359` | **Verified Fixed** | `SsrfSafeDnsResolver` validates connect-time resolved IPs, initial URLs, and redirect targets against loopback/private/ULA/CGNAT/mapped-v6 ranges; path-prefix check prevents cross-path WebDAV credential leak; unit tested (`vfs/mod.rs:341-359`). | None. |
| `QUAL-07` | Security / P1 | `player/src/ipc/HubClient.cpp:329`, `player/src/verify/VerificationServer.cpp:138-179`, `hub/src/api/mod.rs:17` | **Partially Fixed** | `HubClient` caps `kMaxHubReadBufBytes = 16 MiB` (`L329`), `hub/src/api` caps 1 MiB + idle timeout + connection semaphore (`L142-145`), and `VerificationServer` caps 1 MiB `kMaxVerifyLineBytes` (`L142`), **but** `VerificationServer` lacks concurrent connection cap & idle timeout. | **Escalated for Wave 3B fix.** |
| `QUAL-08` | Security / P1 | `hub/src/scanner/mod.rs:61-68` | **Verified Fixed** | `ffmpeg_input_arg()` prefixes local paths with `file:` so leading `-` filenames cannot inject `ffmpeg`/`ffprobe` flags. | None. |
| `OLD-01` / `OLD-02` | MCP / P1 | `hub/src/mcp/mod.rs:17-23,834,949-1100` | **Verified Fixed** | Upgraded to MCP `2025-11-25` with `annotations` and `outputSchema`, exposes `dump_process_stats` (`L834,L1099`), and aligns `toggle_custom_shader` (`name`), `select_sub` (`id`), `tone_mapping` (`curve`), `open` (`resume`) (`L1039-1062`). | None. |
| `OLD-05` | Dead Code / P2 | `player/qml/components/Sidebar.qml` | **Verified Fixed** | Deleted (`0 files` at `b108697`). | None. |
| `ENG-01` | Maintainability / P1 | `player/src/backend/MpvPlayerController.cpp` (4,503 LOC), `hub/src/db/mod.rs` (5,516 LOC), `hub/src/scanner/mod.rs` (3,766 LOC), `hub/src/api/mod.rs` (3,968 LOC) | **Open** | Bottom-layer services (`DecodePolicyEngine`, `ColorPipelineController`, `ShaderChainManager`, `FramePacer`, `providers/*`, `media_io/*`) were extracted, but core files actually grew in LOC (`HANDOFF §7`). | Incremental extraction with tests; do not rewrite wholesale. |
| `ENG-02`..`ENG-05` | Engineering / P1 | `CMakeLists.txt`, `player/CMakeLists.txt`, `.github/workflows/ci-fast.yml` | **Verified Fixed** | `include(CTest)` + `BUILD_TESTING` guard, `RelWithDebInfo` default, 104 Rust tests, 4 C++ CTest targets (`luma_unit_tests`, `luma_bottom_layer_tests`, `luma_frame_pacer_benchmark`, `luma_qml_tests`), `qmllint -M`, `test_color_math.py`, ASan/UBSan CI job. | `detect_leaks=0` in ASan CI job; whole-app LSan remains open (`HANDOFF §3`). |
| `AUTO-01`..`AUTO-04` | CI / P1 | `.github/workflows/ci-{fast,distro-matrix,headless-matrix,packaging}.yml`, `scripts/run.sh:10-44` | **Verified Fixed** | 4 active GitHub Actions workflows green on `0191249`; `scripts/run.sh` uses `pgrep -u "$(id -u)"`, `/tmp/lumacinema-uid-$(id -u)`, and honors `LUMA_HUB_SOCKET`. | `ci-images.yml` not yet registered on default branch `main` (`HANDOFF §3`). |
| `DEL-04`..`DEL-06` | Packaging / P1 | `packaging/io.lumacinema.LumaCinema.metainfo.xml`, `packaging/{debian,fedora,arch,flatpak,appimage}/` | **Verified Fixed** | `metainfo.xml` passes `appstreamcli validate --pedantic --no-net` (version `0.7.0`, valid GitHub URLs, screenshots); 5 native packages + Flatpak + AppImage built and smoke-tested in CI. | `aarch64` builds, release tags, and Flathub/AUR publication remain future release work (`HANDOFF §4,§7`). |

---

## 5. Report 2 (`LumaCinema_深度审计与质感性能升级报告_2026-12-25.md` @ `51210b0`) — P0 & P1 Items

| Original ID | Category / Severity | Current File Path (`b108697`) | Status | Concrete Code / Test Evidence (`b108697`) | Remaining Risk |
|---|---|---|---|---|---|
| `R2-PERF-01` | Idle CPU / P0 | `player/qml/views/ServersView.qml:357,510` | **Verified Fixed** | Both `ListView` instances explicitly set `highlightFollowsCurrentItem: false`, eliminating the 240 FPS invisible highlight spin. | Verify idle wakeup rate via enhanced `scripts/luma-hil-check.sh`. |
| `R2-PERF-02` | Idle CPU / P0 | `player/src/ui/RhineArchiveItem.cpp:1044-1064` | **Verified Fixed** | `startLoopIfNeeded()` calls `stopLoop()` whenever `!hasPendingMotion()` (`L1046-1049`, 0% idle timer), and synchronous `sampleStillColor()` `QImage` disk read was removed (`0 hits`). | CPU geometry rebuild still runs while actively animating (~2s entrance / dragging). |
| `R2-PERF-03` | Idle CPU / P0 | `player/qml/components/FoliaStoryboardWall.qml:230-234`, `player/qml/Main.qml:1333` | **Verified Fixed** | `FoliaStoryboardWall` `FrameAnimation` runs only when `wallActive && !hasFocus` (`L234`); `TicketForgeOverlay` is lazy-loaded via `Loader` (`Main.qml:1333`); duplicate permanent `TicketPokerFanOverlay` removed from `Main.qml`. | Verify idle wakeups on real KWin Wayland HIL. |
| `R2-PERF-04` | QML Perf / P0 | `player/qml/views/LibraryView.qml:1693-1890` | **Verified Fixed** | Separate `Component` delegates per view mode eliminate 3× cell bloat; `allDisplayItems()` deep-copy call removed (`0 hits`). | None. |
| `R2-PERF-05` | Subprocess / P0 | `hub/src/scanner/mod.rs:19-51,1504,2277-2320,2405-2418`, `hub/src/scanner/imgdecode.rs` | **Verified Fixed** | In-process JPEG/PNG/WebP `imgdecode` (`L2413`, 0 subprocesses for accent color); batched 3×32-seek 96-slice Movie Barcode (`L2299-2316`); process-wide `OnceLock<Arc<Semaphore>>` (`L19-51`); atomic `.tmp.` audio clip write (`L1504`). | Exotic image formats still fall back to Landlocked `ffmpeg`. |
| `R2-PERF-06` | Memory / P0 | `player/src/backend/MpvPlayerController.cpp:196,631-633,678` | **Partially Fixed** | `m_bitrateTimer` gated on demand (`L631-633`); local `demuxer-max-bytes` configurable (`L678`, default 64 MiB); hub aggregate cgroup-aware Range cache implemented (`20b24d1`). Whole-player RSS peak / poster cache peak / long-run soak still uncertified on real hardware (`HANDOFF §4,§7`). | Measure RSS/FD stability via enhanced `scripts/luma-hil-check.sh` and long soak. |
| `R2-PERF-07` | GPU VRAM / P1 | `player/src/gpu/VulkanTelemetry.cpp:357-385` | **Verified Fixed** | Reads real `budgetProps.heapUsage[i]` (`L358,L366`), passes `m_usedIsSystemWide` flag to `computeAvailableVramMB()` (`L384`) preventing double subtraction; hardcoded `0.5.0` removed. | Multi-GPU NVML PCI bus matching (`nvmlDeviceGetHandleByPciBusId_v2`, `L54`) needs hybrid-GPU HIL check. |
| `R2-PERF-08` | Render / P1 | `player/src/display/VideoViewportItem.cpp:309-311`, `player/src/backend/MpvPlayerController.cpp:2910-2969`, `player/CMakeLists.txt:45-70` | **Verified Fixed** | `mpv_render_context_report_swap` moved to `QQuickWindow::frameSwapped` (`L309-311`); `display-fps-override` reset to `"0"` on non-oversample modes (`L2921,2946,2958,2969`); `VectorIcon.qml` precompiled at build time into native `QtQuick.Shapes` (`CMakeLists.txt:45-70`). | Real 4K60/240fps VFR & heavy 9.4 MiB ASS frame-pacing remain hardware HIL benchmarks. |
| `R2-BUG-01` | Runtime / P0 | `player/src/ipc/HubClient.hpp:241`, `player/qml/components/TicketPokerFanOverlay.qml:184`, `player/qml/views/TicketWalletView.qml:1288` | **Verified Fixed** | Both QML callers now pass `(id, { ...patchMap })` matching `HubClient::updateTicket(int id, const QVariantMap &patch)`. | None. |
| `R2-BUG-02` | Runtime / P0 | `player/src/core/DesktopBridge.hpp:101`, `player/qml/components/Ticket{ShowcaseModal,Modal}.qml` | **Verified Fixed** | Dead `TicketShowcaseModal.qml`, `TicketModal.qml`, and `desktopBridge` references removed (`0 hits` in `TicketWalletView.qml`); `DesktopBridge::picturesDir()` implemented (`L101`). | None. |
| `R2-BUG-03` | Telemetry / P0 | `player/src/backend/DirectHdrLauncher.cpp:576`, `player/src/core/PipelineDiagnostics.cpp` | **Verified Fixed** | `DirectHdrLauncher` observes real `hwdec-current`, `current-vo`, and decoder properties via IPC events (`L576`); embedded-only surface counters are cleanly excluded while external playback is active (`92f6e98`). | Verify all `mediaInfo` fields populate cleanly on real HDR10 Direct HDR launch. |
| `R2-BUG-04` | Stability / P0 | `player/src/backend/MpvPlayerController.cpp:1915,2915-2928` | **Verified Fixed** | Embedded RIFE remains guarded by default unless `LUMA_ALLOW_EMBEDDED_RIFE=1` (`L2916`), `raise_nofile_limit()` raises FD ceiling (`hub/src/sandbox.rs:54`), and `rifeAvailable` reflects runtime guard. | Physical CUDA/VRAM stress under opt-in `LUMA_ALLOW_EMBEDDED_RIFE=1` remains opt-in/experimental. |
| `R2-BUG-05` | Runtime / P0 | `player/qml/Main.qml:548`, `player/qml/components/TicketPokerFanOverlay.qml` | **Verified Fixed** | `Main.qml:548` validates against `validRoutes` whitelist preventing black screen on unknown routes; `qmllint -M` and `luma_qml_tests` run in CI (`qmlErrorCount == 0` enforced in E2E). | None. |
| `R2-BUG-06` | Runtime / P1 | `player/qml/components/FoliaStoryboardWall.qml` | **Verified Fixed** | Obsolete mismatched `forgeFramesReady` 5-arg handler and nonexistent `saveScrapbookFrame` calls removed (`0 hits`). | None. |
| `R2-BUG-07` | Logic / P1 | `player/qml/player/PlayerView.qml:253-269` | **Verified Fixed** | `onPlaybackFinished` checks `watchedSeconds >= minWatch` (`L256,L261`) and `!willAutoPlayNext` (`L257,L260`) so 1-second scrubs and auto-next episodes never trigger auto-forge. | None. |
| `R2-BUG-08` | Settings / P1 | `player/qml/Main.qml`, `player/qml/player/PlayerView.qml`, `player/qml/player/HdrEnhanceDrawer.qml:721-724`, `player/src/audio/PipeWireController.cpp:345-358` | **Verified Fixed** | Legacy `pwNightMode` key completely removed (`0 hits`); unified `nightMode` setting + single `AudioDspPipeline` limiter/EQ path. | None. |
| `R2-BUG-09` | Misc / P1 | `SingleInstanceGuard.cpp:95`, `DetailSheet.qml:52-71`, `OpenUrlModal.qml:122`, `StatsOverlay.qml:40-44`, `TrackDrawer.qml:21-30`, `Main.qml` | **Verified Fixed** | `SingleInstanceGuard` fails open on ACK timeout; `DetailSheet` uses `activeItem` & `fmtList`; `TrackDrawer` displays lang/codec/forced (`L21-30`); hardcoded `"Chou Kaguya-hime!"` removed (`0 hits`); `SettingsView.qml:1976` reads `Qt.application.version`. | `TrackDrawer` still uses `Repeater` for track/chapter lists (fine for typical counts; virtualize only if 100+ tracks observed). |
| `R2-COLOR-10BIT` | Color / P0 | `player/qml/player/PlayerView.qml:565-585`, `player/src/display/VideoViewportItem.cpp:392`, `player/src/backend/MpvPlayerController.cpp:680`, `player/shaders/luma_post.frag:246-249` | **Superseded / Verified Fixed** | `ShaderEffectSource` 8-bit capture removed (`PlayerView.qml:565`), replaced by fused `VideoViewportItem` `GL_RGBA16F` RHI material; `luma_post.frag:246-249` bypasses cleanly at 0% enhancement; `dither-depth=8` fruit dithering enabled (`L680`). | Physical 10-bit gradient / HiDPI verification remains a HIL gate. |
| `R2-AUDIO-LUFS` | Audio / P1 | `player/src/audio/AudioMeterTap.cpp:77-105,265,336,441,540`, `player/qml/player/MusicStage.qml:356` | **Partially Fixed** | True ITU-R BS.1770-4 K-weighting (`kShelf` + `kHpf` + 400 ms 40-block window + surround gain) and `-72.0` floor implemented (fixing `-68` vs `-60` dead `-∞` branch!), **but** `AudioMeterTap.cpp:441` still sets `PW_KEY_STREAM_CAPTURE_SINK = "true"` (system default output sink monitor). | Deferred audio polish (`HANDOFF §7`). |
| `R2-SEC-SSRF` | Security / P0 | `hub/src/providers/iptv.rs:12-116`, `hub/src/vfs/mod.rs:341-359`, `hub/src/mcp/mod.rs:671-682,1309-1318` | **Verified Fixed** | Initial URL + redirect + connect-time DNS rebinding blocked (`SsrfSafeDnsResolver`, tested at `vfs/mod.rs:341`); MCP `is_read_only_effective` reads DB live (`L671`); `capture_composited_frame` gated by read-only mode (`L1310`). | None. |
| `R2-SCALE-500` | Scale / P0 | `hub/src/api/mod.rs:2,566-607`, `hub/src/db/mod.rs:1019-1050,5055`, `player/src/ipc/HubClient.cpp:971,1942-1965,2461-2471` | **Verified Fixed** | Keyset cursor pagination for library/history (`MediaCursor`/`HistoryCursor`), paged IPTV loading up to 20,000 channels (`HubClient.cpp:1942-1965`) + `iptv_channels_fts` FTS5 (`db/mod.rs:1033`), `SearchDropdown` queries hub FTS5 directly (`HubClient.cpp:2461`), `similar_color` scans beyond 1,000 rows (tested at `db/mod.rs:5055`). | Very large libraries (>10k items) still need long-run RSS & poster cache stress verification. |
| `R2-SCAN-PARSE` | Scanner/DB / P1 | `hub/src/scanner/mod.rs:299,356-357,2704-2735`, `hub/src/scanner/subtitles.rs:8`, `hub/src/db/mod.rs:2757-2858` | **Verified Fixed** | Strips `[VCB-Studio]` fansub prefixes & parses `[01]` anime episodes (`L2704-2735`); skips 0-byte corrupted files (`L356-357`); optional symlink traversal (`follow_symlinks`, `L299`); subtitle cap raised to 32 MiB (`subtitles.rs:8`); `update_ticket` runs single transaction & returns `affected > 0` (`db/mod.rs:2806-2809`); `delete_ticket_returning_orphan_still` cleans unreferenced still JPEGs (`L2826-2858`); fake `fallback_palette` removed (`0 hits`). | None. |
| `R2-VP9-NOFILE` | 2026 Platform / P1 | `player/src/core/HwDecRouter.cpp:23-35`, `hub/src/sandbox.rs:54,79-159`, `packaging/luma-hub.service.in` | **Verified Fixed** | `VP9Profile0`/`VP9Profile2` enabled in `HwDecRouter`; `raise_nofile_limit()` & Landlock ABI v4/v6 (`sandbox.rs`) + `sd_notify` + hardened systemd unit (`MemoryHigh`/`ProtectSystem=strict`/`PartOf=graphical-session.target`) implemented. | `VK_NV_optical_flow` built on Arch/NVOF CI only; physical GPU optical-flow validation remains HIL. |

---

## 6. Linux Ecosystem Hardening Items (`LNX-01`..`LNX-21` from `docs/DIAGNOSTIC_REPORT_2026-12-28.md`)

| Original ID | Severity | Current File Path (`b108697`) | Status | Concrete Code / Test Evidence (`b108697`) | Remaining Risk |
|---|---|---|---|---|---|
| `LNX-01` | P1 | `player/CMakeLists.txt:3`, `.github/workflows/ci-{fast,distro-matrix,packaging}.yml` | **Verified Fixed** | Floor lowered to Qt `6.7` (`find_package(Qt6 6.7)`); built and tested in CI on Qt 6.7.3 (Ubuntu 24.04) + Qt 6.12.1 + Debian 13 + Fedora 42 + Arch + openSUSE. | None. |
| `LNX-02` | P1 | `player/CMakeLists.txt:383-420` | **Verified Fixed** | `ENABLE_NVOF_PLUGIN` gracefully skips when `VapourSynth4.h` is absent so Debian/Ubuntu/Fedora/openSUSE build cleanly. | None. |
| `LNX-03` | P1 | `player/src/backend/DirectHdrLauncher.cpp`, `player/src/backend/MpvPlayerController.cpp` | **Verified Fixed** | Runtime mpv version/capability gating adapts Direct HDR options across mpv 0.37–0.42 (verified on Ubuntu 24.04 mpv 0.37 E2E + Debian/Fedora/Arch/openSUSE). | None. |
| `LNX-04` | P1 | `player/src/backend/MpvPlayerController.cpp:3647,3682`, `player/src/audio/dsp/AudioDspPipeline.cpp` | **Verified Fixed** | Fixed `audio-swresample-o` delimiter syntax and error checking so SoXR resampling no longer drops the audio track. | Physical DAC verification deferred (`HANDOFF §7`). |
| `LNX-05` | P1 | `player/src/main.cpp:266-312`, `player/src/display/VideoViewportItem.cpp` | **Verified Fixed** | Honors `QSG_RHI_BACKEND` / software fallback cleanly with real software-upload rendering path (verified in headless matrix & `b26065e`). | None. |
| `LNX-06` | P1 | `hub/src/providers/mod.rs:241-317` | **Verified Fixed** | `should_bypass_proxy()` uses `.no_proxy()` for LAN/local targets and surfaces proxy 502 errors explicitly (`L283`). | None. |
| `LNX-07` | P1 | `hub/src/db/mod.rs:3298-3372`, `hub/src/keyring.rs` | **Verified Fixed** | Missing keyring defaults to session-only `memory` storage (never silent SQLite plaintext) and reports explicit `secret_storage` + `keyring_warning`. | Real Secret Service / Portal backend needs desktop HIL verification. |
| `LNX-08` | P1 | `player/src/platform/IdleInhibitCoordinator.cpp:19-82` | **Verified Fixed** | Tries Wayland `idle_inhibit_v1`, Freedesktop Portal Inhibit, `/org/freedesktop/ScreenSaver`, `/ScreenSaver`, and `org.xfce.ScreenSaver` independently without `AND` coupling. | None. |
| `LNX-09` | P2 | `player/CMakeLists.txt:115-125`, `player/src/core/WaylandNativeBridge.cpp:82-89` | **Partially Fixed** | All 7 Wayland protocol XMLs are probed independently in CMake (`L115-125`) and `WaylandNativeBridge::setBlurRegions()` delegates to `m_adapter`; live compositor blur activation across KWin/GNOME/wlroots remains HIL-verified. | Verify real KWin blur appearance visually on HIL. |
| `LNX-10` | P2 | `player/src/backend/MpvPlayerController.cpp:2540-2558` | **Verified Fixed** | Probes both `libmvtools.so` and `mvtools.so` across standard, multiarch, `~/.local`, and Python site-packages dirs plus mpv VapourSynth filter availability. | None. |
| `LNX-11` | P2 | `player/src/backend/MpvPlayerController.cpp:2630`, `shaders/luma_nvof_interp.vpy` | **Verified Fixed** | Unified multiarch/prefix NVOF `.so` search order between C++ and `luma_nvof_interp.vpy`. | None. |
| `LNX-12` | P2 | `player/CMakeLists.txt:23-29`, `player/src/video/DecodePolicyEngine.cpp` | **Verified Fixed** | Distinguishes `mpv.pc` client API version (`2.0`/`2.2`/`2.5`/`2.6`) from release version and routes hwdec copy-back cleanly when interpolation is active. | Per-codec chroma/extent admission upgraded in Wave 3A (`@decode-probe`). |
| `LNX-13` | P2 | `player/src/core/DisplayColorProbe.cpp:391,525,577-578` | **Verified Fixed** | Session-gated `evaluateSessionColorGate()` prevents cross-DE KWin config bleed and adds zero-fork D-Bus `colord` ICC lookup (`L391`). | Physical GNOME/X11/colord ICC verification remains HIL. |
| `LNX-14` | P2 | `player/src/platform/CapabilityProbe.cpp`, `player/src/video/DecodePolicyEngine.cpp` | **Partially Fixed** | Exact probed profile/bit-depth gating landed (`1b0107e`) and OpenGL fallback routing honors capabilities; Intel free VA-API chroma/extent & NVDEC runtime caps are being completed in Wave 3A (`@decode-probe`). | Verify Intel RPL-S + RTX 4060 live host probe in Wave 3B. |
| `LNX-15` | P2 | `player/src/audio/dsp/AudioDspPipeline.cpp` | **Verified Fixed** | Chains `aresample` after `loudnorm` to preserve output sample rate and avoid unexpected 192 kHz jumps. | Verify under real PipeWire/DAC playback when audio milestone resumes. |
| `LNX-16` | P2 | `hub/src/sandbox.rs:79-159` | **Partially Fixed** | Landlock ABI v4 TCP bind/connect restriction (`L107-109`) and ABI v6 abstract socket/signal scoping (`L110`) implemented with explicit `LandlockStatus` reporting; older kernels (< 6.7) still lack network Landlock by kernel design. | Kernel-version bounded; always pair with app-layer SSRF resolver (`QUAL-06`). |
| `LNX-17` | P2 | `player/src/platform/Mpris2Adapter.cpp:200-208` | **Verified Fixed** | Registers `/org/mpris/MediaPlayer2` first and falls back to `org.mpris.MediaPlayer2.lumacinema.instance<pid>` on multi-instance launch. | Flatpak manifest `--own-name` case mismatch (`LumaCinema` -> `lumacinema`) caught and fixed in Wave 3A. |
| `LNX-18` | P2 | `player/src/display/VideoViewportItem.cpp` | **Verified Fixed** | Removed noisy per-sync `qInfo` and cross-thread signal spam; render errors log only on error change (`b26065e`). | None. |
| `LNX-19` | P3 | `player/qml/Main.qml:14-15`, `player/src/main.cpp` | **Verified Fixed** | `Main.qml` starts `visible: false` so `main.cpp` configures graphics/Vulkan surface before `win->show()`. | None. |
| `LNX-20` | P3 | `packaging/io.lumacinema.LumaCinema.desktop:14`, `README.md` | **Partially Fixed** | `.desktop` MIME list cleaned (no `application/x-cd-image` / `http` / `https`); keep `README.md` dependency matrix synchronized across distros. | Low doc hygiene risk. |
| `LNX-21` | P3 | `player/src/backend/MpvPlayerController.cpp:2518` | **Verified Fixed** | Sets `sub-border-style=background-box` alongside `sub-back-color` in both embedded and Direct HDR modes (`L2518`). | None. |

---

## 7. Honest Bottom-Line Audit Assessment

- **What IS solidly closed at `b108697`**: Almost all historical Report 1 & Report 2 P0 data-loss, CSRF/SSRF/injection/plaintext-credential security holes, QML AOT/qmllint blockers, idle 240 FPS/20 Hz CPU spin bugs, `LIMIT 500` scale walls, 23.5 s subprocess storms, `updateTicket` broken signatures, and Oklab/BT.1886/HLG color math errors are **genuinely fixed in code and backed by real tests**.
- **What is STILL open / requires Wave 3A→3B follow-through**:
  1. `VulkanRingInterop` 3-slot read-lifetime & timeout/device-loss recovery (`HANDOFF §6 #6` — Wave 3A `@vulkan-ring`).
  2. Complete VA-API/NVDEC/V4L2/Vulkan Video chroma+extent probing & watchdog isolation (Wave 3A `@decode-probe`).
  3. Five crisp Wave 3B follow-ups uncovered by this audit: `BE-12` poisoned-mutex SQLite `ROLLBACK`, `QUAL-05` Unix socket parent/mode hardening, `QUAL-07` `VerificationServer` connection/idle limits, `FE-05` `SettingsView` binding break on `activeSection`, and `TM-05` CPU HDR fallback `zscale=t=linear` ordering before `scale`.
  4. Real-hardware HIL certification (real GPU ring interop, physical HDR display, real idle wakeups, long-run memory soak, and deferred audiophile/network/frontend milestones per `HANDOFF §7`).
