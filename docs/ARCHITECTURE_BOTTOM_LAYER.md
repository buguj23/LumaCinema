# ADR-001 & ADR-002: LumaCinema Bottom-Layer Architecture (v2)

- **Status**: Locked (`ADR-001` + `ADR-002`, 2026-12-29)
- **Current implementation amendment**: Section 9 (2026-12-30) supersedes historical engine/NVK/API status claims below.
- **Branch**: `refactor/bottom-layer-v2` (baseline `28601fc`, `v0.7.0`)
- **Scope**: Video decode & zero-copy presentation, Wayland/X11/Headless display adaptation, runtime capability probing, audiophile audio & DSP, deterministic A/V sync, Linux platform integration (Portals / MPRIS2 / Idle-Inhibit), Rust `luma-hub` Media-IO / Range proxy / native keyring / Landlock sandbox, canonical `--self-test --dump-pipeline-json` contract, and GitHub Cloud headless verification & cross-distro packaging.
- **Explicit Non-Goals (Scope Boundary)**: Preserve existing QML visual redesign / Figma Home shell (`LibraryHomeView`, `views/home/*`, `LibraryView`, `TicketWalletView`, `RhineArchiveItem`, `Theme.qml`, `svgtoqml` icons), `hub/src/db/*`, `hub/src/scanner/*`, `hub/src/mcp/*`, `MediaLibraryModel`, `TicketAudioPlayer`, `shaders/presets/*`, and optional `player/src/nvof/*`.

---

## 1. Context & Baseline Flaws Solved

An audit of `HEAD = 28601fc` identified structural bottom-layer bottlenecks that block cross-distro, cross-desktop (Wayland/X11), cross-GPU, and audiophile/videophile excellence:

1. **4-Pass FBO Copy & Per-Frame `glFinish()` Stall**: `MpvVideoItem` (`QQuickRhiItem`) renders `libmpv` (`vo=libmpv`, legacy `vo_gpu`) into a single-buffered `VkImage` via `VulkanExternalVideo` (EGL/OpenGL 4.5 dma-buf import), calls synchronous `glFinish()` every frame on Qt's render thread, blits into `QQuickRhiItem`'s `RGBA16F` FBO, and wraps post-processing in `ShaderEffectSource` (another FBO pass). EGL device matching relies on GPU name string heuristics rather than `deviceUUID` / DRM render-node IDs, and hardcodes 1-plane `ABGR16161616F`.
2. **Split-Brain Video Engine**: True `libplacebo` (`spline`, `st2094-40`, `perceptual`), HDR10/HLG/Dolby Vision, and `wp_color_management_v1` only exist by spawning an external `mpv` OS window (`DirectHdrLauncher`), abandoning in-app UI/OSD/drawers and polling 22 IPC properties per second.
3. **Incomplete Probing & Blocking Subprocess Forks**: `VulkanTelemetry` synchronously spawns `vainfo` (up to 1.2s) and only checks Vulkan Video extension *names* rather than per-codec profiles; `DisplayColorProbe` spawns `colormgr` (up to 700ms) and reads KDE-private `kwinoutputconfig.json` instead of probing `wp_color_manager_v1` / X11 `_ICC_PROFILE`; `HwDecRouter` branches on vendor strings instead of runtime capability probing; `WaylandNativeBridge` binds only 4 protocols (lacking `wp_color_manager_v1`, `wp_presentation`, `wp_fifo_manager_v1`, `wp_commit_timing_manager_v1`, `wp_linux_drm_syncobj_manager_v1`, `zwp_linux_dmabuf_v1` feedback).
4. **PipeWire-Only Audio, Broken Bypass Invariants & Hardcoded 48 kHz Clamp**: `MpvPlayerController` hardcodes `ao=pipewire,pulse,alsa` and `pipewire/<sink>` prefixes with no ALSA Exclusive (`hw:`/`hdmi:`), no D-Bus `org.freedesktop.ReserveDevice1.Audio<N>`, no PipeWire 2ch HBR passthrough guard, and no atomic Bit-Perfect/Passthrough invariants. `loudnorm` hardcodes `aresample=48000` (downsampling 96/192 kHz Hi-Res); queue playback lacks `gapless-audio=yes`.
5. **Platform, Sandbox & Packaging Blockers**: Zero `org.freedesktop.portal.*` integration; Wayland + D-Bus double idle-inhibit; `hub/src/keyring.rs` hard-depends on `secret-tool` CLI (broken in Flatpak & minimal Debian/Ubuntu); `hub/src/sandbox.rs` Landlock allowlists omit `/app` (Flatpak), `$APPDIR` (AppImage), and `$XDG_RUNTIME_DIR/doc` (XDG Document Portal); `hub/Cargo.toml` lacks optional `bundled-sqlite`; `hub/src/vfs/mod.rs` leaves remote streaming to FFmpeg's single-connection reader (duplicate Range fetches on slow seeks, auth headers passed via `0600` temp files in Direct HDR).
6. **Single-Environment CI**: `.github/workflows/ci.yml` only tests `ubuntu-24.04` under `xvfb` + `llvmpipe` OpenGL — no Wayland compositor matrix, no `lavapipe`, no PipeWire/D-Bus mocks, no multi-distro builds, no Flatpak/AppImage verification, and no `--self-test --dump-pipeline-json` diagnostic CLI.

