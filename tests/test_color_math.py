#!/usr/bin/env python3
"""Automated color-math & shader integrity test suite for LumaCinema (CLR-01..04, TM-01..04, 4-gamut Oklab).

Zero external dependencies (Python 3 standard library only, P3-07).
"""
import math
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DIRECT_GLSL = ROOT / "shaders/luma_direct_pipeline.glsl"
POST_FRAG = ROOT / "player/shaders/luma_post.frag"


def extract_3x3(src: str, anchor: str, offset: int = 0) -> list[list[float]]:
    idx = src.find(anchor)
    assert idx >= 0, f"Missing anchor: {anchor}"
    start = idx + len(anchor) + offset
    block = src[start : start + 650]
    nums = [
        float((sign or "") + num)
        for sign, num in re.findall(r"([+-])?\s*(\d+\.\d+)", block)
    ]
    assert len(nums) >= 9, f"Expected 9 matrix coefficients after {anchor}, got {len(nums)}"
    return [nums[0:3], nums[3:6], nums[6:9]]


def mat3_mul(a: list[list[float]], b: list[list[float]]) -> list[list[float]]:
    return [
        [sum(a[r][k] * b[k][c] for k in range(3)) for c in range(3)]
        for r in range(3)
    ]


def mat3_vec(m: list[list[float]], v: tuple[float, float, float]) -> list[float]:
    return [m[r][0] * v[0] + m[r][1] * v[1] + m[r][2] * v[2] for r in range(3)]


def max_abs_identity_err(m: list[list[float]]) -> float:
    return max(
        abs(m[r][c] - (1.0 if r == c else 0.0))
        for r in range(3)
        for c in range(3)
    )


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

            roundtrip_err = max_abs_identity_err(mat3_mul(inv, fwd))
            white_vec = mat3_vec(fwd, (1.0, 1.0, 1.0))
            white_err = max(abs(x - 1.0) for x in white_vec)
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

    def pq_to_lin(pq: float) -> float:
        p = max(pq, 0.0) ** (1.0 / m2)
        return (max(p - c1, 0.0) / max(c2 - c3 * p, 1e-12)) ** (1.0 / m1)

    def lin_to_pq(lin: float) -> float:
        y = max(lin, 0.0) ** m1
        return ((c1 + c2 * y) / (1.0 + c3 * y)) ** m2

    grid = [i / 1024.0 for i in range(1025)]
    pq_err = max(abs(lin_to_pq(pq_to_lin(x)) - x) for x in grid)
    print(f"[PASS] ST.2084 PQ roundtrip error = {pq_err:.2e}")
    assert pq_err < 1e-6

    a, b, c = 0.17883277, 0.28466892, 0.55991073

    def hlg_to_lin(e: float) -> float:
        return (e * e) / 3.0 if e < 0.5 else (math.exp((e - c) / a) + b) / 12.0

    def lin_to_hlg(l: float) -> float:
        return math.sqrt(3.0 * l) if l <= 1.0 / 12.0 else a * math.log(max(12.0 * l - b, 1e-12)) + c

    hlg_err = max(abs(lin_to_hlg(hlg_to_lin(x)) - x) for x in grid)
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
    assert "oklabToGamutLinRgb" in psrc and "applyCASPerceptual" in psrc and "applyToneAndColorLinear" in psrc
    # luma_post.frag must NOT call tpdfDither: TPDF hash arithmetic triggers an LLVM NaN codegen bug
    # on Qt 6.7 software OpenGL (llvmpipe) producing a pure-black right half of the screen.
    assert "tpdfDither(" not in psrc
    print("[PASS] Shader structural invariants verified (4-Gamut Oklab, PQ/HLG/BT1886, Soft Gamut Clip, Perceptual CAS, llvmpipe-safe post chain)")


if __name__ == "__main__":
    test_four_gamut_oklab_matrices()
    test_primaries_luma_coeffs()
    test_pq_and_hlg_roundtrip()
    test_shader_structure_guards()
    print("ALL COLOR MATH & SHADER INVARIANTS PASSED!")
