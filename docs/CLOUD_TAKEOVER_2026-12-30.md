# Cloud takeover verification

Only `refactor/bottom-layer-v2` is modified. One agent, local build concurrency <= 2.
Historical audit measurements are not measurements of this cloud host.

## Baseline

- Actual initial HEAD: afc14c2, clean working tree (not the handoff's cfcdef8).
- Fast 52571050371, Headless 52571050297, Cross-Distro 52571050386: success.
- Packaging 52571051069: failures independently confirmed in job logs.
- openSUSE RPM uses /usr/src/packages as default _topdir, while CI staged sources
  in ~/rpmbuild. Pass an explicit _topdir, preserving dependency checks.
- KDE SDK lacks svgtoqml in searched locations. Keep Qt's compiler when present;
  otherwise compile the actual restricted in-tree SVG geometry to QtQuick.Shapes
  with PathSvg, rejecting unsupported elements, transforms and colors. No raster
  fallback or dummy icons. Tests cover all 68 icons and primitive geometry.
- AppImage deliberately excludes host Wayland/graphics/audio ABI. Minimal smoke
  containers lacked libwayland-cursor; install the documented host libraries.
- Debian companion notice installation now guards missing files, reports them,
  and installs supplied CamillaDSP licenses and source provenance.

## Companion upstream fact check

Artifact 18165672291 from run 52571051069 was downloaded and executed with the
Ubuntu PipeWire runtime. Its help reports PipeWire capture and playback, ALSA,
and websocket. Tag v4.1.0 resolves to 0f5d56a9d5d393e81ab065292827629dcc500ba9;
upstream Cargo.toml and the binary identify as 4.1.0-alpha.1. Do not describe
the tag as a separately verified final 4.1.0 binary. The artifact includes both
upstream license files and SOURCE.txt. Startup does not prove routed DSP audio.

Local checks: Python vector compiler tests (2 tests, all 68 SVGs), actual full
VectorIcon.qml generation, bash syntax, git diff --check passed. Full Qt and
cross-distro package builds stay on GitHub Actions.

## Managed audio block

CamillaDSP now receives audio through an owned PipeWire loopback module exporting
Audio/Sink and Audio/Source. Capture and playback links are explicitly created and
confirmed PAUSED/ACTIVE before the player switches devices or removes in-graph
DSP. Names are per-instance. Original/default targets exclude private DSP sinks.
Device/link loss, child exit and websocket failure revert to the original output
(auto if the target disappeared). Repeated failures do not spawn restart storms.
Stop/bypass destroys owned links, virtual devices and reaps child processes.

Capability checks use actual --help backend/features with a binary identity cache;
discovery alone never reports active. Canonical audio telemetry adds version and
error fields. Both embedded and Direct HDR paths now update audio-device, including
auto restoration. Native package builds run the real companion integration test.

Local native C++ compile: Qt Core/Network 6.4.2 headers (only this independent
audio test driver, not the full Qt >= 6.7 player), -Wall -Wextra -Werror, PipeWire
1.0.5. Official Ubuntu packages were extracted inside ignored build/testdeps;
archive signatures and package SHA256 sums were checked. No system installation.

Real v4.1.0-tag companion test: automatic and explicit target, input peak 10000,
preamp -12 dB, measured output peak 2512. Bypass, disable, child SIGKILL, virtual
source disappearance and output target disappearance pass graph/process cleanup.
Twelve disable/re-enable cycles in one driver process: RSS 24624 -> 25148 KiB,
FDs 35 -> 35. These are short-test audio-driver measurements, NOT full-player
memory, hardware-DAC accuracy, hour-long stability or measured A/V latency.
Evidence: tests/artifacts/camilladsp-route/results.json (not tracked); reproducible
via tests/test_camilladsp_route.py and luma_camilladsp_integration.

Run 52573707473 on 845cde9: all five native packages and AppImage pass build,
installation and version smoke tests; artifacts are available. Flatpak builds but
its version smoke lacked a display. The next change supplies offscreen explicitly
and removes the previously ignored self-test failure; it does not skip the job.

ASan+UBSan+LSan audio-driver build passes all six integration scenarios with
ASAN_OPTIONS=detect_leaks=1:quarantine_size_mb=2:thread_local_quarantine_size_kb=64.
Twelve cycles: RSS 40880 -> 46704 KiB, FDs 35 -> 35. The default ASan quarantine
retained enough freed memory to exceed the same 16 MiB short-cycle budget; this
was not claimed as a production leak or ignored. Keeping sanitizer quarantine
bounded preserves the memory assertion and all instrumentation. Testing also
uncovered pw-dump emitting multiple snapshot/update JSON documents; the harness
now merges updates/removals by object ID with dedicated regression tests.

## CI verification corrections after 3c6bde7

- Headless matrix and Cross-Distro pass. Packaging Flatpak and AppImage pass;
  Ubuntu native DEB also passes the real signal/cleanup/cycle tests.
- Debian and openSUSE real audio tests reveal pw-cat no longer infers raw stdin
  as PCM. Use real WAV input/output with validated channels, rate and bit depth.
  This preserves the -12 dB peak assertion rather than skipping the tests.
- Arch splits pw-cat into pipewire-audio; Fedora lacked dbus-run-session.
  Add explicit validation dependencies and conditional RPM BuildRequires.
- Qt 6.7 E2E captures standard A/B once after a fixed sleep while other modes
  already poll. Wait for the actual loaded/paused media and two converged standard
  images, retaining the original <0.015 tolerance and adding a nonblack check.
  Failure screenshots are now uploaded for both Qt versions.
- Restore the four Cross-Distro tests skipped in cfcdef8. Synthetic media uses
  real lossless FFV1 (available in patent-restricted FFmpeg builds). Root tests
  drop only DAC override/read-search capabilities with setpriv so unreadable
  directories remain genuinely unreadable. No test is removed or relaxed.
- Local checks: FFV1 fixture codec/duration (60s), denied unreadable-directory
  traversal with dropped DAC capabilities, Python syntax/YAML/diff checks,
  all six real WAV audio scenarios under bounded ASan/UBSan/LSan pass.