---

## 2. Locked Architectural Decisions & Rejected Alternatives

| Decision Area | Rejected Alternative | Why Rejected | Locked Choice |
|---|---|---|---|
| **Embedded Vulkan Video Engine** | Wait for `MPV_RENDER_API_TYPE_VULKAN` (`vo=libmpv` `gpu-next`) | Verified upstream (Dec 2026): `mpv` Issue `#18343` was **closed NOT PLANNED**; PR `#16818` (OpenGL-only `vo_libmpv` `gpu-next`) remains unmerged. `mpv --wid` on Wayland forces XWayland and destroys HDR. | Clean **`IVideoEngine` + `IVideoSurfaceHost`** seam: **Phase A–C default** = `MpvVideoEngine` + zero-stall Route B `UnifiedSceneGraphHost` (3-slot `VulkanRingInterop`, explicit GPU sync, 0 `glFinish()`, direct `QSGImageNode` / fused `QSGMaterialShader`) + `ExternalWindowHost` (`DirectHdrLauncher`). **Phase D flagship** = in-process `PlaceboCinemaEngine` (`FFmpeg` + `libplacebo 7.387+` + `libass`) targeting Route A `SubsurfaceDirectHost` (`wl_subsurface` + `VkWaylandSurfaceCreateInfoKHR` + Luma-owned `wp_color_management_surface_v1`) & Route B, unlocking in-window HDR + Dolby Vision Profile 5/7(MEL+FEL)/8 + Direct Scanout even on Qt 6.7–6.9 LTS without breaking Mutter CSD. |
| **Playback Core** | Rewrite on GStreamer | Breaks mpv `.glsl` neural shader ecosystem (`ArtCNN`, `CuNNy`, `FSRCNNX`, `SSimDownscaler`), weakens complex ASS/PGS/HDR subtitle control and `display-resample` cadence. | Keep `libmpv` behind `IVideoEngine`; add `PlaceboCinemaEngine` as a sibling engine behind the same interface. |
| **Audiophile DSP (Updated by ADR-002)** | Uncoordinated external CamillaDSP (no A/V sync or passthrough bypass) | Unmanaged out-of-process 65k–131k tap FIR introduces 683–1,365 ms A/V drift and corrupts HBR/DSD bitstreams into static bursts. | **Built-in Managed `CamillaDSP` (`CamillaDspManager`) + In-Graph `lavfi` Fallback**: native distro packages bundle `/usr/libexec/lumacinema/luma-camilladsp` (with system `$PATH` fallback), managed with deterministic v3/v4 YAML generation (PEQ, REW `.wav` FIR up to 131k taps, crossfeed, SoXR/Rubato, auto preamp headroom), loopback WebSocket telemetry, **exact FIR + chunk group-delay compensation into `AvSyncArbiter`**, and **atomic suspend/bypass** on `BitPerfectPcm` / `BitstreamPassthrough` / `DsdDoP` / `DsdNative`; seamlessly falls back to in-graph `lavfi` DSP (preserving native sample rate) when the binary is absent. |
| **Audio Exclusive vs Distribution Track (Updated by ADR-002)** | Flatpak-first distribution blocking host ALSA/DSP | Flatpak blocks `/dev/snd` and `ReserveDevice1` by default (Flathub rejects `--device=all`), handicapping native audiophile setups. | **Primary = Native Distro Packages** (`.deb`, `.rpm`, `.pkg.tar.zst` with unrestricted ALSA Exclusive `hw:`/`hdmi:`, `ReserveDevice1` 3s pause-release, PipeWire Pro Audio, bundled `CamillaDSP`, host Vulkan/VA-API/NVDEC & VapourSynth). **Secondary Optional Track = Flatpak & AppImage**, where `AudioOutputArbiter` cleanly gates ALSA exclusive to `blocked-sandbox` and uses PipeWire Native + XDG Portals + Landlock `/app`/`$APPDIR`/`/run/user/$UID/doc`. |
| **Keyring Backend** | Keep `secret-tool` CLI subprocess | Missing in Flatpak and Debian/Ubuntu unless `libsecret-tools` is installed separately; forces session-only RAM fallback. | Pure-Rust native Linux D-Bus v1 client in `hub/src/keyring.rs`: **`org.freedesktop.secrets`** (native desktop) + **`org.freedesktop.portal.Secret`** (`SCM_RIGHTS` FD-passing + RFC 8439 ChaCha20-Poly1305 encrypted local vault when sandboxed or as fallback), retaining `SecretStore` trait and graceful headless degradation. |
| **Headless Cloud CI** | `modprobe vkms` + `snd-aloop` on GitHub Actions | `ubuntu-24.04` Azure runner kernels omit `vkms.ko` and `/dev/snd`; containers cannot load kernel modules. | Userspace headless compositors (`labwc`, `weston`, `kwin_wayland --virtual`, `mutter --headless`, `sway`, `Xvfb`) + Mesa `lavapipe`/`llvmpipe` + standalone PipeWire `support.null-audio-sink` + `dbus-run-session` mocks (`ReserveDevice1`, `ScreenSaver`, `portal.Desktop`, MPRIS2). |

