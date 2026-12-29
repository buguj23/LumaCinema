#!/usr/bin/env python3
"""Build-time VectorIcon generator using Qt svgtoqml (Qt 6.7+).

Converts every source SVG in player/icons/ into native QtQuick.Shapes curve-renderer
ShapePath data and emits a single AOT-friendly VectorIcon.qml. Stroke/fill colors are
rewritten to bindings on the VectorIcon root so theme/hover changes are pure uniform
updates with zero SVG parsing, zero rasterization and zero texture uploads.
"""
import argparse
import json
import math
import os
import pathlib
import re
import subprocess
import sys
import xml.etree.ElementTree as ET


def compile_svg_paths(svg: pathlib.Path, filled_sensitive: bool):
    root = ET.parse(svg).getroot()
    if root.attrib.get("viewBox") != "0 0 24 24":
        raise ValueError(f"Unsupported viewBox in {svg}")
    blocks = []
    for element in root:
        tag = element.tag.rsplit("}", 1)[-1]
        attrs = dict(root.attrib)
        attrs.update(element.attrib)
        if "transform" in attrs or "style" in attrs:
            raise ValueError(f"Unsupported SVG transform/style in {svg}")

        def number(key, default=None):
            value = float(attrs.get(key, default))
            if not math.isfinite(value):
                raise ValueError(f"Non-finite geometry in {svg}")
            return value

        if tag == "path":
            path = attrs["d"]
        elif tag == "circle":
            center_x, center_y, radius = number("cx"), number("cy"), number("r")
            if radius <= 0:
                raise ValueError(f"Invalid circle in {svg}")
            path = (f"M {center_x - radius} {center_y} "
                    f"a {radius} {radius} 0 1 0 {2 * radius} 0 "
                    f"a {radius} {radius} 0 1 0 {-2 * radius} 0 Z")
        elif tag == "rect":
            left, top = number("x", 0), number("y", 0)
            width, height = number("width"), number("height")
            if width <= 0 or height <= 0:
                raise ValueError(f"Invalid rectangle in {svg}")
            radius_x = min(max(number("rx", attrs.get("ry", 0)), 0), width / 2)
            radius_y = min(max(number("ry", attrs.get("rx", 0)), 0), height / 2)
            right, bottom = left + width, top + height
            if radius_x and radius_y:
                arc = f"A {radius_x} {radius_y} 0 0 1"
                path = (f"M {left + radius_x} {top} H {right - radius_x} "
                        f"{arc} {right} {top + radius_y} V {bottom - radius_y} "
                        f"{arc} {right - radius_x} {bottom} H {left + radius_x} "
                        f"{arc} {left} {bottom - radius_y} V {top + radius_y} "
                        f"{arc} {left + radius_x} {top} Z")
            else:
                path = f"M {left} {top} H {right} V {bottom} H {left} Z"
        elif tag == "polygon":
            points = [float(value) for value in re.split(r"[ ,]+", attrs["points"].strip())]
            if len(points) < 6 or len(points) % 2 or not all(map(math.isfinite, points)):
                raise ValueError(f"Invalid polygon in {svg}")
            pairs = [f"{points[index]} {points[index + 1]}" for index in range(0, len(points), 2)]
            path = "M " + " L ".join(pairs) + " Z"
        else:
            raise ValueError(f"Unsupported SVG element {tag} in {svg}")

        def color(value):
            if value == "none":
                return '"transparent"'
            if value.lower() == "#ffffff":
                return "root.color"
            raise ValueError(f"Unsupported SVG color {value} in {svg}")

        fill = 'root.filled ? root.color : "transparent"' if filled_sensitive else color(attrs.get("fill", "none"))
        cap = {"round": "RoundCap", "butt": "FlatCap", "square": "SquareCap"}[attrs.get("stroke-linecap", "butt")]
        join = {"round": "RoundJoin", "miter": "MiterJoin", "bevel": "BevelJoin"}[attrs.get("stroke-linejoin", "miter")]
        blocks.append(f"""                strokeColor: {color(attrs.get("stroke", "none"))}
                strokeWidth: {number("stroke-width", 1)}
                fillColor: {fill}
                capStyle: ShapePath.{cap}
                joinStyle: ShapePath.{join}
                PathSvg {{ path: {json.dumps(path)} }}""")
    if not blocks:
        raise ValueError(f"Empty SVG in {svg}")
    return blocks


def extract_shape_paths(qml_text: str):
    """Return the list of ShapePath { ... } blocks from an svgtoqml generated file."""
    paths = []
    pos = 0
    while True:
        idx = qml_text.find("ShapePath {", pos)
        if idx < 0:
            break
        start = idx + len("ShapePath {")
        depth = 1
        i = start
        while i < len(qml_text) and depth > 0:
            if qml_text[i] == '{':
                depth += 1
            elif qml_text[i] == '}':
                depth -= 1
            i += 1
        block = qml_text[start:i - 1]
        paths.append(block)
        pos = i
    return paths


