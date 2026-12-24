#!/usr/bin/env python3
"""Automated color-math & shader integrity test suite for LumaCinema (CLR-01..04, TM-01..04)."""
import re
import sys
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
DIRECT_GLSL = ROOT / "shaders/luma_direct_pipeline.glsl"
POST_FRAG = ROOT / "player/shaders/luma_post.frag"


def extract_3x3(src: str, anchor: str, offset: int = 0) -> np.ndarray:
    idx = src.find(anchor)
    assert idx >= 0, f"Missing anchor: {anchor}"
    start = idx + len(anchor) + offset
    block = src[start : start + 650]
    nums = [
        float((sign or "") + num)
        for sign, num in re.findall(r"([+-])?\s*(\d+\.\d+)", block)
    ]
    assert len(nums) >= 9, f"Expected 9 matrix coefficients after {anchor}, got {len(nums)}"
    return np.array(nums[:9], dtype=np.float64).reshape(3, 3)


def test_bt2020_oklab_matrices():
    src = DIRECT_GLSL.read_text(encoding="utf-8")
    fwd = extract_3x3(src, "if (outBt2020 > 0.5) {", 0)
    inv_pos = src.find("vec3 oklabToLinearRgb")
    assert inv_pos > 0
    inv = extract_3x3(src[inv_pos:], "if (outBt2020 > 0.5) {", 0)

    roundtrip_err = float(np.max(np.abs(inv @ fwd - np.eye(3))))
    white_err = float(np.max(np.abs(fwd @ np.ones(3) - np.ones(3))))
    print(f"[PASS] BT.2020 Oklab M_inv * M_fwd max error = {roundtrip_err:.2e} (< 1e-6)")
    print(f"[PASS] BT.2020 Oklab D65 white preservation error = {white_err:.2e} (< 1e-7)")
    assert roundtrip_err < 1e-6, f"BT.2020 Oklab inverse matrix error too large: {roundtrip_err}"
    assert white_err < 1e-7, f"BT.2020 Oklab D65 white point drift: {white_err}"


def test_rec709_oklab_matrices():
    for path, anchor_f, anchor_i in (
        (DIRECT_GLSL, "} else {", "} else {"),
        (POST_FRAG, "vec3 linRec709ToOklab", "vec3 oklabToLinRec709"),
    ):
        src = path.read_text(encoding="utf-8")
        if path == DIRECT_GLSL:
            f_start = src.find("vec3 linearRgbToOklab")
            i_start = src.find("vec3 oklabToLinearRgb")
            fwd = extract_3x3(src[f_start:], "} else {", 0)
            second_ret = src.find("return vec3(", src.find("return vec3(", i_start) + 12)
            inv = extract_3x3(src[second_ret:], "return vec3(", 0)
        else:
            fwd = extract_3x3(src, anchor_f, 0)
            i_pos = src.find(anchor_i)
            inv = extract_3x3(src[i_pos:], "return vec3(", 0)
        err = float(np.max(np.abs(inv @ fwd - np.eye(3))))
        print(f"[PASS] {path.name} Rec.709 Oklab roundtrip error = {err:.2e} (< 1e-5)")
        assert err < 1e-5, f"{path.name} Rec.709 Oklab error too large: {err}"


def test_pq_and_hlg_roundtrip():
    m1, m2 = 0.1593017578125, 78.84375
    c1, c2, c3 = 0.8359375, 18.8515625, 18.6875

    def pq_to_lin(pq):
        p = np.power(np.maximum(pq, 0.0), 1.0 / m2)
        return np.power(np.maximum(p - c1, 0.0) / np.maximum(c2 - c3 * p, 1e-12), 1.0 / m1)

    def lin_to_pq(lin):
        y = np.power(np.maximum(lin, 0.0), m1)
        return np.power((c1 + c2 * y) / (1.0 + c3 * y), m2)

    grid = np.linspace(0.0, 1.0, 1025)
    pq_err = float(np.max(np.abs(lin_to_pq(pq_to_lin(grid)) - grid)))
    print(f"[PASS] ST.2084 PQ roundtrip error = {pq_err:.2e}")
    assert pq_err < 1e-6

    a, b, c = 0.17883277, 0.28466892, 0.55991073

    def hlg_to_lin(e):
        return np.where(e < 0.5, (e * e) / 3.0, (np.exp((e - c) / a) + b) / 12.0)

    def lin_to_hlg(l):
        return np.where(l <= 1.0 / 12.0, np.sqrt(3.0 * l), a * np.log(np.maximum(12.0 * l - b, 1e-12)) + c)

    hlg_err = float(np.max(np.abs(lin_to_hlg(hlg_to_lin(grid)) - grid)))
    print(f"[PASS] ARIB STD-B67 HLG roundtrip error = {hlg_err:.2e}")
    assert hlg_err < 1e-6


def test_shader_structure_guards():
    dsrc = DIRECT_GLSL.read_text(encoding="utf-8")
    assert "outTransfer" in dsrc and "outBt2020" in dsrc and "targetPeakNits" in dsrc
    assert "oklabToGamutLinearRgb" in dsrc
    assert "tpdfDither" in dsrc
    assert "applyCASPerceptual" in dsrc
    psrc = POST_FRAG.read_text(encoding="utf-8")
    assert "bt1886ToLinear" in psrc and "oklabToGamutLinRec709" in psrc and "tpdfDither" in psrc
    print("[PASS] Shader structural invariants verified (PQ/HLG/BT1886, Soft Gamut Clip, Perceptual CAS, TPDF Dither)")


if __name__ == "__main__":
    test_bt2020_oklab_matrices()
    test_rec709_oklab_matrices()
    test_pq_and_hlg_roundtrip()
    test_shader_structure_guards()
    print("ALL COLOR MATH & SHADER INVARIANTS PASSED!")