---

## 3. Five-Layer Capability-Probing Video & Display Architecture

Capability-driven decisions span five layers (`Qt 6.7–6.12`, C++23, optional `LUMA_HAS_WL_*` / `LUMA_HAS_X11` / `LUMA_HAS_ALSA` guards). Runtime driver quirks remain explicit and testable; this is not a claim that every historical heuristic has disappeared:

1. **Layer 1 — Unified Capability Probe (`player/src/platform/CapabilityProbe.{hpp,cpp}`)**:
   - Single source of truth for `SandboxKind` (`None`, `Flatpak`, `AppImage`, `Snap`), `DisplayServerKind` (`Wayland`, `X11`, `Headless`), `PortalCapabilities`, `EnvironmentCapabilities`, `WaylandCapabilities`, `GpuCapabilities`, and `SystemCapabilities`.
   - **Zero blocking subprocess forks**: uses `dlopen("libva.so.2")` + `libva-drm.so.2` for VA-API profiles, `VkPhysicalDeviceIDProperties::deviceUUID` + `VkPhysicalDeviceDrmPropertiesEXT` render node + per-codec `vkGetPhysicalDeviceVideoCapabilitiesKHR` (H.264/HEVC/AV1/VP9) + `VK_PHYSICAL_DEVICE_TYPE_CPU` software rasterizer detection, fast D-Bus portal/colord inspection, and `/.flatpak-info` / `$APPIMAGE` / `/dev/snd` detection.
2. **Layer 2 — Display Adapters & Surface Hosts (`player/src/display/`, `player/src/gpu/VulkanRingInterop.*`)**:
   - `IDisplayAdapter` implementations: `WaylandDisplayAdapter` (single `wl_registry` with `global_remove`, independent `#ifdef LUMA_HAS_WL_*` bindings for `wp_color_manager_v1` per-output probe, `wp_presentation` real VBlank + `ZERO_COPY` feedback, `zwp_linux_dmabuf_v1` v4 feedback, `zwp_idle_inhibit_manager_v1`, `wp_content_type_manager_v1`, `ext_background_effect_manager_v1`, `org_kde_kwin_blur_manager`, plus read-only inventory of `wp_fifo_manager_v1`, `wp_commit_timing_manager_v1`, `wp_linux_drm_syncobj_manager_v1`, `wp_viewporter`, `wp_fractional_scale_manager_v1`, `wp_tearing_control_manager_v1`), `X11DisplayAdapter` (`_ICC_PROFILE`, XRandR refresh, X11 inhibit), and `HeadlessDisplayAdapter`.
   - Strict Wayland ownership rule: **never double-bind WSI-owned surface objects on Qt's `wl_surface`** (avoids `already_exists` compositor protocol kills).
   - `VulkanRingInterop`: 3-slot `VkImage` ring, `deviceUUID`/DRM-node EGL pairing, modifier intersection with `ABGR16161616F -> ABGR2101010 -> ABGR8888` fallback, explicit GPU synchronization (`VK_KHR_external_semaphore_fd` + `GL_EXT_semaphore_fd` -> `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` + `vkImportSemaphoreFdKHR` -> ring-rotated `glFenceSync`), **zero `glFinish()` stalls**.
   - `VideoViewportItem`: `QQuickItem` presenting directly via `QSGImageNode` / fused `QSGMaterialShader` (`luma_post.frag.qsb`), eliminating both the `QQuickRhiItem` intermediate FBO and the `ShaderEffectSource` FBO copy.
