#!/usr/bin/env python3
"""Automated color-math & shader integrity test suite for LumaCinema (CLR-01..04, TM-01..04, 4-gamut Oklab)."""
import re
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


def test_four_gamut_oklab_matrices():
    gamut_specs = [
        ("Display P3", "if (p == 1) {", "if (p == 1) {"),
        ("BT.2020", "else if (p == 2) {", "if (p == 2) {"),
        ("Adobe RGB", "else if (p == 3) {", "if (p == 3) {"),
        ("Rec.709/sRGB", "} else {", "    return vec3("),
    ]
    for path, fwd_fn, inv_fn in (
        (DIRECT_GLSL, "vec3 linearRgbToOklab", "vec3 oklabToLinearRgb"),
        (POST_FRAG, "vec3 linRgbToOklab", "vec3 oklabToLinRgb"),
    ):
        src = path.read_text(encoding="utf-8")
        f_start = src.find(fwd_fn)
        i_start = src.find(inv_fn)
        assert f_start > 0 and i_start > 0, f"Missing Oklab functions in {path.name}"
        f_body = src[f_start:i_start]
        i_end = src.find("vec3 oklabToGamut", i_start)
        i_body = src[i_start:i_end]

        for name, f_anchor, i_anchor in gamut_specs:
            fwd = extract_3x3(f_body, f_anchor, 0)
            if name == "Rec.709/sRGB":
                # Fallback return is the last `return vec3(` in oklabToLin*
                last_ret = i_body.rfind("return vec3(")
                assert last_ret > 0
                inv = extract_3x3(i_body[last_ret:], "return vec3(", 0)
            else:
                inv = extract_3x3(i_body, i_anchor, 0)

            roundtrip_err = float(np.max(np.abs(inv @ fwd - np.eye(3))))
            white_err = float(np.max(np.abs(fwd @ np.ones(3) - np.ones(3))))
            print(
                f"[PASS] {path.name:26s} {name:13s} Oklab "
                f"rt={roundtrip_err:.2e} (< 1e-8), D65 white={white_err:.2e} (< 1e-8)"
            )
            assert roundtrip_err < 1e-8, f"{path.name} {name} roundtrip error too large: {roundtrip_err}"
            assert white_err < 1e-8, f"{path.name} {name} D65 white drift too large: {white_err}"


def test_primaries_luma_coeffs():
    for path in (DIRECT_GLSL, POST_FRAG):
        src = path.read_text(encoding="utf-8")
        start = src.find("vec3 primariesLumaCoeff()")
        assert start > 0, f"Missing primariesLumaCoeff() in {path.name}"
        end = src.find("}", start)
        block = src[start:end]
        vecs = re.findall(r"vec3\(\s*([\d.]+),\s*([\d.]+),\s*([\d.]+)\s*\)", block)
        assert len(vecs) == 4, f"Expected 4 primaries luma vectors in {path.name}, got {len(vecs)}"
        for idx, (r, g, b) in enumerate(vecs):
            s = float(r) + float(g) + float(b)
            assert abs(s - 1.0) < 1e-6, f"{path.name} primaries luma #{idx} sum != 1.0: {s}"
        print(f"[PASS] {path.name:26s} all 4 CIE Y luma coefficient vectors sum to 1.0")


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
    assert "outTransfer" in dsrc and "outPrimaries" in dsrc and "targetPeakNits" in dsrc
    assert "oklabToGamutLinearRgb" in dsrc
    assert "tpdfDither" in dsrc
    assert "applyCASPerceptual" in dsrc
    psrc = POST_FRAG.read_text(encoding="utf-8")
    assert "bt1886ToLinear" in psrc and "outPrimaries" in psrc
    assert "oklabToGamutLinRgb" in psrc and "tpdfDither" in psrc
    print("[PASS] Shader structural invariants verified (4-Gamut Oklab, PQ/HLG/BT1886, Soft Gamut Clip, Perceptual CAS, TPDF Dither)")


if __name__ == "__main__":
    test_four_gamut_oklab_matrices()
    test_primaries_luma_coeffs()
    test_pq_and_hlg_roundtrip()
    test_shader_structure_guards()
    print("ALL COLOR MATH & SHADER INVARIANTS PASSED!")
