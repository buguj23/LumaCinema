#!/usr/bin/env python3
"""Fail-closed dead-asset check for Qt RHI shaders under player/shaders/."""

from __future__ import annotations

from pathlib import Path
import re
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
SHADERS_DIR = REPO_ROOT / "player/shaders"
PLAYER_CMAKE = REPO_ROOT / "player/CMakeLists.txt"
PLAYER_RUNTIME_DIRS = (
    REPO_ROOT / "player/src",
    REPO_ROOT / "player/qml",
)

SHADER_EXTENSIONS = {".frag", ".vert", ".comp", ".geom", ".tesc", ".tese", ".glsl"}
RUNTIME_SOURCE_EXTENSIONS = {
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".h",
    ".hh",
    ".hpp",
    ".hxx",
    ".qml",
    ".js",
    ".mjs",
}
CMAKE_SHADER_REF_RE = re.compile(
    r"(?<![/\w}])shaders/([A-Za-z0-9._-]+\.(?:frag|vert|comp|geom|tesc|tese|glsl))\b"
)
QSB_SHADER_REF_RE = re.compile(
    r"\b([A-Za-z0-9._-]+\.(?:frag|vert|comp|geom|tesc|tese|glsl))\.qsb\b"
)
COMMENT_OR_STRING_RE = re.compile(
    r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*[\s\S]*?\*/'
)
REMOVED_UNUSED_SHADERS = (
    "ui_grain.frag",
    "poster_sheen.frag",
    "icon_tint.frag",
    "mpv_present.vert",
    "mpv_present.frag",
)


def list_disk_shaders(shaders_dir: Path) -> set[str]:
    return {
        p.name
        for p in shaders_dir.iterdir()
        if p.is_file() and p.suffix.lower() in SHADER_EXTENSIONS
    }


def extract_cmake_referenced_shaders(cmake_text: str) -> set[str]:
    return set(CMAKE_SHADER_REF_RE.findall(cmake_text))


def strip_comments(source_text: str) -> str:
    """Strip C/C++/QML // and /* ... */ comments while preserving string literals."""

    def _replace(match: re.Match[str]) -> str:
        token = match.group(0)
        if token.startswith("//") or token.startswith("/*"):
            return " "
        return token

    return COMMENT_OR_STRING_RE.sub(_replace, source_text)


def extract_runtime_qsb_shaders(source_text: str) -> set[str]:
    return set(QSB_SHADER_REF_RE.findall(strip_comments(source_text)))


def collect_runtime_qsb_shaders(runtime_dirs: tuple[Path, ...]) -> set[str]:
    referenced: set[str] = set()
    for root_dir in runtime_dirs:
        if not root_dir.is_dir():
            continue
        for path in root_dir.rglob("*"):
            if path.is_file() and path.suffix.lower() in RUNTIME_SOURCE_EXTENSIONS:
                referenced.update(
                    extract_runtime_qsb_shaders(path.read_text(encoding="utf-8"))
                )
    return referenced


def find_dead_and_missing_shaders(
    disk_shaders: set[str],
    referenced_shaders: set[str],
) -> tuple[list[str], list[str]]:
    dead = sorted(disk_shaders - referenced_shaders)
    missing = sorted(referenced_shaders - disk_shaders)
    return dead, missing


class TestShaderAssets(unittest.TestCase):
    def test_all_player_shaders_referenced_in_cmake(self) -> None:
        self.assertTrue(SHADERS_DIR.is_dir(), f"Missing shaders directory: {SHADERS_DIR}")
        self.assertTrue(PLAYER_CMAKE.is_file(), f"Missing CMake file: {PLAYER_CMAKE}")

        disk_shaders = list_disk_shaders(SHADERS_DIR)
        self.assertTrue(disk_shaders, "Expected at least one shader under player/shaders/")

        cmake_text = PLAYER_CMAKE.read_text(encoding="utf-8")
        referenced = extract_cmake_referenced_shaders(cmake_text)
        dead, missing = find_dead_and_missing_shaders(disk_shaders, referenced)

        self.assertEqual(
            dead,
            [],
            f"Unreferenced (dead) shader asset(s) under player/shaders/: {dead}",
        )
        self.assertEqual(
            missing,
            [],
            f"Shader asset(s) referenced in player/CMakeLists.txt but missing on disk: {missing}",
        )

    def test_all_built_qsb_shaders_referenced_at_runtime(self) -> None:
        disk_shaders = list_disk_shaders(SHADERS_DIR)
        runtime_shaders = collect_runtime_qsb_shaders(PLAYER_RUNTIME_DIRS)
        unreferenced, missing = find_dead_and_missing_shaders(disk_shaders, runtime_shaders)

        self.assertEqual(
            unreferenced,
            [],
            f"Built .qsb shader(s) under player/shaders/ have no non-comment runtime reference in player/src or player/qml: {unreferenced}",
        )
        self.assertEqual(
            missing,
            [],
            f"Runtime .qsb shader reference(s) missing source under player/shaders/: {missing}",
        )

    def test_ui_grain_frag_removed(self) -> None:
        self.assertFalse(
            (SHADERS_DIR / "ui_grain.frag").exists(),
            "Unused player/shaders/ui_grain.frag must remain removed",
        )

    def test_removed_unused_shaders_stay_absent(self) -> None:
        for name in REMOVED_UNUSED_SHADERS:
            with self.subTest(shader=name):
                self.assertFalse(
                    (SHADERS_DIR / name).exists(),
                    f"Unused player/shaders/{name} must remain removed",
                )

    def test_dead_asset_detector_catches_synthetic_unreferenced_shader(self) -> None:
        disk = {"luma_post.frag", "unused_orphan.frag"}
        referenced = {"luma_post.frag"}
        dead, missing = find_dead_and_missing_shaders(disk, referenced)
        self.assertEqual(dead, ["unused_orphan.frag"])
        self.assertEqual(missing, [])

    def test_runtime_reference_check_ignores_comments(self) -> None:
        sample = """
        // Specular foil sweep (poster_sheen.frag.qsb)
        /* Legacy pass: icon_tint.frag.qsb and mpv_present.vert.qsb */
        setShaderFileName(FragmentStage, QStringLiteral(":/luma/luma_post.frag.qsb"));
        fragmentShader: "qrc:/luma/ticket_material.frag.qsb" // inline mpv_present.frag.qsb
        """
        referenced = extract_runtime_qsb_shaders(sample)
        self.assertEqual(referenced, {"luma_post.frag", "ticket_material.frag"})


if __name__ == "__main__":
    unittest.main()