3. **Layer 3 — Decode Policy, Watchdog & Shader Chain (`player/src/video/`)**:
   - `IVideoEngine`, `DecodePolicyEngine`, `DecodeFallbackWatchdog`, `RuntimeQuirkTable`: probes **per-codec × per-device** tiers (Tier 0 Vulkan Video -> Tier 1 VA-API DMABUF / NVDEC / V4L2-stateless DMABUF -> Tier 2 `hwdec-copy` -> Tier 3 SW) with live auto-demotion ledger:
     * **AMD RADV (RDNA1+)**: prefer Vulkan Video for AV1/VP9 (avoids Mesa 26.2/26.3 RX 7900 XTX VA-API color-shift bug).
     * **Intel ANV/iHD**: keep VA-API Tier 1 first-class for VVC (H.266); expose SDR tone-map escape toggle while Intel Wayland HDR remains experimental.
     * **NVIDIA Turing–Blackwell (590–620+) & Legacy Pascal (`580xx`)**: Vulkan Video (580+) + NVDEC/CUDA (never depend on `nvidia-vaapi-driver`); Gamescope HDR SDR escape toggle.
     * **Mesa NVK**: runtime per-codec/bit-depth profiles, enabling verified profiles and falling back for missing profiles; no permanent H.264-only restriction.
     * **ARM / Apple Silicon / Headless CI**: V4L2-stateless DMABUF (RPi5/Qualcomm) and clean SW fallback (Asahi M3, `lavapipe`/`llvmpipe`).
   - `ShaderChainManager`: single source of truth for neural `.glsl` chains, active-renderer DP4a probe, `SSimDownscaler` `linear-downscaling=no` rule, and custom user shaders.
4. **Layer 4 — Color Management & Frame Pacing (`player/src/video/{ColorPipelineController,FramePacer}.*`)**:
   - Priority: `wp_color_management_output_v1` -> colord D-Bus / X11 `_ICC_PROFILE` -> DRM EDID -> Rec.709; enforces `noDoubleIcc`, zero double SDR->HDR boost, `sub-hdr-peak=sdr`, and an explicit SDR tone-map escape override.
   - `FramePacer`: consumes real `wp_presentation` refresh period & flip timestamps, detects exact integer cadence (e.g., 24fps @ 120/240 Hz), and publishes a plain `FramePacingInput` struct to `AvSyncArbiter` (zero circular includes).
5. **Layer 5 — Unified Telemetry & Self-Test (`player/src/core/PipelineDiagnostics.*`)**:
   - Produces canonical `schemaVersion: 1` JSON consumed by `StatsOverlay.qml`, `VerificationServer`, and `--self-test --dump-pipeline-json`.

---

## 4. Audiophile Audio, Wait-Free DSP, A/V Sync & Platform Integration

- **Audio Output Arbiter (`player/src/audio/`)**:
  - `AudioCapabilityProbe`: probes PipeWire sinks (`allowed-rates`, `iec958.codecs`, HBR 2ch negotiation risk) and ALSA `hw:`/`hdmi:` cards (`#ifdef LUMA_HAS_ALSA`).
  - `AlsaDeviceReserver`: claims `org.freedesktop.ReserveDevice1.Audio<N>` on Session D-Bus (`INT32_MAX / 2`), responds to `RequestRelease`, and auto-releases after a 3s pause grace timer.
  - `AudioOutputArbiter`: dual-track PipeWire Native (`media.role=Music/Movie`) + ALSA Exclusive (auto-gated to `blocked-sandbox` in Flatpak/Snap). Enforces **Atomic Bypass Invariants** for `BitPerfectPcm`, `BitstreamPassthrough`, `DsdDoP`, and `DsdNative`: unity volume (`100%`), `speed = 1.0`, `replaygain = no`, DSP bypassed, `AudioMeterTap` hard-detached, and `dsd` spdif gated on `libmpv` API >= 2.6.
  - `AudioMeterTap`: decoupled RT ITU-R BS.1770-4 K-weighted 400ms LUFS + 2048-pt Blackman-Harris Goertzel spectrum, stopped whenever bypassed, exclusive, or UI hidden.
- **Wait-Free DSP & Built-in Managed CamillaDSP (`player/src/audio/dsp/`, ADR-002)**:
  - `AudioDspPipeline` swaps immutable `std::shared_ptr<const DspConfigSnapshot>` lock-free and compiles deterministic in-graph `lavfi` chains: 10+ band PEQ + AutoEQ parser, `afir` FIR convolution with >150ms video group-delay warning, `bs2b`/`sofalizer` crossfeed/HRTF, `alimiter` True Peak limiter, ReplayGain / **native-sample-rate `loudnorm`** (fixing the hardcoded `aresample=48000` downsample), SoXR precision/phase, and `scaletempo2`/`rubberband` pitch-preserving speed.
  - **`CamillaDspManager` (`player/src/audio/dsp/CamillaDspManager.{hpp,cpp}`, implementing `IExternalDspBridge`)**:
    * Binary discovery: bundled `/usr/libexec/lumacinema/luma-camilladsp` (or `/usr/lib/lumacinema/luma-camilladsp` / `<appdir>/camilladsp`) -> fallback to system `camilladsp` in `$PATH` -> graceful `available=false` fallback to in-graph `lavfi` DSP.
    * Deterministic CamillaDSP v3/v4 YAML compiler (`generateConfigYaml`) covering PEQ biquads, REW `.wav` FIR convolution up to 131k taps, crossfeed matrix, SoXR/Rubato resampler, auto preamp headroom, and PipeWire / ALSA exclusive capture & playback.
    * Managed `QProcess` sidecar (`-p <ephemeral_port> -a 127.0.0.1 <cfg.yml>`) with strict RAII teardown (zero orphans), lightweight loopback WebSocket telemetry, exact `chunksize/queuelimit + firPeakSampleOffset` latency compensation into `AvSyncArbiter` (`externalDspLatencyMs`), atomic bypass on `BitPerfectPcm` / `BitstreamPassthrough` / `DsdDoP` / `DsdNative`, and diagnostics JSON fields (`camillaDspAvailable`, `camillaDspActive`, `camillaDspLatencyMs`, `camillaDspConfigPath`).
