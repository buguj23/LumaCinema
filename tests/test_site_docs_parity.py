#!/usr/bin/env python3
"""Static parity gate for site/public/*.html, docs, and CI packaging outputs."""

from __future__ import annotations

import fnmatch
from html.parser import HTMLParser
import json
from pathlib import Path
import re
import shlex
import unittest
from urllib.parse import urlsplit


REPO_ROOT = Path(__file__).resolve().parent.parent
SITE_DIR = REPO_ROOT / "site/public"
WORKFLOWS_DIR = REPO_ROOT / ".github/workflows"
CI_BUILD = WORKFLOWS_DIR / "ci-build.yml"
CI_WAYLAND_HEADLESS = WORKFLOWS_DIR / "ci-wayland-headless.yml"
CI_RELEASE = WORKFLOWS_DIR / "ci-release.yml"
DOCKERFILE_FEDORA42 = REPO_ROOT / "packaging/ci/Dockerfile.fedora42"
CMAKE_LISTS = REPO_ROOT / "CMakeLists.txt"
CMAKE_PRESETS = REPO_ROOT / "CMakePresets.json"
HUB_CARGO_TOML = REPO_ROOT / "hub/Cargo.toml"
ARCH_PKGBUILD = REPO_ROOT / "packaging/arch/PKGBUILD"
ARCH_SRCINFO = REPO_ROOT / "packaging/arch/.SRCINFO"
FLAKE_NIX = REPO_ROOT / "flake.nix"
NIX_PACKAGE = REPO_ROOT / "packaging/nix/package.nix"
FLATPAK_MANIFEST_CANDIDATES = (
    REPO_ROOT / "packaging/flatpak/io.github.buguj23.LumaCinema.yml",
    REPO_ROOT / "packaging/flatpak/io.lumacinema.LumaCinema.yml",
)
METAINFO_XML_CANDIDATES = (
    REPO_ROOT / "packaging/io.github.buguj23.LumaCinema.metainfo.xml",
)
SITE_README = REPO_ROOT / "site/README.md"
BENTO_THEME_CSS = SITE_DIR / "assets/bento-theme.css"
TAILWIND_CONFIG_JS = SITE_DIR / "assets/tailwind-config.js"
THEME_QML = REPO_ROOT / "player/qml/theme/Theme.qml"
README_MD = REPO_ROOT / "README.md"
ARCH_MD = REPO_ROOT / "docs/ARCHITECTURE.md"
ARCH_BOTTOM_MD = REPO_ROOT / "docs/ARCHITECTURE_BOTTOM_LAYER.md"
NATIVE_ENGINE_MD = REPO_ROOT / "docs/NATIVE_PLACEBO_ENGINE.md"
REFERENCES_BOTTOM_MD = REPO_ROOT / "docs/REFERENCES_BOTTOM_LAYER.md"
CONFIG_EXTENSIONS_MD = REPO_ROOT / "docs/CONFIGURATION_EXTENSIONS.md"
LICENSING_MD = REPO_ROOT / "docs/LICENSING_AND_COMPLIANCE.md"
IVIDEO_ENGINE_HPP = REPO_ROOT / "player/src/video/IVideoEngine.hpp"
HIL_NATIVE_HDR_CHECKS = REPO_ROOT / "tests/hil_native_hdr_checks.py"
HUB_PROVIDERS_DIR = REPO_ROOT / "hub/src/providers"
HUB_PROVIDERS_MOD_RS = HUB_PROVIDERS_DIR / "mod.rs"

# Official CMake Presets schema version -> minimum CMake (major, minor) required.
CMAKE_PRESET_SCHEMA_MIN_CMAKE: dict[int, tuple[int, int]] = {
    1: (3, 19),
    2: (3, 20),
    3: (3, 21),
    4: (3, 23),
    5: (3, 24),
    6: (3, 25),
    7: (3, 27),
    8: (3, 28),
    9: (3, 30),
    10: (3, 31),
}

EXPECTED_LOCAL_PAGES = (
    "index.html",
    "downloads.html",
    "architecture.html",
    "compliance.html",
)

STALE_BRANCH_NAME = "refactor/bottom-layer-v2"

# Matches hardcoded short commit badges in site HTML (e.g. "main · 78cfe8d",
# "v2 / 78cfe8d", "CI VERIFIED (78cfe8d)", "main @ 78cfe8d"), while ignoring
# CSS hex colors (#abcdef) and pinned upstream 40-char hashes or ellipsis refs
# (e.g. CamillaDSP 0f5d56a9d5d393e81ab065292827629dcc500ba9 / 0f5d56a9...).
STALE_COMMIT_BADGE_PATTERNS = (
    re.compile(r"\b78cfe8d\b", re.IGNORECASE),
    re.compile(
        r"\b(?:main|v2)\s*(?:·|/|@)\s*([0-9a-f]{7,12})\b(?!\.\.\.)",
        re.IGNORECASE,
    ),
    re.compile(
        r"\bCI\s+VERIFIED\s*\(\s*([0-9a-f]{7,12})\s*\)",
        re.IGNORECASE,
    ),
)


def extract_project_version(cmake_text: str) -> str:
    match = re.search(
        r"^\s*project\(\s*LumaCinema\s+VERSION\s+([0-9]+(?:\.[0-9]+)+)",
        cmake_text,
        re.MULTILINE,
    )
    if not match:
        raise AssertionError("Could not find project(LumaCinema VERSION ...) in CMakeLists.txt")
    return match.group(1)


def parse_version_tuple(version: str) -> tuple[int, ...]:
    return tuple(int(part) for part in version.split("."))


def extract_cmake_minimum_version(cmake_text: str) -> str:
    match = re.search(
        r"^\s*cmake_minimum_required\(\s*VERSION\s+([0-9]+\.[0-9]+(?:\.[0-9]+)?)\b",
        cmake_text,
        re.MULTILINE,
    )
    if not match:
        raise AssertionError("Could not find cmake_minimum_required(VERSION ...) in CMakeLists.txt")
    return match.group(1)


def extract_rust_msrv(cargo_toml_text: str) -> str:
    match = re.search(
        r'^\s*rust-version\s*=\s*"([0-9]+\.[0-9]+(?:\.[0-9]+)?)"',
        cargo_toml_text,
        re.MULTILINE,
    )
    if not match:
        raise AssertionError("Could not find rust-version in hub/Cargo.toml")
    return match.group(1)


def resolve_flatpak_manifest() -> Path:
    for candidate in FLATPAK_MANIFEST_CANDIDATES:
        if candidate.is_file():
            return candidate
    raise AssertionError(
        "Could not locate Flatpak manifest in packaging/flatpak/ "
        f"(checked {', '.join(str(p.relative_to(REPO_ROOT)) for p in FLATPAK_MANIFEST_CANDIDATES)})"
    )


DROPPED_PACKAGING_PATHS = (
    "packaging/debian",
    "packaging/fedora",
    "packaging/appimage",
    "packaging/ci/qt-sdk-source.py",
    "LICENSES/THIRD_PARTY/ICU-73.2-LICENSE.txt",
    "tests/test_appimage_provenance.py",
    "tests/test_qt_sdk_source.py",
)