def rewrite_block(block: str, filled_sensitive: bool) -> str:
    lines = []
    for raw in block.splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith("id:"):
            continue
        if line.startswith("strokeColor:"):
            if '"#ffffffff"' in line:
                line = re.sub(r'strokeColor:\s*"#ffffffff"', "strokeColor: root.color", line)
        elif line.startswith("fillColor:"):
            if filled_sensitive:
                line = re.sub(r'fillColor:\s*".*?"', 'fillColor: root.filled ? root.color : "transparent"', line)
            elif '"#ffffffff"' in line:
                line = re.sub(r'fillColor:\s*"#ffffffff"', "fillColor: root.color", line)
            elif '"#ff000000"' in line:
                line = re.sub(r'fillColor:\s*"#ff000000"', 'fillColor: "transparent"', line)
        lines.append("                " + line)
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--svgtoqml", default="")
    ap.add_argument("--icons-dir", required=True)
    ap.add_argument("--output", required=True)
    ap.add_argument("--tmp-dir", required=True)
    args = ap.parse_args()

    icons_dir = pathlib.Path(args.icons_dir)
    meta = json.loads((icons_dir / "icons.json").read_text(encoding="utf-8"))
    names = meta["icons"]
    filled_icons = set(meta.get("filledIcons", []))
    tmp_dir = pathlib.Path(args.tmp_dir)
    tmp_dir.mkdir(parents=True, exist_ok=True)

    components = []
    for name in names:
        svg = icons_dir / f"{name}.svg"
        out = tmp_dir / f"{name}.qml"
        if not args.svgtoqml:
            blocks = compile_svg_paths(svg, name in filled_icons)
            body = "\n".join("            ShapePath {\n" + block + "\n            }" for block in blocks)
            comp_id = "art_" + re.sub(r"[^A-Za-z0-9_]", "_", name)
            components.append((name, comp_id, body))
            continue
        if not out.exists() or out.stat().st_mtime < svg.stat().st_mtime:
            # svgtoqml on Qt 6.7 constructs a QGuiApplication (requires a QPA platform plugin
            # even when not opening a window) and only accepts long --curve-renderer /
            # --optimize-paths flags (-c / -p short aliases were added in a later Qt 6 release).
            env = dict(os.environ)
            env.setdefault("QT_QPA_PLATFORM", "offscreen")
            proc = subprocess.run(
                [
                    args.svgtoqml,
                    "--curve-renderer",
                    "--optimize-paths",
                    str(svg),
                    str(out),
                ],
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            if proc.returncode != 0:
                stderr = proc.stderr.decode("utf-8", errors="replace").strip()
                raise RuntimeError(
                    f"svgtoqml failed for {svg.name} (exit {proc.returncode}): {stderr}"
                )
        generated = out.read_text(encoding="utf-8")
        blocks = extract_shape_paths(generated)
        if not blocks:
            raise RuntimeError(f"svgtoqml produced no ShapePath for {name}")
        body = "\n".join(
            "            ShapePath {\n" + rewrite_block(b, name in filled_icons) + "\n            }"
            for b in blocks
        )
        comp_id = "art_" + re.sub(r"[^A-Za-z0-9_]", "_", name)
        components.append((name, comp_id, body))

    total = len(components)
    icon_switch = "\n".join(
        f'            case "{name}": return {cid}' for name, cid, _ in components
    )
    comp_blocks = []
    for name, cid, body in components:
        comp_blocks.append(
            f"""    Component {{
        id: {cid}
        // svgtoqml precompiled vector: {name}
        Shape {{
            preferredRendererType: Shape.CurveRenderer
            width: 24
            height: 24
            transform: Scale {{
                xScale: root.size / 24.0
                yScale: root.size / 24.0
                origin.x: 0
                origin.y: 0
            }}
{body}
        }}
    }}"""
        )

    qml = f"""// AUTO-GENERATED by player/tools/gen_vector_icons.py from player/icons/*.svg via Qt svgtoqml.
// Do not edit in-tree; rebuild luma-cinema to regenerate.
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import LumaCinema

Item {{
    id: root
    property string name: ""
    property color color: Theme.ink1
    property real size: 16
    property bool filled: false

    readonly property int vectorCount: {total}
    readonly property bool artReady: glyphLoader.item !== null

    width: size
    height: size
    implicitWidth: size
    implicitHeight: size

    function componentFor(n) {{
        switch (n) {{
{icon_switch}
        default: return art_fallback
        }}
    }}

    Loader {{
        id: glyphLoader
        anchors.fill: parent
        active: root.name.length > 0
        sourceComponent: root.name.length > 0 ? root.componentFor(root.name) : null
    }}

    Component {{
        id: art_fallback
        Shape {{
            preferredRendererType: Shape.CurveRenderer
            width: 24
            height: 24
            transform: Scale {{
                xScale: root.size / 24.0
                yScale: root.size / 24.0
                origin.x: 0
                origin.y: 0
            }}
            ShapePath {{
                strokeColor: root.color
                strokeWidth: 1.85
                capStyle: ShapePath.RoundCap
                joinStyle: ShapePath.RoundJoin
                fillColor: "transparent"
                PathSvg {{ path: "M 12 7 A 5 5 0 1 1 11.99 7 Z" }}
            }}
        }}
    }}

{chr(10).join(comp_blocks)}
}}
"""
    out_path = pathlib.Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    # Avoid touching output if unchanged (keeps incremental builds fast)
    if not out_path.exists() or out_path.read_text(encoding="utf-8") != qml:
        out_path.write_text(qml, encoding="utf-8")


if __name__ == "__main__":
    main()