- **Deterministic A/V Sync & Cache Budget (`player/src/sync/`)**:
  - `AvSyncArbiter`: takes plain `FramePacingInput` + `AudioSessionMode` + external DSP latency + per-device latency offsets -> deterministic `SyncDecision` enforcing `passthroughNoDisplayResample` (forbidding `video-sync=display-resample` during passthrough/bit-perfect/DoP) and enabling `PureAudioFreeRun` + `gapless-audio=yes`.
  - `CacheBudgetPolicy`: bounds demuxer cache and pure-audio RAM preload from `/proc/meminfo` `MemAvailable` while preserving 1 MiB idle shrink.
- **Linux Desktop Platform (`player/src/platform/`)**:
  - `IdleInhibitCoordinator`: strictly single-owner (`noDoubleInhibit`) priority chain: Wayland `zwp_idle_inhibit_v1` callback -> `org.freedesktop.portal.Inhibit` -> D-Bus `ScreenSaver` chain -> X11 `xdg-screensaver`.
  - `PortalAdapter`: Qt6 D-Bus adapter for `org.freedesktop.portal.Desktop` (`Inhibit`, `OpenURI.OpenDirectory` via `O_PATH` fd, `GlobalShortcuts`, `Background.RequestBackground`).
  - `Mpris2Adapter`: decoupled MPRIS2 service retaining multi-instance `instance<pid>` naming and adding `Seeked`, `LoopStatus`, `Shuffle`, `MinimumRate`/`MaximumRate`, and `mpris:artUrl`.

---

## 5. Rust `luma-hub` Media-IO, Range Proxy, Native Keyring & Landlock

- **`hub/Cargo.toml`**: adds optional `bundled-sqlite = ["rusqlite/bundled"]` for self-contained AppImages while keeping default system `libsqlite3` unchanged for distro packages; adds **zero** new external crates.
- **Landlock Sandbox (`hub/src/sandbox.rs`)**: cleanly builds read-only allowlists from runtime environment:
  - Standard system dirs (`/usr`, `/lib*`, `/bin`, `/sbin`, `/etc`, `/proc`, `/sys`, `/opt`, `/run/opengl-driver`).
  - Flatpak `/app` (read+exec when present) and XDG Document Portal `$XDG_RUNTIME_DIR/doc` / `/run/user/$UID/doc` (read-only, non-exec, strictly when `/.flatpak-info` or `FLATPAK_ID` is active).
  - AppImage `$APPDIR` (read+exec when set to a valid absolute directory, rejecting broad paths like `/`, `/home`, `/root`, `$HOME`).
- **Native D-Bus Keyring (`hub/src/keyring.rs`)**:
  - Eliminates the `secret-tool` CLI subprocess via a pure-Rust Linux D-Bus wire-protocol v1 client over the session Unix socket (supporting `EXTERNAL` auth, `NEGOTIATE_UNIX_FD`, `SCM_RIGHTS` FD passing, and UID ownership verification).
  - Native desktop: speaks `org.freedesktop.secrets` (`OpenSession("plain")`, `Unlock`, `CreateItem`, `SearchItems`, `GetSecrets`, `Delete`).
  - Flatpak (`/.flatpak-info` / `FLATPAK_ID`) or fallback: speaks `org.freedesktop.portal.Secret.RetrieveSecret` via `SCM_RIGHTS` pipe FD + `Request.Response`, deriving a 256-bit key to maintain an authenticated RFC 8439 ChaCha20-Poly1305 vault (`portal-secrets.v1.enc`, mode `0600`, atomic rename).
  - Headless CI / no D-Bus: degrades gracefully to session-only RAM sentinel (`__luma_mem__:`), never writing plaintext credentials to SQLite.