FORBIDDEN_DISTRIBUTION_PATTERNS = (
    re.compile(r"\.deb\b", re.IGNORECASE),
    re.compile(r"\.rpm\b", re.IGNORECASE),
    re.compile(r"\bappimage\b", re.IGNORECASE),
    re.compile(r"\baarch64\b", re.IGNORECASE),
    re.compile(r"\barm64\b", re.IGNORECASE),
    re.compile(r"\bdpkg-deb\b", re.IGNORECASE),
    re.compile(r"\brpmbuild\b", re.IGNORECASE),
    re.compile(r"\brpmlint\b", re.IGNORECASE),
    re.compile(r"\bappimagetool\b", re.IGNORECASE),
    re.compile(r"\bqt-sdk-source\b", re.IGNORECASE),
    re.compile(r"\bICU-73\.2\b", re.IGNORECASE),
)


PERSONAL_HOME_PATH_RE = re.compile(r"/home/[^/\s`'\"()]+/")


def find_personal_home_paths(text: str) -> list[tuple[int, str]]:
    """Return (1-based line_number, matched_path) for any personal /home/<user>/ path in text."""
    findings: list[tuple[int, str]] = []
    for lineno, line in enumerate(text.splitlines(), start=1):
        for match in PERSONAL_HOME_PATH_RE.finditer(line):
            findings.append((lineno, match.group(0)))
    return findings


def find_forbidden_distribution_references(text: str) -> list[str]:
    findings: list[str] = []
    for pattern in FORBIDDEN_DISTRIBUTION_PATTERNS:
        for match in pattern.finditer(text):
            findings.append(match.group(0))
    return findings


def resolve_metainfo_xml() -> Path:
    for candidate in METAINFO_XML_CANDIDATES:
        if candidate.is_file():
            return candidate
    raise AssertionError(
        "Could not locate AppStream metainfo XML in packaging/ "
        f"(checked {', '.join(str(p.relative_to(REPO_ROOT)) for p in METAINFO_XML_CANDIDATES)})"
    )


def extract_ci_release_outputs(
    ci_release_text: str,
    version: str,
) -> dict[str, str]:
    """Derive concrete x86_64 artifact filenames from .github/workflows/ci-release.yml."""
    # Flatpak bundle
    flatpak_match = re.search(r"^\s*bundle:\s*([^\s#]+\.flatpak)\s*$", ci_release_text, re.MULTILINE)
    if not flatpak_match:
        raise AssertionError("Could not locate Flatpak bundle filename in ci-release.yml")
    flatpak_bundle = flatpak_match.group(1)

    # Arch output pattern
    if "PKGEXT=.pkg.tar.zst" not in ci_release_text:
        raise AssertionError("Could not locate PKGEXT=.pkg.tar.zst in ci-release.yml")
    if "lumacinema-[0-9]*.pkg.tar.zst" not in ci_release_text:
        raise AssertionError("Could not locate Arch .pkg.tar.zst pattern in ci-release.yml")
    arch_pkg = f"lumacinema-{version}-1-x86_64.pkg.tar.zst"

    # NixOS flake output verification
    if "nix build .#packages.x86_64-linux.default" not in ci_release_text:
        raise AssertionError("Could not locate x86_64-linux NixOS flake build verification in ci-release.yml")

    return {
        "arch": arch_pkg,
        "flatpak": flatpak_bundle,
        "nixos": "packages.x86_64-linux.default",
    }


def find_stale_commit_badges(html_text: str) -> list[str]:
    findings: list[str] = []
    for pattern in STALE_COMMIT_BADGE_PATTERNS:
        for match in pattern.finditer(html_text):
            findings.append(match.group(0))
    return findings


def extract_readme_workflow_links(readme_text: str) -> tuple[list[str], list[str]]:
    """Return sorted unique workflow filenames referenced in README badge images and links."""
    badge_svgs = sorted(
        set(
            re.findall(
                r"https://github\.com/buguj23/LumaCinema/actions/workflows/([A-Za-z0-9_.-]+\.yml)/badge\.svg",
                readme_text,
            )
        )
    )
    badge_targets = sorted(
        set(
            re.findall(
                r"https://github\.com/buguj23/LumaCinema/actions/workflows/([A-Za-z0-9_.-]+\.yml)(?!/)",
                readme_text,
            )
        )
    )
    return badge_svgs, badge_targets


def extract_native_video_engine_names(header_text: str) -> dict[str, str]:
    """Derive PlaceboVulkanNative and PlaceboOpenGlNative string IDs from IVideoEngine.hpp."""
    names: dict[str, str] = {}
    for enum_key in ("PlaceboVulkanNative", "PlaceboOpenGlNative"):
        match = re.search(
            rf'case\s+VideoEngineKind::{enum_key}\s*:\s*return\s+QStringLiteral\("([^"]+)"\)\s*;',
            header_text,
        )
        if not match:
            raise AssertionError(
                f"Could not extract VideoEngineKind::{enum_key} string from IVideoEngine.hpp"
            )
        names[enum_key] = match.group(1)
    return names


def find_scene_graph_engine_drift(doc_text: str, expected_names: set[str]) -> list[str]:
    """Detect stale libplacebo_vulkan/libplacebo_opengl values on sceneGraphEngine doc lines."""
    stale_tokens = ("libplacebo_vulkan", "libplacebo_opengl")
    findings: list[str] = []
    for lineno, line in enumerate(doc_text.splitlines(), start=1):
        if "sceneGraphEngine" not in line:
            continue
        for token in stale_tokens:
            if token not in expected_names and re.search(rf"\b{re.escape(token)}\b", line):
                findings.append(f"L{lineno}: {token}")
    return findings


def extract_wired_provider_modules(providers_dir: Path, mod_rs_text: str) -> set[str]:
    """Derive wired provider module names from pub mod declarations in hub/src/providers/mod.rs."""
    declared = set(re.findall(r"^\s*pub\s+mod\s+([a-z0-9_]+)\s*;", mod_rs_text, re.MULTILINE))
    wired: set[str] = set()
    for mod_name in declared:
        if (providers_dir / f"{mod_name}.rs").is_file():
            wired.add(mod_name)
    return wired


