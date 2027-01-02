# Bottom-layer reference matrix

Checked 2026-12-30 against primary repositories, their license notices and API
metadata. Dates below are **last upstream push/activity**, not release dates,
support guarantees or benchmark results. A recent push may be documentation or
automation, not proof of code quality. GitHub SPDX detection is incomplete for
multi-license repositories; primary notices take precedence.

We borrow architectural/interface ideas, not GPL/AGPL application source, artwork,
animations or shader implementations. MIT applies to LumaCinema-owned source,
not automatically to a combined binary linked with distribution GPL libraries.
Native packaging must preserve dependency licenses and corresponding-source
obligations. Existing third-party shaders and the separately managed CamillaDSP
binary retain their own notices; this document imports no third-party code.

Status: **wired** = real current code path; **reserved** = future interface or
design, not a functioning implementation; **deferred** = deliberately postponed
by the latest audio/experience priority amendment. CI/HIL verification remains
distinct from the existence of code.

## Engines, rendering and clients

| Project / primary source | License boundary | Activity observed | Design worth learning | LumaCinema landing point | Status |
|---|---|---|---|---|---|
| [mpv/libmpv](https://github.com/mpv-player/mpv), [Copyright](https://github.com/mpv-player/mpv/blob/master/Copyright) | Default GPL-2.0-or-later; LGPL-2.1-or-later build is conditional, not achieved merely by a flag | 2026-12-29 | Explicit engine/render API boundary, property observation, decode fallback, ASS/subtitles, profile-driven options | `IVideoEngine`, `MpvPlayerController`, `VideoViewportItem`, `DecodePolicyEngine`, external IPC | Wired; legacy embedded GL boundary retained |
| [libplacebo](https://github.com/haasn/libplacebo) | LGPL-2.1-or-later | 2026-12-29 | GPU resource lifetime, frame queue, high precision, metadata-driven HDR/tone/gamut mapping | External `gpu-next` (default HDR) + experimental default-off `NativePlaceboRenderer` / `libluma-placebo-libav.so.1` behind `IVideoEngine` | External wired; experimental native wired (Rec.709 SDR); physical HDR/subsurface reserved |
| [FFmpeg](https://github.com/FFmpeg/FFmpeg/blob/master/LICENSE.md) | LGPL-2.1-or-later by default; optional GPL/version-3/nonfree components change redistribution | 2026-12-29 | Demux/decode separation, AVHWFramesContext, bounded send/receive, timestamps and side data | libmpv decode; hub real extraction; experimental default-off `NativeMediaDecoder` (CPU decode + DV frame fallback) | Wired; native hardware zero-copy decode reserved |
| [VLC/libVLC](https://github.com/videolan/vlc) | VLC GPL-2.0-or-later; libVLC/library modules have separate LGPL notices | 2026-12-29 | Module capability ranking, stream/demux/decoder separation, clock and output ownership | Capability ladder and extension/configuration boundary; no VLC source copying | Design reference |
| [Kodi](https://github.com/xbmc/xbmc) | GPL-2.0-or-later plus component notices | 2026-12-29 | Player-core boundary, NFO metadata, add-on manifests, audio/video clock control | Existing NFO scanner; future signed/permissioned provider manifests | NFO wired; add-ons reserved |
| [Jellyfin Desktop](https://github.com/jellyfin/jellyfin-desktop) | GPL-2.0-or-later | 2026-12-20 | Server/client separation, direct play, reconnect and backend-specific playback | `providers/jellyfin_emby.rs`, hub stream proxy and authenticated VFS | Browse/stream wired; progress/subtitle parity pending |
| [Jellyfin mpv shim](https://github.com/jellyfin/jellyfin-mpv-shim) | GPL-3.0 with upstream dependency/component notices; check `LICENSE.md` | 2026-12-28 | Remote-session control separated from mpv IPC; seek/track/state synchronization | Hub-owned credentials, ordered external IPC, future server session reporting | Playback wired; session reporting reserved |
| [Plex mpv shim](https://github.com/iwalton3/plex-mpv-shim), [Plex developer ecosystem](https://www.plex.tv/) | Shim MIT; Plex proprietary service/client terms are not a source-code grant | 2025-10-20; not counted as recently active | Client/server direct-play negotiation and remote control | `providers/plex.rs` (`PlexProvider`), ephemeral `X-Plex-Token` headers, `/:/timeline` playback reporting | Wired in hub (`hub/src/providers/plex.rs`); remote-control cast/companion reserved |
| [Celluloid](https://github.com/celluloid-player/celluloid) | GPL-3.0-or-later | 2026-12-08 | Lean libmpv frontend, controls/playlist separated from renderer and preferences | Engine-agnostic QML controls, configuration validation | Design reference; existing controls wired |
| [Haruna](https://invent.kde.org/multimedia/haruna), [mirror](https://github.com/KDE/haruna) | GPL-3.0-or-later application; GPL-2.0-or-later/BSD/CC notices also present | 2026-12-28 | Qt/QML + libmpv, configurable bindings, chapter skip, seek previews, explicit custom commands | Existing subtitle/seek-preview paths; future typed command/profile registry | Existing features wired; registry reserved |
| [SMPlayer](https://github.com/smplayer-dev/smplayer) | GPL-2.0-or-later | 2026-12-29 | Process backend transport, media-specific settings and recovery | Ordered Direct HDR transport, playback session generations | Wired; richer per-media preferences pending |

## Music, lyrics and network protocols

| Project / primary source | License boundary | Activity observed | Design worth learning | LumaCinema landing point | Status |
|---|---|---|---|---|---|
| [Strawberry](https://github.com/strawberrymusicplayer/strawberry) | GPL-3.0-or-later | 2026-12-29 | Music-library metadata, queues, collection indexing, device settings | Existing hub music catalog/queue; richer music library after framework | Design reference; expansion deferred |
| [Elisa](https://invent.kde.org/multimedia/elisa), [mirror](https://github.com/KDE/elisa) | LGPL-3.0 family plus file-level KDE notices | 2026-12-26 | Qt model/view separation, accessible controls, persistent music collection | `MediaLibraryModel`, later music-focused QML and accessibility | Existing model wired; experience deferred |
| [Lollypop](https://gitlab.gnome.org/gnumdk/lollypop) | GPL-3.0-or-later; verify primary license before reuse | 2026-07-13 GitLab activity; less recent than other candidates | Album-oriented navigation, metadata and artwork loading | Future album/artist views; bounded asynchronous image cache | Deferred; not mislabeled as fast-moving |
| [Amberol](https://gitlab.gnome.org/World/amberol) | GPL-3.0-or-later; primary GNOME repository is authoritative | 2026-12-19 GitLab activity | Minimal playback surface, adaptive artwork palette, straightforward queue | Future music stage without perpetual hidden animation | Deferred |
| [Tauon](https://github.com/Taiko2k/Tauon) | GPL-3.0-or-later | 2026-12-28 | Large music collections, playlists, remote libraries and output-device UX | Music-provider and cache boundaries in hub; later keyboard-friendly queues | Design reference; expansion deferred |
| [Folia](https://github.com/chthollyphile/folia-major), [technical notes](https://github.com/chthollyphile/folia-major/blob/main/docs/technical.md) | **AGPL-3.0**; do not copy its animation/Stage API implementation into MIT code | 2026-12-28 | Fullscreen timed lyrics, source modules, local/Navidrome/multi-platform inputs, separate remote stage/control surface | Independently designed timestamped lyric model, bounded visible-word geometry, shared media clock, reduced-motion and hidden-window gating | Deferred; no Folia code/assets imported |
| [Navidrome](https://github.com/navidrome/navidrome) | GPL-3.0-or-later server; wire protocol implementation need not copy server code | 2026-12-29 | Lightweight server, Subsonic/OpenSubsonic protocol compatibility, direct stream and metadata | `providers/subsonic.rs` (`OpenSubsonicProvider`) credential-only hub client and range proxy | Wired in hub (`hub/src/providers/subsonic.rs`); dedicated music UX expansion deferred |
| [OpenSubsonic](https://opensubsonic.net/), [spec repository](https://github.com/opensubsonic/opensubsonic.github.io), [Subsonic API](https://www.subsonic.org/pages/api.jsp) | OpenSubsonic specification repository Apache-2.0; Subsonic server licensing is separate | 2026-12-21 | Capability/extension negotiation; album/song/cover/lyrics endpoints and authenticated streaming | `providers/subsonic.rs` (`OpenSubsonicProvider`, API `1.16.1`), ephemeral `Authorization` headers, `/rest/scrobble.view` | Wired in hub (`hub/src/providers/subsonic.rs`); extended lyrics/extension negotiation reserved |

## Platform, scheduling, power and Rust

| Project / primary source | License boundary | Activity observed | Design worth learning | LumaCinema landing point | Status |
|---|---|---|---|---|---|
| [PipeWire](https://gitlab.freedesktop.org/pipewire/pipewire), [license notice](https://github.com/PipeWire/pipewire/blob/master/LICENSE) | MIT majority; ALSA SPA contains LGPL code; JACK server has GPL-2.0 boundary | 2026-12-22 mirror push | Graph-owned node/link lifetimes, registry events, RT/control-thread isolation and explicit confirmation | `PipeWireController`, managed DSP and metering interfaces | Basic and managed paths wired; further audio tuning deferred |
| [WirePlumber](https://gitlab.freedesktop.org/pipewire/wireplumber), [mirror](https://github.com/PipeWire/wireplumber) | MIT | 2026-12-29 | Policy is separate from transport; metadata/default-device selection and route recovery | Existing default sink resolution; isolated CI session manager | Wired; policy tuning deferred |
| [GStreamer](https://gitlab.freedesktop.org/gstreamer/gstreamer), [mirror](https://github.com/GStreamer/gstreamer) | LGPL-2.1-or-later core; plugin/dependency licenses vary | 2026-12-29 | Caps negotiation, bounded queues/backpressure, explicit bus/state transitions, Rust plugin model | Capability/engine seam and hub bounded producer/consumer paths, not a wholesale engine rewrite | Design reference |
| [Qt Multimedia](https://code.qt.io/cgit/qt/qtmultimedia.git/), [mirror](https://github.com/qt/qtmultimedia) | Commercial/LGPL-3.0/GPL alternatives and module/file exceptions | 2026-12-29 | Platform backend isolation, asynchronous state/events, device capabilities | QML shell and existing ticket audio; avoid a second competing main playback clock | Wired narrowly |
| [SDL](https://github.com/libsdl-org/SDL) | Zlib | 2026-12-29 | Device/renderer abstraction, event-driven loop and platform fallback | Interface design only; no additional competing UI/event loop | Design reference |
| [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots) | MIT | GitHub `swaywm/wlroots` archived since 2022; **do not use it to infer current activity** | Compositor-global capability discovery, buffer ownership and output events | Wayland adapter; Sway/Labwc headless verification | Wired; canonical GitLab used for future research |
| [KWin](https://invent.kde.org/plasma/kwin), [mirror](https://github.com/KDE/kwin) | GPL-2.0-or-later and many file-level notices | 2026-12-28 | Surface/output color ownership, explicit sync and presentation feedback | Safe read-only output probe; never bind competing color/FIFO objects to Qt-owned surface | Wired probe; Qt/WSI activation requires evidence |
| [Mutter](https://gitlab.gnome.org/GNOME/mutter), [mirror](https://github.com/GNOME/mutter) | GPL-2.0-or-later | 2026-12-28 | Compositor timing, power/visibility transitions and protocol ownership | Headless matrix, capability-driven fallback without GNOME-name branching | Wired tests/adapters |
| [Wayland protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols) | MIT-style protocol XML/code notices; inspect each source notice | Canonical maintained project; no fabricated latest commit date | `presentation-time`, `linux-dmabuf`, `linux-drm-syncobj`, `fifo`, `commit-timing`, `color-management`, fractional scaling and content type | `WaylandDisplayAdapter`; own subsurface reserved for future engine | Supported protocols wired; advertised vs active distinguished |
| [Vulkan specification](https://github.com/KhronosGroup/Vulkan-Docs), [headers](https://github.com/KhronosGroup/Vulkan-Headers) | Specification/document and Apache-2.0 header licensing differ | 2026-12-29 docs push | Query actual codec/profile/bit depth, device UUID, external-memory and sync capabilities, not extension names alone | `CapabilityProbe`, decode planner, 2-slot interop | Wired; physical-GPU performance/HDR require HIL |
| [VA-API/libva](https://github.com/intel/libva/blob/master/COPYING) | MIT-style grant | 2026-12-21 | Profile-specific decode probing tied to the actual DRM render node | Existing headerless VA-API probe and fallback | Wired; do not substitute vendor-name guesses |
| [NVIDIA Video Codec SDK / NVDEC](https://developer.nvidia.com/video-codec-sdk) | NVIDIA SDK terms; not an unrestricted OSS code grant | Maintained vendor SDK; no unverified version/date claim | Runtime library availability and per-codec support vs engine interop feasibility | NVDEC runtime discovery and decode watchdog; NVOF optional backend | Wired runtime path; physical-GPU gate remains |
| [MPRIS2](https://specifications.freedesktop.org/mpris-spec/latest/) | Protocol specification and implementations have distinct notices | Maintained standard; no fabricated revision date | Engine-neutral metadata, real capabilities, property events and single inhibit owner | `Mpris2Adapter`, `IdleInhibitCoordinator` | Wired |
| [xdg-desktop-portal](https://github.com/flatpak/xdg-desktop-portal) | LGPL-2.1-or-later majority, component notices | 2026-12-28 | Asynchronous request subscription before calls, handle ownership, FD transfer, capability versions | `PortalAdapter`, Rust Secret Portal, native keyring and Landlock paths | Wired; no claim all portal backends implement all methods |
| [Symphonia](https://github.com/pdeljanov/Symphonia) | MPL-2.0 | 2026-12-05 | Safe Rust demux/decode traits and reusable audio sample buffers | Potential independent music engine only if a measured gap justifies it | Deferred; no redundant decoder dependency added |
| [rodio](https://github.com/RustAudio/rodio) | Apache-2.0 plus dependency notices | 2026-10-11 | Pull-based audio source composition and bounded playback queues | Future music-engine interface reference; do not add a second clock now | Deferred |
| [cpal](https://github.com/RustAudio/cpal) | Apache-2.0 | 2026-12-19 | Device/config negotiation and control/RT callback separation | Audio backend interface reference; current PipeWire/ALSA retained | Deferred |

## Decisions grounded in checked facts

1. [mpv #18343](https://github.com/mpv-player/mpv/issues/18343) is closed
   **not_planned** (last update 2026-09-17).
   [PR #16818](https://github.com/mpv-player/mpv/pull/16818) is now **closed,
   unmerged** (2026-11-22), not merely waiting open as the old ADR states. Do
   not wait for a caller-owned Vulkan render API or call stock embedded libmpv
   a native libplacebo engine. Preserve the real engine/surface seam and external
   `gpu-next`; a native engine needs independent implementation and validation.
2. `swaywm/wlroots` is an archived GitHub mirror. Jellyfin Media Player resolves
   to Jellyfin Desktop. Lollypop/Amberol live on GNOME GitLab. The OpenSubsonic
   API repository resolves to `opensubsonic/opensubsonic.github.io`. Repository
   redirects and missing SPDX detection are not project abandonment or MIT grants.
3. NVK support is a runtime profile question. A historical “H.264 only” statement
   must not permanently veto a later verified HEVC/AV1/VP9 profile. A 10-bit
   profile cannot justify selecting 12-bit Vulkan decode.
4. Buffer sharing, decode zero-copy, compositor direct scanout, WSI explicit sync,
   HDR transfer and physical color accuracy are **different facts**. Diagnostics
   separate available/selected/active with evidence/reason. The presence of a
   Wayland global does not authorize competing ownership on a Qt surface.
5. Event-driven mpv property observations are preferable to periodic full-state
   polling. Scheduling/lyrics must reuse media timestamps, not an always-running
   UI timer; stop rendering/meter work when hidden and respect reduced motion.
6. Keep cache data shared with consumers, enforce bounds/backpressure, cancel
   released reads and measure real baselines. Do not call a GPU interop path
   end-to-end zero-copy merely because it avoids an extra UI FBO.

## Next implementation gates

- Typed schema v1 settings/profile RPCs and declarative GPU shader manifests are
  wired; executable/provider add-ons, signing and isolation are not implemented.
  See [CONFIGURATION_EXTENSIONS.md](CONFIGURATION_EXTENSIONS.md).
- Experimental in-process `NativeVideoEngine` (FFmpeg CPU decode + `libplacebo`
  Rec.709 SDR tone-mapping + PipeWire PCM + mpv fallback) is now implemented and
  default-off; Luma-owned Wayland subsurface, physical HDR scanout, Dolby Vision
  P7 FEL/RPU, and native hardware zero-copy decode remain future milestones (see
  [NATIVE_PLACEBO_ENGINE.md](NATIVE_PLACEBO_ENGINE.md) and
  [LICENSING_AND_COMPLIANCE.md](LICENSING_AND_COMPLIANCE.md)).
- Plex (`hub/src/providers/plex.rs`), Navidrome/OpenSubsonic (`hub/src/providers/subsonic.rs`),
  and online/remote subtitle search & download (`hub/src/providers/subtitles.rs`) are wired in
  the hub; protocol-aware SMB/NFS/SFTP delegation, remote cast/session control, and independent
  lyric animation model remain reserved.
- Physical AMD/Intel/NVIDIA/ARM HIL: zero-copy, HDR/color, refresh, power, DAC/DSD
  accuracy and long playback. Headless cloud tests cannot establish those results.
