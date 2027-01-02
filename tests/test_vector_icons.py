#!/usr/bin/env python3
import importlib.util
import json
import pathlib
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("gen_vector_icons", ROOT / "player/tools/gen_vector_icons.py")
GEN = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GEN)


class VectorIconTests(unittest.TestCase):
    def test_all_in_tree_icons_compile(self):
        icons_dir = ROOT / "player/icons"
        metadata = json.loads((icons_dir / "icons.json").read_text())
        self.assertEqual(len(metadata["icons"]), 66)
        self.assertEqual(len(metadata["icons"]), len(set(metadata["icons"])))
        disk_svgs = {p.stem for p in icons_dir.glob("*.svg")}
        self.assertEqual(disk_svgs, set(metadata["icons"]))
        for name in metadata["icons"]:
            with self.subTest(icon=name):
                blocks = GEN.compile_svg_paths(icons_dir / f"{name}.svg", name in metadata["filledIcons"])
                self.assertTrue(blocks)
                for block in blocks:
                    self.assertIn("PathSvg { path:", block)
                    self.assertIn("strokeWidth: 1.85", block)

    def test_geometry_and_inherited_colors(self):
        blocks = GEN.compile_svg_paths(ROOT / "player/icons/heart.svg", True)
        self.assertIn('fillColor: root.filled ? root.color : "transparent"', blocks[0])
        self.assertIn("strokeColor: root.color", blocks[0])
        self.assertIn("ShapePath.RoundCap", blocks[0])
        self.assertIn("M12 20C4 15", blocks[0])
        with tempfile.TemporaryDirectory() as directory:
            svg = pathlib.Path(directory) / "test.svg"
            svg.write_text('<svg viewBox="0 0 24 24" fill="none"><rect x="2" y="3" width="4" height="6" rx="1"/><circle cx="12" cy="12" r="2"/></svg>')
            blocks = GEN.compile_svg_paths(svg, False)
            self.assertIn("M 3.0 3.0 H 5.0 A 1.0 1.0", blocks[0])
            self.assertIn("a 2.0 2.0 0 1 0 4.0 0", blocks[1])
            svg.write_text('<svg viewBox="0 0 24 24"><image href="arbitrary.png"/></svg>')
            with self.assertRaises(ValueError):
                GEN.compile_svg_paths(svg, False)


if __name__ == "__main__":
    unittest.main()