def find_stale_provider_doc_claims(
    ref_doc_text: str,
    cfg_doc_text: str,
    wired_modules: set[str],
) -> list[str]:
    """Verify docs/REFERENCES_BOTTOM_LAYER.md and docs/CONFIGURATION_EXTENSIONS.md match wired providers."""
    findings: list[str] = []
    if "plex" in wired_modules:
        if "providers/plex.rs" not in ref_doc_text:
            findings.append("REFERENCES_BOTTOM_LAYER.md missing wired providers/plex.rs reference")
        if "no claim of current Plex support" in ref_doc_text or "Future Plex provider" in ref_doc_text:
            findings.append("REFERENCES_BOTTOM_LAYER.md still marks Plex as reserved/unimplemented")
        if "hub/src/providers/plex.rs" not in cfg_doc_text:
            findings.append("CONFIGURATION_EXTENSIONS.md missing wired hub/src/providers/plex.rs reference")

    if "subsonic" in wired_modules:
        if "providers/subsonic.rs" not in ref_doc_text:
            findings.append("REFERENCES_BOTTOM_LAYER.md missing wired providers/subsonic.rs reference")
        if "Reserved; not implemented by a fake provider" in ref_doc_text:
            findings.append("REFERENCES_BOTTOM_LAYER.md still marks Navidrome as reserved/unimplemented")
        if re.search(r"^\|\s*\[OpenSubsonic\].*\|\s*Reserved\s*\|$", ref_doc_text, re.MULTILINE):
            findings.append("REFERENCES_BOTTOM_LAYER.md still marks OpenSubsonic row as Reserved")
        if "hub/src/providers/subsonic.rs" not in cfg_doc_text:
            findings.append("CONFIGURATION_EXTENSIONS.md missing wired hub/src/providers/subsonic.rs reference")
        if re.search(r"Navidrome,.*require separate real implementations", cfg_doc_text, re.DOTALL):
            findings.append("CONFIGURATION_EXTENSIONS.md still lists Navidrome as unimplemented")

    if "subtitles" in wired_modules:
        if "providers/subtitles.rs" not in ref_doc_text:
            findings.append("REFERENCES_BOTTOM_LAYER.md missing wired providers/subtitles.rs reference")
        if "hub/src/providers/subtitles.rs" not in cfg_doc_text:
            findings.append("CONFIGURATION_EXTENSIONS.md missing wired hub/src/providers/subtitles.rs reference")
        if "remote progress/subtitle synchronization" in cfg_doc_text:
            findings.append("CONFIGURATION_EXTENSIONS.md still marks remote subtitle search/sync as unimplemented")

    return findings


class SiteHtmlInspector(HTMLParser):
    """Collects IDs, links, footer links, and paired code/copy-button blocks."""

    VOID_TAGS = {
        "area",
        "base",
        "br",
        "col",
        "embed",
        "hr",
        "img",
        "input",
        "link",
        "meta",
        "param",
        "source",
        "track",
        "wbr",
    }

    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.ids: set[str] = set()
        self.links: list[tuple[str, str, str]] = []  # (tag, attr, value)
        self.footer_hrefs: list[str] = []
        self.copy_pairs: list[tuple[str | None, str, str, str]] = []
        # (aria_label, attr_name, button_cmd, paired_code_text)
        self.copy_targets: list[str] = []
        self._stack: list[tuple[str, dict[str, str]]] = []
        self._in_footer = False
        self._in_code = False
        self._code_buf: list[str] = []
        self._current_pre_label: str | None = None
        # Maps container depth -> (aria_label, last_code_text)
        self._container_code: dict[int, tuple[str | None, str]] = {}

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        attr_map = {k: (v if v is not None else "") for k, v in attrs}
        if "id" in attr_map and attr_map["id"]:
            self.ids.add(attr_map["id"])

        if tag in ("a", "link") and "href" in attr_map:
            self.links.append((tag, "href", attr_map["href"]))
            if tag == "a" and self._in_footer:
                self.footer_hrefs.append(attr_map["href"])
        if tag in ("img", "script") and "src" in attr_map:
            self.links.append((tag, "src", attr_map["src"]))

        if tag == "footer":
            self._in_footer = True
        elif tag == "pre":
            self._current_pre_label = attr_map.get("aria-label")
        elif tag == "code":
            self._in_code = True
            self._code_buf = []
        elif tag == "button":
            for copy_attr in ("data-copy-text", "data-cmd"):
                if copy_attr in attr_map:
                    parent_depth = len(self._stack)
                    label, code_text = self._container_code.get(parent_depth, (None, ""))
                    self.copy_pairs.append((label, copy_attr, attr_map[copy_attr], code_text))
            if "data-copy-target" in attr_map and attr_map["data-copy-target"]:
                self.copy_targets.append(attr_map["data-copy-target"])

        if tag not in self.VOID_TAGS:
            self._stack.append((tag, attr_map))

    def handle_data(self, data: str) -> None:
        if self._in_code:
            self._code_buf.append(data)

    def handle_endtag(self, tag: str) -> None:
        if tag == "code" and self._in_code:
            code_text = "".join(self._code_buf).strip()
            self._in_code = False
            self._code_buf = []
            # Associate this code text with its enclosing container (skipping <pre> if wrapped).
            for depth in range(len(self._stack) - 1, -1, -1):
                anc_tag, _ = self._stack[depth]
                if anc_tag not in ("code", "pre"):
                    self._container_code[depth + 1] = (self._current_pre_label, code_text)
                    break
        elif tag == "pre":
            self._current_pre_label = None
        elif tag == "footer":
            self._in_footer = False

        # Pop stack back to matching tag and clear exited container states.
        for idx in range(len(self._stack) - 1, -1, -1):
            if self._stack[idx][0] == tag:
                for depth in list(self._container_code):
                    if depth > idx:
                        del self._container_code[depth]
                del self._stack[idx:]
                break


def parse_html(html_text: str) -> SiteHtmlInspector:
    parser = SiteHtmlInspector()
    parser.feed(html_text)
    parser.close()
    return parser


def extract_package_glob_from_command(cmd: str, suffixes: tuple[str, ...]) -> str:
    tokens = shlex.split(cmd)
    for token in tokens:
        cleaned = token.removeprefix("./")
        if any(cleaned.endswith(suffix) for suffix in suffixes):
            return cleaned
    raise AssertionError(f"Could not find package filename with suffixes {suffixes} in command: {cmd!r}")


def parse_css_hex_tokens(css_text: str) -> dict[str, str]:
    return {
        name: value.lower()
        for name, value in re.findall(r"--([a-z0-9-]+)\s*:\s*(#[0-9a-fA-F]{6})\s*;", css_text)
    }


def parse_tailwind_hex_tokens(js_text: str) -> dict[str, str]:
    return {
        name: value.lower()
        for name, value in re.findall(r'"([a-z0-9-]+)"\s*:\s*"(#[0-9a-fA-F]{6})"', js_text)
    }


def relative_luminance(hex_color: str) -> float:
    cleaned = hex_color.lstrip("#")
    r, g, b = (int(cleaned[idx : idx + 2], 16) / 255.0 for idx in (0, 2, 4))

    def linearize(channel: float) -> float:
        return channel / 12.92 if channel <= 0.04045 else ((channel + 0.055) / 1.055) ** 2.4

    return 0.2126 * linearize(r) + 0.7152 * linearize(g) + 0.0722 * linearize(b)


def wcag_contrast_ratio(hex_a: str, hex_b: str) -> float:
    lum_a = relative_luminance(hex_a)
    lum_b = relative_luminance(hex_b)
    lighter = max(lum_a, lum_b)
    darker = min(lum_a, lum_b)
    return (lighter + 0.05) / (darker + 0.05)