- **Media-IO, Range Cache & Loopback Stream Proxy (`hub/src/media_io/`, `hub/src/providers/`, `hub/src/vfs/`, `hub/src/api/`)**:
  - `MediaByteSource` trait (`HttpByteSource` with `HEAD` + `bytes=0-0` probe, LAN proxy bypass `LNX-06`, SSRF redirect guard; extensible to SFTP/SMB).
  - `MediaProvider` trait (`WebDavProvider`, `JellyfinEmbyProvider`, `HttpProvider` + `IptvFetcher`; backward-compatible `hub/src/vfs/mod.rs` facade).
  - `ConcurrentRangeCache`: fixed aligned chunks (2 MiB video / 512 KiB audio), LRU memory budget cap, **in-flight singleflight deduplication**, **seek-generation stale prefetch cancellation**, and **bounded pure-audio RAM preload** (0ms seek, zero NAS spin-up stutter).
  - `MediaStreamProxy`: loopback-only HTTP/1.1 `127.0.0.1:0/s/<256-bit-csprng-token>[/<filename>]` server supporting `HEAD`, `GET`, `Range`/`206 Partial Content`/`416`, `keep-alive`, strict loopback `Host` & `Origin` rejection, sliding TTL expiry, and zero credential exposure outside `luma-hub`.
  - Wired via JSON-RPC method `sources.resolve_stream` in `hub/src/api/mod.rs` (live/HLS/DASH bypass cleanly to direct URL+headers; seekable HTTP/WebDAV/Jellyfin/Emby return proxy URL with `httpHeaders: []`).

---

## 6. Canonical `--self-test --dump-pipeline-json` Contract (`schemaVersion: 1`)

### CLI Invocation & Exit Codes
```text
luma-cinema --self-test [--media <path>] --dump-pipeline-json <path|-> \
  [--self-test-duration-ms <ms>] [--self-test-profile probe-only|video|hdr|audio] [--unmute]
```
- Implies `--new-instance`, disables `luma-hub` auto-spawn, and defaults to muted audio unless `--unmute` is passed.
- Exit codes: `0` = all invariants pass; `1` = pipeline/invariant failure; `2` = initialization failure; `3` = timeout.

### Top-Level JSON Schema (`schemaVersion: 1`)
- `schemaVersion`: `1`
- `env`: `{ distro, kernel, sandboxKind, qpaPlatform, displayServer, desktop }`
- `wayland`: `{ connected, globals, activeProtocols }`
- `gpu`: `{ rhiBackend, renderPath, vulkanDevice, vulkanDeviceType, driverId, driverVersion, deviceUuid, renderNode, vulkanVideoCodecs, vaapiProfiles, dmabufZeroCopy, dp4aSupported, isSoftwareRasterizer }`
- `displayColor`: `{ compositorManagesColor, sourceKind, detectedGamut, effectiveTargetPrimaries, toneMapping, transfer, hdrPassThroughActive, sdrEscapeOverride }`
- `video`: `{ engine, surfaceHost, requestedTier, activeTier, hwdecSelected, hwdecActive, fallbackReason, fallbackEvents, fboCopiesPerFrame, interopSyncMode, codec, pixFmt, hdrFormat, decodedFrames, droppedFrames, presentationRefreshNs, zeroCopyScanout, p50FrameMs, p99FrameMs }`
- `audio`: `{ backend, activeSink, detectedSinks, sessionMode, bitPerfectActive, sampleRateSrcHz, sampleRateOutHz, bitDepth, passthroughCodecs, hbr2chRiskDetected, reserveDeviceState, dspBypassed, dspStagesActive, dspLatencyMs, camillaDspAvailable, camillaDspActive, camillaDspLatencyMs, camillaDspConfigPath, momentaryLufs, peakDbfs }`
- `sync`: `{ clockMaster, mpvVideoSync, effectiveAudioDelayMs, gaplessActive, cacheBudgetMB, reason }`
- `desktop`: `{ mprisBusName, mprisRegistered, idleInhibitBackend, idleInhibitActive, portals, landlockAbi }`
- `process`: `{ rssMB, threads, fdCount, startupMs, firstFrameMs, qmlErrorCount }`
- `invariants`: `{ noDoubleInhibit, noDoubleIcc, bitPerfectNoResample, passthroughNoDisplayResample, zeroGlFinishStall, zeroCrash }`

---

## 7. GitHub Cloud Verification & Cross-Distro Packaging Matrix

Because local developer hardware is a single rolling distro (CachyOS/Arch, 15 GiB RAM, no Docker/Podman, no `sway`/`labwc`/`weston`/`flatpak-builder`/`appimagetool`), heavy matrix builds, headless compositor testing, sanitizers, and packaging are offloaded to 5 modular GitHub Actions workflows:

