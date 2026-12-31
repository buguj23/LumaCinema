#!/usr/bin/env python3
"""Fail-closed dead-asset check for Qt RHI shaders under player/shaders/."""

from __future__ import annotations

from pathlib import Path
import re
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
SHADERS_DIR = REPO_ROOT / "player/shaders"
PLAYER_CMAKE = REPO_ROOT / "player/CMakeLists.txt"

SHADER_EXTENSIONS = {".frag", ".vert", ".comp", ".geom", ".tesc", ".tese", ".glsl"}
CMAKE_SHADER_REF_RE = re.compile(
    r"(?<![/\w}])shaders/([A-Za-z0-9._-]+\.(?:frag|vert|comp|geom|tesc|tese|glsl))\b"
)


def list_disk_shaders(shaders_dir: Path) -> set[str]:
    return {
        p.name
        for p in shaders_dir.iterdir()
        if p.is_file() and p.suffix.lower() in SHADER_EXTENSIONS
    }


def extract_cmake_referenced_shaders(cmake_text: str) -> set[str]:
    return set(CMAKE_SHADER_REF_RE.findall(cmake_text))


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

    def test_ui_grain_frag_removed(self) -> None:
        self.assertFalse(
            (SHADERS_DIR / "ui_grain.frag").exists(),
            "Unused player/shaders/ui_grain.frag must remain removed",
        )

    def test_dead_asset_detector_catches_synthetic_unreferenced_shader(self) -> None:
        disk = {"luma_post.frag", "unused_orphan.frag"}
        referenced = {"luma_post.frag"}
        dead, missing = find_dead_and_missing_shaders(disk, referenced)
        self.assertEqual(dead, ["unused_orphan.frag"])
        self.assertEqual(missing, [])


if __name__ == "__main__":
    unittest.main()