class TestSiteDocsParity(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.version = extract_project_version(CMAKE_LISTS.read_text(encoding="utf-8"))
        cls.ci_outputs = extract_ci_release_outputs(
            CI_RELEASE.read_text(encoding="utf-8"),
            cls.version,
        )
        cls.site_pages: dict[str, tuple[str, SiteHtmlInspector]] = {}
        for html_path in sorted(SITE_DIR.glob("*.html")):
            text = html_path.read_text(encoding="utf-8")
            cls.site_pages[html_path.name] = (text, parse_html(text))

    def test_three_workflow_x86_64_layout(self) -> None:
        workflow_files = sorted(p.name for p in WORKFLOWS_DIR.glob("*.yml"))
        self.assertEqual(
            workflow_files,
            ["ci-build.yml", "ci-release.yml", "ci-wayland-headless.yml"],
            f"Expected exactly 3 x86_64 workflow files, found {workflow_files}",
        )
        self.assertFalse(
            DOCKERFILE_FEDORA42.exists(),
            "Obsolete packaging/ci/Dockerfile.fedora42 must remain deleted",
        )

        build_text = CI_BUILD.read_text(encoding="utf-8")
        wayland_text = CI_WAYLAND_HEADLESS.read_text(encoding="utf-8")
        release_text = CI_RELEASE.read_text(encoding="utf-8")

        for wf_name, text in (
            ("ci-build.yml", build_text),
            ("ci-wayland-headless.yml", wayland_text),
            ("ci-release.yml", release_text),
        ):
            self.assertNotIn("ubuntu-24.04-arm", text, f"{wf_name} must not use ARM64 runners")
            self.assertNotIn("plasma-wayland-protocols", text, f"{wf_name} must not install plasma-wayland-protocols")
            self.assertNotIn("mutter", text, f"{wf_name} must not reference mutter")
            self.assertNotIn("xvfb-x11", text, f"{wf_name} must not reference xvfb-x11")

        self.assertIn("name: CI Build Gate", build_text)
        self.assertIn("name: CI Wayland Headless Gate", wayland_text)
        self.assertIn("tags: ['v*']", release_text)
        self.assertIn("workflow_dispatch:", release_text)
        self.assertNotIn("pull_request:", release_text)
        self.assertNotIn("schedule:", release_text)

        flatpak_manifest = resolve_flatpak_manifest()
        self.assertTrue(
            flatpak_manifest.read_text(encoding="utf-8").strip(),
            f"{flatpak_manifest.relative_to(REPO_ROOT)} must not be empty",
        )

        if FLAKE_NIX.is_file():
            flake_text = FLAKE_NIX.read_text(encoding="utf-8")
            self.assertTrue(flake_text.strip(), "flake.nix must not be empty")
            self.assertIn("x86_64-linux", flake_text, "flake.nix must target x86_64-linux")

    def test_expected_site_pages_exist(self) -> None:
        for page in EXPECTED_LOCAL_PAGES:
            self.assertIn(page, self.site_pages, f"Missing expected site page: site/public/{page}")

    def test_downloads_install_commands_match_ci_packaging_outputs(self) -> None:
        _, inspector = self.site_pages["downloads.html"]
        by_label = {label: (cmd_attr, code_text) for label, _, cmd_attr, code_text in inspector.copy_pairs if label}

        expectations = (
            ("Arch and CachyOS install command", "arch", (".pkg.tar.zst",)),
            ("Flatpak install command", "flatpak", (".flatpak",)),
        )

        for aria_label, output_key, suffixes in expectations:
            self.assertIn(aria_label, by_label, f"Missing install command block {aria_label!r} in downloads.html")
            button_cmd, code_text = by_label[aria_label]
            self.assertEqual(
                button_cmd,
                code_text,
                f"Copy button command does not match visible <code> text for {aria_label!r}",
            )
            pattern = extract_package_glob_from_command(code_text, suffixes)
            expected_artifact = self.ci_outputs[output_key]
            self.assertTrue(
                fnmatch.fnmatchcase(expected_artifact, pattern),
                f"{aria_label!r} pattern {pattern!r} does not match CI output {expected_artifact!r}",
            )

        # NixOS flake channel parity
        nix_label = "NixOS flake run command"
        self.assertIn(nix_label, by_label, f"Missing install command block {nix_label!r} in downloads.html")
        nix_btn_cmd, nix_code_text = by_label[nix_label]
        self.assertEqual(nix_btn_cmd, nix_code_text)
        self.assertIn(
            self.ci_outputs["nixos"],
            nix_code_text,
            f"{nix_label!r} must reference {self.ci_outputs['nixos']!r}",
        )

        # Explicitly reject dropped DEB/RPM/AppImage and un-arched Flatpak filenames.
        downloads_text, _ = self.site_pages["downloads.html"]
        self.assertNotIn(".deb", downloads_text)
        self.assertNotIn(".rpm", downloads_text)
        self.assertNotIn(".AppImage", downloads_text)
        self.assertNotIn("./LumaCinema.flatpak", downloads_text)

    def test_all_copy_buttons_match_visible_code_and_valid_targets(self) -> None:
        for page_name, (_, inspector) in self.site_pages.items():
            for label, attr_name, button_cmd, code_text in inspector.copy_pairs:
                self.assertTrue(
                    code_text,
                    f"{page_name}: copy button ({attr_name}={button_cmd!r}) has no paired <code> element",
                )
                self.assertEqual(
                    button_cmd,
                    code_text,
                    f"{page_name} ({label}): {attr_name}={button_cmd!r} != <code>{code_text!r}</code>",
                )
            for target_id in inspector.copy_targets:
                self.assertIn(
                    target_id,
                    inspector.ids,
                    f"{page_name}: data-copy-target={target_id!r} references missing element id",
                )

    def test_no_stale_branch_references_in_active_docs_and_site(self) -> None:
        checked_files = [
            README_MD,
            ARCH_MD,
            ARCH_BOTTOM_MD,
            NATIVE_ENGINE_MD,
            LICENSING_MD,
            *sorted(SITE_DIR.glob("*.html")),
        ]
        for path in checked_files:
            text = path.read_text(encoding="utf-8")
            self.assertNotIn(
                STALE_BRANCH_NAME,
                text,
                f"Stale branch reference {STALE_BRANCH_NAME!r} found in {path.relative_to(REPO_ROOT)}",
            )

    def test_no_hardcoded_stale_commit_badges_in_site_pages(self) -> None:
        for page_name, (text, _) in self.site_pages.items():
            findings = find_stale_commit_badges(text)
            self.assertEqual(
                findings,
                [],
                f"Hardcoded stale short commit badge(s) found in site/public/{page_name}: {findings}",
            )

    def test_pinned_upstream_hashes_remain_allowed(self) -> None:
        licensing_text = LICENSING_MD.read_text(encoding="utf-8")
        camilladsp_sha = "0f5d56a9d5d393e81ab065292827629dcc500ba9"
        self.assertIn(camilladsp_sha, licensing_text)
        self.assertEqual(find_stale_commit_badges(licensing_text), [])
        # Synthetic stale badges must still be caught.
        self.assertTrue(find_stale_commit_badges("<span>main · 78cfe8d</span>"))
        self.assertTrue(find_stale_commit_badges("<span>main · deadbee</span>"))
        self.assertTrue(find_stale_commit_badges("<span>x86_64 · CI VERIFIED (deadbee)</span>"))
        self.assertEqual(find_stale_commit_badges("<span>main · v0.7.0</span>"), [])
        self.assertEqual(find_stale_commit_badges("<code>0f5d56a9...</code>"), [])

    def test_local_site_links_and_fragments_resolve(self) -> None:
        for page_name, (_, inspector) in self.site_pages.items():
            for tag, attr, raw_url in inspector.links:
                if not raw_url or raw_url.startswith(("http://", "https://", "mailto:", "data:", "javascript:")):
                    continue
                parsed = urlsplit(raw_url)
                target_path = SITE_DIR / (parsed.path if parsed.path else page_name)
                self.assertTrue(
                    target_path.exists(),
                    f"site/public/{page_name}: <{tag} {attr}={raw_url!r}> targets missing file {target_path}",
                )
                if parsed.fragment:
                    target_page_name = target_path.name
                    self.assertIn(
                        target_page_name,
                        self.site_pages,
                        f"site/public/{page_name}: fragment link {raw_url!r} does not target an HTML page",
                    )
                    _, target_inspector = self.site_pages[target_page_name]
                    self.assertIn(
                        parsed.fragment,
                        target_inspector.ids,
                        f"site/public/{page_name}: <{tag} {attr}={raw_url!r}> targets missing id #{parsed.fragment}",
                    )

    def test_footer_links_point_to_local_site_pages(self) -> None:
        for page_name, (_, inspector) in self.site_pages.items():
            for expected_page in EXPECTED_LOCAL_PAGES:
                self.assertIn(
                    expected_page,
                    inspector.footer_hrefs,
                    f"site/public/{page_name}: footer missing local link to {expected_page!r}",
                )

    def test_compliance_badges_paths_and_x86_64_guardrails(self) -> None:
        # 1. Preserve NOT MIT-only disclaimer and x86_64 labels across site pages, README.md, and LICENSING_AND_COMPLIANCE.md
        for page_name in ("index.html", "downloads.html"):
            text, _ = self.site_pages[page_name]
            self.assertIn("x86_64", text, f"site/public/{page_name} missing x86_64 target label")
        for page_name, (text, _) in self.site_pages.items():
            self.assertIn("NOT MIT-only", text, f"site/public/{page_name} missing NOT MIT-only disclaimer")
            self.assertNotIn("29/29", text, f"site/public/{page_name} contains stale hardcoded 29/29 CI count")
            self.assertNotIn("aarch64", text.lower(), f"site/public/{page_name} must not advertise aarch64")

        readme_text = README_MD.read_text(encoding="utf-8")
        licensing_text = LICENSING_MD.read_text(encoding="utf-8")
        self.assertIn("NOT MIT-only", readme_text, "README.md missing NOT MIT-only disclaimer")
        self.assertIn("NOT MIT-only", licensing_text, "docs/LICENSING_AND_COMPLIANCE.md missing NOT MIT-only disclaimer")
        self.assertNotIn("aarch64", readme_text.lower(), "README.md must not advertise aarch64")
        self.assertNotIn("aarch64", licensing_text.lower(), "docs/LICENSING_AND_COMPLIANCE.md must not advertise aarch64")

        # 2. Reject leaked /home/ paths in README.md
        self.assertEqual(
            find_personal_home_paths(readme_text),
            [],
            f"README.md must not contain local /home/<user>/ paths: {find_personal_home_paths(readme_text)}",
        )
        self.assertNotIn("/home/", readme_text, "README.md must not contain local /home/ paths")

        # 3. Verify all 3 CI badge images and clickable targets in README.md match .github/workflows/*.yml
        actual_workflows = sorted(p.name for p in WORKFLOWS_DIR.glob("*.yml"))
        badge_workflows, target_workflows = extract_readme_workflow_links(readme_text)
        self.assertEqual(
            badge_workflows,
            actual_workflows,
            f"README.md CI badge image workflows {badge_workflows} != .github/workflows {actual_workflows}",
        )
        self.assertEqual(
            target_workflows,
            actual_workflows,
            f"README.md CI badge link targets {target_workflows} != .github/workflows {actual_workflows}",
        )
        # Synthetic negative regression check: missing workflow badges must be detected.
        synthetic_missing = (
            "[![Cross-Distro](https://github.com/buguj23/LumaCinema/actions/workflows/ci-cross-distro.yml/badge.svg)]"
            "(https://github.com/buguj23/LumaCinema/actions/workflows/ci-cross-distro.yml)"
        )
        syn_svgs, syn_targets = extract_readme_workflow_links(synthetic_missing)
        self.assertNotEqual(syn_svgs, actual_workflows)
        self.assertNotEqual(syn_targets, actual_workflows)

        # 4. Zero live backdrop-filter: blur regressions in site/public/
        for asset_path in sorted(SITE_DIR.rglob("*")):
            if asset_path.is_file() and asset_path.suffix.lower() in (".html", ".css"):
                content = asset_path.read_text(encoding="utf-8")
                self.assertNotRegex(
                    content,
                    r"backdrop-filter\s*:\s*[^;]*blur\(",
                    f"{asset_path.relative_to(REPO_ROOT)} must not use live backdrop-filter: blur()",
                )

    def test_readme_has_no_personal_home_paths(self) -> None:
        readme_text = README_MD.read_text(encoding="utf-8")
        leaks = find_personal_home_paths(readme_text)
        self.assertEqual(
            leaks,
            [],
            "Personal /home/<user>/ path(s) leaked in README.md: "
            + ", ".join(f"line {ln}: {path!r}" for ln, path in leaks),
        )

        # Synthetic negative check: injecting /home/user/ into README content must fail with line number.
        injected = readme_text.rstrip("\n") + "\nSample clip: /home/user/videos/test.mkv\n"
        injected_leaks = find_personal_home_paths(injected)
        self.assertEqual(len(injected_leaks), 1)
        self.assertEqual(injected_leaks[0][0], len(readme_text.splitlines()) + 1)
        self.assertEqual(injected_leaks[0][1], "/home/user/")

    def test_no_reintroduced_dropped_packaging_or_arm64_references(self) -> None:
        for rel_path in DROPPED_PACKAGING_PATHS:
            self.assertFalse(
                (REPO_ROOT / rel_path).exists(),
                f"Dropped packaging/provenance path must not be reintroduced: {rel_path}",
            )

        checked_files = [
            CI_BUILD,
            CI_RELEASE,
            ARCH_PKGBUILD,
            ARCH_SRCINFO,
            FLAKE_NIX,
            NIX_PACKAGE,
            *sorted(SITE_DIR.glob("*.html")),
        ]
        for path in checked_files:
            findings = find_forbidden_distribution_references(path.read_text(encoding="utf-8"))
            self.assertEqual(
                findings,
                [],
                f"Forbidden DEB/RPM/AppImage/ARM64 reference(s) found in {path.relative_to(REPO_ROOT)}: {findings}",
            )

        # Verify fail-closed x86_64 CMake build guard and Arch PKGBUILD x86_64 narrowing.
        cmake_text = CMAKE_LISTS.read_text(encoding="utf-8")
        self.assertIn("CMAKE_SYSTEM_PROCESSOR", cmake_text)
        self.assertIn("FATAL_ERROR", cmake_text)
        self.assertIn("x86_64", cmake_text)

        pkgbuild_text = ARCH_PKGBUILD.read_text(encoding="utf-8")
        self.assertIn("arch=('x86_64')", pkgbuild_text)
        self.assertIn("-DENABLE_NVOF_PLUGIN=ON", pkgbuild_text)

        # Synthetic negative regression checks must catch reintroduced dropped formats/arches.
        self.assertTrue(find_forbidden_distribution_references("sudo apt install ./lumacinema_0.7.0_amd64.deb"))
        self.assertTrue(find_forbidden_distribution_references("sudo dnf install ./lumacinema-0.7.0.x86_64.rpm"))
        self.assertTrue(find_forbidden_distribution_references("./LumaCinema-x86_64.AppImage"))
        self.assertTrue(find_forbidden_distribution_references("arch=('x86_64' 'aarch64')"))
        self.assertTrue(find_forbidden_distribution_references("runs-on: ubuntu-24.04-arm64"))
        self.assertEqual(
            find_forbidden_distribution_references("sudo pacman -U ./lumacinema-0.7.0-1-x86_64.pkg.tar.zst"),
            [],
        )

    def test_architecture_hil_caption_matches_snippet(self) -> None:
        arch_text, _ = self.site_pages["architecture.html"]
        self.assertIn("hil_hardware_evidence.json", arch_text)
        self.assertIn("scripts/luma-hil-check.sh --check-native-hdr", arch_text)
        self.assertIn("Archived Native HDR10-to-SDR HIL Evidence", arch_text)
        self.assertIn("not active flagship HDR-01 work", arch_text)
        self.assertNotIn(
            "Experimental Native HDR10 Probe Output",
            arch_text,
            "site/public/architecture.html must frame retained HIL evidence as archived frozen-engine baseline",
        )
        self.assertNotIn(
            ">luma-cinema --native-video-engine --self-test --dump-pipeline-json<",
            arch_text,
            "site/public/architecture.html must not pair --dump-pipeline-json caption with HIL JSON output",
        )

    def test_route_a_docs_and_site_parity(self) -> None:
        readme_text = README_MD.read_text(encoding="utf-8")
        arch_md_text = ARCH_MD.read_text(encoding="utf-8")
        arch_bottom_text = ARCH_BOTTOM_MD.read_text(encoding="utf-8")
        native_md_text = NATIVE_ENGINE_MD.read_text(encoding="utf-8")
        index_html, _ = self.site_pages["index.html"]
        arch_html, _ = self.site_pages["architecture.html"]

        # 1. Section 11 Route A ADR amendment in docs/ARCHITECTURE_BOTTOM_LAYER.md
        self.assertIn("## 11. Route A Architecture Amendment", arch_bottom_text)
        self.assertIn("2027-01-01", arch_bottom_text)
        self.assertIn(
            "mpv 0.42+ --vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --hwdec=vulkan",
            arch_bottom_text,
        )

        # 2. Prominent top-level freeze banner in docs/NATIVE_PLACEBO_ENGINE.md
        native_header = "\n".join(native_md_text.splitlines()[:15])
        self.assertIn("ROUTE A FREEZE NOTICE", native_header)
        self.assertIn("NativeVideoEngine", native_header)
        self.assertIn("no new feature investment", native_header.lower())
        self.assertNotIn(
            "HDR-01 remains an experimental, default-off second engine.",
            native_md_text,
            "docs/NATIVE_PLACEBO_ENGINE.md must not frame HDR-01 as an active experimental milestone",
        )

        # 3. Consistent Route A 3-tier playback matrix and freeze notice across docs & site
        mpv_route_a_flags = "--vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --hwdec=vulkan"
        for label, text in (
            ("README.md", readme_text),
            ("docs/ARCHITECTURE.md", arch_md_text),
            ("docs/ARCHITECTURE_BOTTOM_LAYER.md", arch_bottom_text),
            ("docs/NATIVE_PLACEBO_ENGINE.md", native_md_text),
            ("site/public/index.html", index_html),
            ("site/public/architecture.html", arch_html),
        ):
            self.assertIn("Route A", text, f"{label} missing Route A architectural framing")
            self.assertIn("Tier 0", text, f"{label} missing Route A Tier 0 entry")
            self.assertIn("Tier 1", text, f"{label} missing Route A Tier 1 entry")
            self.assertIn("Frozen", text, f"{label} missing Frozen NativeVideoEngine tier")
            self.assertIn(
                "WaylandSubsurfaceMpvHost",
                text,
                f"{label} missing planned Tier 0 WaylandSubsurfaceMpvHost reference",
            )
            self.assertIn("wl_subsurface", text, f"{label} missing wl_subsurface reference")
            self.assertIn(mpv_route_a_flags, text, f"{label} missing stock Vulkan mpv Route A flags")
            self.assertIn("NativeVideoEngine", text, f"{label} missing NativeVideoEngine freeze reference")
            self.assertIn("frozen", text.lower(), f"{label} missing explicit NativeVideoEngine freeze notice")

        # 4. Separate shipped main baseline from planned Route A target and reject pre-Route-A flagship framing
        for label, text in (
            ("README.md", readme_text),
            ("docs/ARCHITECTURE.md", arch_md_text),
            ("docs/ARCHITECTURE_BOTTOM_LAYER.md", arch_bottom_text),
            ("site/public/index.html", index_html),
            ("site/public/architecture.html", arch_html),
        ):
            self.assertIn(
                "not yet shipped in",
                text.lower(),
                f"{label} must clearly separate planned WaylandSubsurfaceMpvHost from shipped main baseline",
            )

        self.assertNotIn("Dual-Engine Precision Pipeline", index_html)
        self.assertNotIn("DUAL-BACKEND CONTRACT", arch_html)
        self.assertNotIn("Experimental native FFmpeg / `libplacebo` engine (HDR-01", readme_text)
        self.assertNotIn("for the refactor branch", arch_md_text)

    def test_release_version_single_source_of_truth(self) -> None:
        cargo_match = re.search(
            r'^\s*version\s*=\s*"([0-9]+(?:\.[0-9]+)+)"\s*$',
            HUB_CARGO_TOML.read_text(encoding="utf-8"),
            re.MULTILINE,
        )
        self.assertIsNotNone(cargo_match, "Could not parse version in hub/Cargo.toml")
        self.assertEqual(cargo_match.group(1), self.version, "hub/Cargo.toml version drifted from CMakeLists.txt")

        pkgbuild_match = re.search(
            r"^pkgver=([0-9]+(?:\.[0-9]+)+)\s*$",
            ARCH_PKGBUILD.read_text(encoding="utf-8"),
            re.MULTILINE,
        )
        self.assertIsNotNone(pkgbuild_match, "Could not parse pkgver in packaging/arch/PKGBUILD")
        self.assertEqual(pkgbuild_match.group(1), self.version, "PKGBUILD pkgver drifted from CMakeLists.txt")

        srcinfo_match = re.search(
            r"^\tpkgver = ([0-9]+(?:\.[0-9]+)+)\s*$",
            ARCH_SRCINFO.read_text(encoding="utf-8"),
            re.MULTILINE,
        )
        self.assertIsNotNone(srcinfo_match, "Could not parse pkgver in packaging/arch/.SRCINFO")
        self.assertEqual(srcinfo_match.group(1), self.version, ".SRCINFO pkgver drifted from CMakeLists.txt")

        nix_match = re.search(
            r'^\s*version\s*=\s*"([0-9]+(?:\.[0-9]+)+)"\s*;\s*$',
            NIX_PACKAGE.read_text(encoding="utf-8"),
            re.MULTILINE,
        )
        self.assertIsNotNone(nix_match, "Could not parse version in packaging/nix/package.nix")
        self.assertEqual(nix_match.group(1), self.version, "packaging/nix/package.nix version drifted from CMakeLists.txt")

        metainfo_xml = resolve_metainfo_xml()
        metainfo_match = re.search(
            r'<release\s+version="([0-9]+(?:\.[0-9]+)+)"',
            metainfo_xml.read_text(encoding="utf-8"),
        )
        self.assertIsNotNone(metainfo_match, "Could not parse latest <release version=...> in metainfo.xml")
        self.assertEqual(
            metainfo_match.group(1),
            self.version,
            "AppStream metainfo latest release version drifted from CMakeLists.txt",
        )

        expected_badge = f"v{self.version}"
        for page_name, (text, _) in self.site_pages.items():
            self.assertIn(
                expected_badge,
                text,
                f"site/public/{page_name} missing release version badge {expected_badge!r}",
            )

    def test_site_cdn_offline_policy_documented(self) -> None:
        self.assertTrue(SITE_README.is_file(), "Missing site/README.md documenting CDN vs. offline WCAG audit policy")
        policy_text = SITE_README.read_text(encoding="utf-8")
        self.assertIn("cdn.tailwindcss.com", policy_text)
        self.assertIn("fonts.googleapis.com", policy_text)
        self.assertIn("verify:wcag22", policy_text)
        self.assertIn("offline", policy_text.lower())

    def test_cmake_minimum_matches_presets_schema_and_docs(self) -> None:
        cmake_min = extract_cmake_minimum_version(CMAKE_LISTS.read_text(encoding="utf-8"))
        cmake_min_tuple = parse_version_tuple(cmake_min)

        presets = json.loads(CMAKE_PRESETS.read_text(encoding="utf-8"))
        schema_version = presets.get("version")
        self.assertIn(
            schema_version,
            CMAKE_PRESET_SCHEMA_MIN_CMAKE,
            f"Unsupported or unknown CMakePresets.json schema version: {schema_version!r}",
        )
        schema_min = CMAKE_PRESET_SCHEMA_MIN_CMAKE[schema_version]
        self.assertGreaterEqual(
            cmake_min_tuple[:2],
            schema_min,
            f"CMakeLists.txt minimum {cmake_min} is below CMakePresets.json schema v{schema_version} "
            f"minimum {schema_min[0]}.{schema_min[1]}",
        )

        preset_req = presets.get("cmakeMinimumRequired")
        self.assertIsInstance(preset_req, dict, "CMakePresets.json missing cmakeMinimumRequired")
        preset_min_tuple = (preset_req["major"], preset_req["minor"])
        self.assertEqual(
            preset_min_tuple,
            cmake_min_tuple[:2],
            f"CMakePresets.json cmakeMinimumRequired {preset_min_tuple} != CMakeLists.txt {cmake_min_tuple[:2]}",
        )
        self.assertGreaterEqual(
            preset_min_tuple,
            schema_min,
            f"CMakePresets.json cmakeMinimumRequired {preset_min_tuple} is below schema v{schema_version} "
            f"minimum {schema_min}",
        )

        readme_text = README_MD.read_text(encoding="utf-8")
        self.assertIn(
            f"CMake >= {cmake_min}",
            readme_text,
            f"README.md missing declared CMake minimum 'CMake >= {cmake_min}'",
        )

    def test_rust_msrv_matches_docs_packaging_and_site(self) -> None:
        rust_msrv = extract_rust_msrv(HUB_CARGO_TOML.read_text(encoding="utf-8"))

        readme_text = README_MD.read_text(encoding="utf-8")
        self.assertIn(
            f"Rust >= {rust_msrv}",
            readme_text,
            f"README.md missing declared Rust MSRV 'Rust >= {rust_msrv}'",
        )

        downloads_text, _ = self.site_pages["downloads.html"]
        self.assertIn(
            f"RUST &ge; {rust_msrv}",
            downloads_text,
            f"site/public/downloads.html missing declared Rust MSRV 'RUST &ge; {rust_msrv}'",
        )

    def test_native_engine_telemetry_names_match_header(self) -> None:
        engine_names = extract_native_video_engine_names(IVIDEO_ENGINE_HPP.read_text(encoding="utf-8"))
        vulkan_name = engine_names["PlaceboVulkanNative"]
        opengl_name = engine_names["PlaceboOpenGlNative"]
        expected_set = {vulkan_name, opengl_name}

        native_doc_text = NATIVE_ENGINE_MD.read_text(encoding="utf-8")
        self.assertEqual(
            find_scene_graph_engine_drift(native_doc_text, expected_set),
            [],
            "docs/NATIVE_PLACEBO_ENGINE.md contains stale sceneGraphEngine values",
        )
        self.assertIn(
            f"`{vulkan_name}` / `{opengl_name}`",
            native_doc_text,
            f"docs/NATIVE_PLACEBO_ENGINE.md must document sceneGraphEngine as `{vulkan_name}` / `{opengl_name}`",
        )
        self.assertIn(
            f"`sceneGraphEngine == {vulkan_name}`",
            native_doc_text,
            f"docs/NATIVE_PLACEBO_ENGINE.md must document `sceneGraphEngine == {vulkan_name}`",
        )

        # Cross-check HIL checks and architecture site page against IVideoEngine.hpp.
        hil_text = HIL_NATIVE_HDR_CHECKS.read_text(encoding="utf-8")
        self.assertIn(f'render_settings.get("sceneGraphEngine") == "{vulkan_name}"', hil_text)
        arch_html, _ = self.site_pages["architecture.html"]
        self.assertIn(f'"sceneGraphEngine": "{vulkan_name}"', arch_html)

        # Synthetic negative regression checks must catch reverted legacy names while allowing backend field.
        self.assertTrue(
            find_scene_graph_engine_drift(
                "- `video.nativeEngine.renderSettings.sceneGraphEngine`: (`libplacebo_vulkan` / `libplacebo_opengl`).",
                expected_set,
            )
        )
        self.assertTrue(
            find_scene_graph_engine_drift(
                "stream tags, `sceneGraphEngine == libplacebo_vulkan`, output contract",
                expected_set,
            )
        )
        self.assertEqual(
            find_scene_graph_engine_drift(
                "`engine: libplacebo_native`, `backend: libplacebo_vulkan`",
                expected_set,
            ),
            [],
        )

    def test_hub_provider_docs_match_wired_modules(self) -> None:
        wired_modules = extract_wired_provider_modules(
            HUB_PROVIDERS_DIR,
            HUB_PROVIDERS_MOD_RS.read_text(encoding="utf-8"),
        )
        self.assertTrue(
            {"plex", "subsonic", "subtitles"}.issubset(wired_modules),
            f"Expected plex, subsonic, subtitles in hub/src/providers/, found {sorted(wired_modules)}",
        )

        ref_doc_text = REFERENCES_BOTTOM_MD.read_text(encoding="utf-8")
        cfg_doc_text = CONFIG_EXTENSIONS_MD.read_text(encoding="utf-8")
        self.assertEqual(
            find_stale_provider_doc_claims(ref_doc_text, cfg_doc_text, wired_modules),
            [],
            "Provider docs drifted from wired hub/src/providers/ modules",
        )

        # Synthetic negative regression checks must catch reverting wired providers to reserved.
        stale_ref = (
            "| [Plex mpv shim](x) | MIT | 2025 | d | Future Plex provider | Reserved; no claim of current Plex support |\n"
            "| [Navidrome](x) | GPL | 2026 | d | Future client | Reserved; not implemented by a fake provider |\n"
            "| [OpenSubsonic](x) | Apache-2.0 | 2026 | d | Provider interface | Reserved |\n"
        )
        stale_cfg = (
            "Native Placebo/subsurface, Navidrome, remote progress/subtitle synchronization, "
            "lyric rendering and full configuration migrations require separate real implementations."
        )
        stale_findings = find_stale_provider_doc_claims(stale_ref, stale_cfg, wired_modules)
        self.assertGreaterEqual(
            len(stale_findings),
            6,
            f"Synthetic stale provider docs must be flagged, got: {stale_findings}",
        )

    def test_site_theme_tokens_match_theme_qml_and_wcag_aa_contrast(self) -> None:
        css_tokens = parse_css_hex_tokens(BENTO_THEME_CSS.read_text(encoding="utf-8"))
        tw_tokens = parse_tailwind_hex_tokens(TAILWIND_CONFIG_JS.read_text(encoding="utf-8"))
        theme_qml_text = THEME_QML.read_text(encoding="utf-8")

        expected_surfaces = {
            "theater-backdrop": "#050608",
            "surface-container-lowest": "#040507",
            "canvas-background": "#090a0c",
            "sunken-chrome": "#0c0d10",
            "input-background": "#0d0f12",
            "raised-card": "#121418",
            "surface-container-low": "#0d0e11",
            "surface-container": "#111315",
            "surface-container-high": "#17181b",
            "surface-container-highest": "#1e1f22",
            "surface-bright": "#252729",
        }
        expected_foregrounds = {
            "ink-primary": "#f3f2ef",
            "ink-secondary": "#bcbec6",
            "ink-tertiary": "#9aa0ae",
            "ink-muted": "#8c92a1",
            "primary": "#e7c088",
            "primary-container": "#c5a16b",
            "gold-accent": "#c5a16b",
            "status-emerald": "#34d399",
            "audio-emerald": "#10b981",
            "spec-blue": "#60a5fa",
            "hdr-gold": "#e8ad38",
            "dolby-violet": "#c084fc",
            "error-red": "#f87171",
        }

        for token_name, expected_hex in {**expected_surfaces, **expected_foregrounds}.items():
            self.assertEqual(
                css_tokens.get(token_name),
                expected_hex,
                f"site/public/assets/bento-theme.css --{token_name} drifted from Theme.qml ({expected_hex})",
            )
            self.assertEqual(
                tw_tokens.get(token_name),
                expected_hex,
                f"site/public/assets/tailwind-config.js {token_name!r} drifted from Theme.qml ({expected_hex})",
            )

        # Confirm Theme.qml still defines the authoritative dark-mode ink and semantic badge hexes
        for qml_prop, expected_hex in (
            ("ink1", "#f3f2ef"),
            ("ink2", "#bcbec6"),
            ("ink3", "#9aa0ae"),
            ("ink4", "#8c92a1"),
            ("badge4k", "#60a5fa"),
            ("badgeHdr", "#e8ad38"),
            ("badgeDv", "#c084fc"),
            ("badgeAtmos", "#34d399"),
            ("badgeWarn", "#f87171"),
        ):
            self.assertRegex(
                theme_qml_text,
                rf"property color {qml_prop}:\s*darkMode\s*\?\s*\"{re.escape(expected_hex)}\"",
                f"Theme.qml darkMode {qml_prop} no longer matches {expected_hex}",
            )

        # Assert WCAG 2.2 AA (>= 4.5:1) contrast for every foreground/accent token across all matte surfaces
        for fg_name, fg_hex in expected_foregrounds.items():
            for bg_name, bg_hex in expected_surfaces.items():
                ratio = wcag_contrast_ratio(fg_hex, bg_hex)
                self.assertGreaterEqual(
                    ratio,
                    4.5,
                    f"Token contrast {fg_name} ({fg_hex}) on {bg_name} ({bg_hex}) is {ratio:.2f}:1 (< 4.5:1)",
                )

    def test_site_bento_radii_borders_dividers_mobile_nav_and_arch_docs(self) -> None:
        legacy_class_pattern = re.compile(
            r'(?:class="[^"]*\b)(border-white/10|rounded-md|rounded-lg|rounded-xl)(?=\s|")'
        )
        for page_name, (text, _) in self.site_pages.items():
            legacy_hits = legacy_class_pattern.findall(text)
            self.assertEqual(
                legacy_hits,
                [],
                f"site/public/{page_name} contains legacy border/radius class(es): {legacy_hits}",
            )
            mobile_panel_match = re.search(
                r'<div\s+id="mobile-nav-panel"[^>]*class="([^"]+)"',
                text,
            )
            self.assertIsNotNone(
                mobile_panel_match,
                f"site/public/{page_name} missing #mobile-nav-panel",
            )
            panel_classes = mobile_panel_match.group(1).split()
            self.assertIn(
                "max-h-[calc(100vh-5.5rem)]",
                panel_classes,
                f"site/public/{page_name} #mobile-nav-panel missing max-h-[calc(100vh-5.5rem)]",
            )
            self.assertIn(
                "overflow-y-auto",
                panel_classes,
                f"site/public/{page_name} #mobile-nav-panel missing overflow-y-auto",
            )

        compliance_text, _ = self.site_pages["compliance.html"]
        self.assertIn(
            'class="divide-y divide-outline-variant" id="inventory-body"',
            compliance_text,
            "site/public/compliance.html #inventory-body must use divide-y divide-outline-variant",
        )
        self.assertNotIn(
            "divide-y hairline-divider",
            compliance_text,
            "site/public/compliance.html must not use divide-y hairline-divider (falls back to #e5e7eb)",
        )

        arch_md_text = ARCH_MD.read_text(encoding="utf-8")
        self.assertNotIn("GlassIsland", arch_md_text, "docs/ARCHITECTURE.md must not reference legacy GlassIsland")
        self.assertNotIn(
            "Theme.theaterGlassTint",
            arch_md_text,
            "docs/ARCHITECTURE.md must not reference legacy Theme.theaterGlassTint",
        )
        self.assertNotIn(
            "translucent darkroom",
            arch_md_text.lower(),
            "docs/ARCHITECTURE.md must not describe translucent darkroom surfaces",
        )
        self.assertIn("site/public/assets/library.png", arch_md_text)
        self.assertIn("site/public/assets/player_hdr.png", arch_md_text)


if __name__ == "__main__":
    unittest.main()