1. **`ci-fast.yml`**: Parallel `rust-hub` (`libsqlite3-dev`, `liburing-dev`, fmt/clippy/test/release), `cpp-build-test` (Qt `6.7.3` & `6.12.1`, `ccache`, `ctest`, `qmllint`), `cpp-nvof-asan` (`ENABLE_NVOF_PLUGIN=ON` + `ENABLE_SANITIZERS=ON`), `lint-static` (`test_color_math.py`, `py_compile`, `shellcheck`, `desktop-file-validate`, `appstreamcli --pedantic --no-net`), and `e2e-ubuntu-lts`.
2. **`ci-headless-matrix.yml`**: Executes `tests/headless_matrix.py` across `xvfb-x11`, `sway` (`ubuntu-24.04`), and `labwc` / `weston` / `kwin6` / `mutter` (`fedora:42` / GHCR image) with Mesa `lavapipe`/`llvmpipe`, headless PipeWire `support.null-audio-sink`, and `dbus-run-session` mocks (`tests/dbus_mocks.py`), asserting `--self-test --dump-pipeline-json` `schemaVersion: 1` invariants against synthetic H.264/HEVC-10bit-HDR/AV1/FLAC-192kHz streams (`tests/fixtures.py`) and publishing a scorecard to `$GITHUB_STEP_SUMMARY`.
3. **`ci-distro-matrix.yml`**: Clean container builds, unit tests, `cmake --install`, and SONAME/mpv-flag audits across `debian:trixie`, `fedora:42`, and `archlinux:latest`.
4. **`ci-packaging.yml` (ADR-002 Priority Order)**:
   - **Track 1 (PRIMARY — Native Distro Packages)**:
     * **Debian 13 (`trixie`) & Ubuntu 24.04 (`noble`) `.deb`**: `packaging/debian/` + `lintian` + install smoke test, with optional bundled `/usr/lib/lumacinema/luma-camilladsp` (or `/usr/libexec/lumacinema/luma-camilladsp`).
     * **Fedora 42+ & openSUSE Tumbleweed `.rpm`**: portable `packaging/fedora/lumacinema.spec` + `rpmbuild` + `rpmlint`.
     * **Arch / CachyOS `.pkg.tar.zst`**: `packaging/arch/PKGBUILD` + `makepkg` + `namcap` in `archlinux:latest`.
     * **Bundled `camilladsp` companion build job**: cached Rust build of pinned `camilladsp` (`--features pipewire-backend` + ALSA) packaged into native releases without slowing fast PR CI.
   - **Track 2 (SECONDARY — Optional Sandbox / Portable)**:
     * **Flatpak**: `packaging/flatpak/io.github.buguj23.LumaCinema.yml` + `flatpak-builder-lint` + in-sandbox `--self-test` verifying Landlock `/app` + `$XDG_RUNTIME_DIR/doc` + Portal Secret fallback.
     * **Portable AppImage**: `ubuntu-24.04` (glibc 2.39) + Qt `6.7.3` + `bundled-sqlite`, cross-distro smoke-tested inside `debian:trixie` & `fedora:42` containers.
5. **`ci-images.yml`**: Weekly GHCR base image refresh (`ghcr.io/buguj23/lumacinema-ci:fedora42`) to keep PR matrix runs fast.

---

## 8. ADR-002 Amendment Summary (2026-12-29)

ADR-002 supersedes two specific priorities in ADR-001 at explicit user direction while preserving all Phase 1–2 interfaces and invariants:
1. **Primary Distribution Flip**: Native distro packages (`.deb`, `.rpm`, `.pkg.tar.zst`) are promoted from Track C to **Track 1 (Primary)** so users receive unrestricted ALSA exclusive, `ReserveDevice1`, PipeWire Pro Audio, host Vulkan/VA-API/NVDEC, VapourSynth, and D-Bus Secret Service out of the box. Flatpak and AppImage remain supported as **Track 2 (Optional Secondary)** with full Landlock (`/app`, `$APPDIR`, `/run/user/$UID/doc`) and XDG Portal (`Inhibit`, `OpenURI`, `Secret`) hygiene.
2. **Built-in Managed CamillaDSP**: `CamillaDspManager` is elevated from an external-only hook to a first-class bundled companion sidecar (`/usr/libexec/lumacinema/luma-camilladsp` with `$PATH` fallback), strictly governed by `AvSyncArbiter` latency compensation and `AudioOutputArbiter` atomic passthrough/bit-perfect bypass, with seamless fallback to in-graph `lavfi` DSP whenever the sidecar is unavailable.

## 9. Framework-First Amendment (2026-12-30)

The latest user direction prioritizes capability grades, engine/surface ownership,
frame scheduling and power, bounded cache/memory, configuration/extensions, then
diagnostics and the experience layer. Preserve completed audio work; further
audio tuning is deferred, not silently claimed complete.

- `MpvPlayerController` and `NativeVideoEngine` implement `IVideoEngine`;
  `VideoViewportItem` implements `IVideoSurfaceHost`. `MpvVideoEngine`,
  `PlaceboCinemaEngine` and `SubsurfaceDirectHost` above are historical design
  names. The native FFmpeg/libplacebo decoder, GL/Vulkan Qt surface, bounded
  scheduling/ordinary PCM, runtime surface probe, controller selection,
  authenticated hub proxy integration, persisted default-off QML switch, and
  entry-scoped mpv fallback are implemented; mpv remains the default. Native
  output is Rec.709/BT.1886/100 nits SDR via CPU decode, with verified live
  HDR10 (PQ) and HLG tone/gamut mapping and Dolby Vision frame-level fallback,
  not physical HDR scanout, Dolby Vision P7 FEL/RPU, or hardware decode/scanout
  zero-copy. See [NATIVE_PLACEBO_ENGINE.md](NATIVE_PLACEBO_ENGINE.md) for evidence.
