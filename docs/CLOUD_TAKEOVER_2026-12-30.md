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