- [mpv #18343](https://github.com/mpv-player/mpv/issues/18343) is closed
  `not_planned`; [PR #16818](https://github.com/mpv-player/mpv/pull/16818)
  is **closed unmerged** as of 2026-11-22. Stock caller-owned libmpv render API
  still provides no Vulkan API. External `gpu-next` is the implemented
  default HDR libplacebo route; external identity uses observed `current-vo`.
- Replace external full-state polling with property observations and reconnect
  subscriptions. Frame statistics have no query-time heap allocation. Protocol
  feedback is not equivalent to the hardware-clock flag.
- Diagnostic schema v1 adds `capabilities` with available/selected/active/reason.
  Shared DMA-BUF frames, compositor direct scanout, HDR output transfer and WSI
  explicit sync are separate facts. Native capability probing is distinct from
  requested selection and successful texture-ready playback; runtime diagnostics
  also report `sourceColor`, `videoDecoder`, `sceneGraphFrameColor`, and
  `sceneGraphEngine`.
- Reference designs/licenses are recorded in
  [REFERENCES_BOTTOM_LAYER.md](REFERENCES_BOTTOM_LAYER.md) and
  [LICENSING_AND_COMPLIANCE.md](LICENSING_AND_COMPLIANCE.md); live CI/HIL
  status is tracked in [archive/HANDOFF_2026-12-30.md](archive/HANDOFF_2026-12-30.md) and
  [archive/FINAL_PLAN_2026-12-30.md](archive/FINAL_PLAN_2026-12-30.md) (historical framework
  microbenchmarks are archived in
  [archive/FRAMEWORK_PROGRESS_2026-12-30.md](archive/FRAMEWORK_PROGRESS_2026-12-30.md)).

## 10. HDR-01 Integration, Color Controls & Provenance Amendment (2026-12-31)

- **Native Controller, Fallback & PipeWire Hardening**: `MpvPlayerNative` uses
  entry-scoped `activeFallbackEntry` suppression, preserves `--native-video-engine`
  CLI opt-in (`cliOverride`) across Hub restores, and routes unsupported shader,
  tone, or PipeWire DSP/exclusive/passthrough settings through
  `deferNativeUnsupported`. `NativeAudioOutput` adds a 300 ms `pw_loop_add_timer`
  grace debounce for transient WirePlumber `STREAMING -> PAUSED -> STREAMING`
  relinks while failing promptly on permanent route loss or `onGlobalRemoved`.
- **HDR10/HLG Pixel Verification & Dolby Vision Fallback**:
  `tests/native_color_controls.py` (`luma_native_color_controls`) verifies live
  PQ and HLG tone/gamut mapping pixels against applied scene-graph settings
  revisions. `NativeMediaDecoder` checks frame-level Dolby Vision RPU/metadata
  and triggers diagnosed mpv fallback even when container headers omit DV tags.
  `scripts/luma-hil-check.sh --check-native-hdr [--native-hdr-media <file>]`
  validates real discrete/integrated Vulkan GPU native HDR10-to-SDR playback.
- **Native-OFF Isolation & Packaging Provenance**:
  `.github/scripts/stage-ubuntu-libmpv.sh` verifies `ENABLE_NATIVE_PLACEBO_ENGINE=OFF`
  without native media development packages present, plus `readelf -d` zero
  native `DT_NEEDED` linkage. AppImage builds record Ubuntu media package
  provenance (`packaging/appimage/media-provenance.py`), test `LD_LIBRARY_PATH`
  `libmpv` replacement (`packaging/appimage/check-mpv-override.sh`), and archive
  SHA-256-verified Ubuntu source packages (`packaging/appimage/archive-media-source.py`).
  Ubuntu 24.04 `.deb` and AppImage also embed Qt 6.7.3 + ICU 73.2 source and
  license records (`packaging/ci/qt-sdk-source.py`).
- **Embedded `libmpv` OpenGL Shader Constraint & 2x Upscale Regression Gate**:
  Embedded `libmpv` always uses `MPV_RENDER_API_TYPE_OPENGL` (only Direct HDR
  `gpu-next` and Native `libplacebo` run shaders on Vulkan). `tests/fixtures.py`
  generates `upscale_orient_320x180.mkv` (with patent-free FFmpeg encoder
  fallbacks), and `tests/upscale_shader_regression.py` (invoked by
  `tests/headless_matrix.py` in `ci-headless-matrix.yml` and
  `scripts/luma-hil-check.sh`) renders it into a `>=640x360` (`>1.3x` WHEN
  trigger) surface across `artcnn`, `cunny`, `fsrcnnx`, and `chroma`, asserting
  reference-matched luminance (no `Y=0` / `RGB=[0, 13, 127]` collapse), upright
  orientation, and zero `error C` / `status=0` shader compile errors.
