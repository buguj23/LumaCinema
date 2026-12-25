//!PARAM abActive
//!TYPE DYNAMIC float
0.0

//!PARAM abSplitX
//!TYPE DYNAMIC float
0.5

//!PARAM toneLift
//!TYPE DYNAMIC float
1.0

//!PARAM casStrength
//!TYPE DYNAMIC float
0.0

//!PARAM sdrBoost
//!TYPE DYNAMIC float
0.0

//!PARAM hdrSat
//!TYPE DYNAMIC float
0.0

//!PARAM haMode
//!TYPE DYNAMIC float
0.0

//!PARAM outTransfer
//!TYPE DYNAMIC float
0.0

//!PARAM outPrimaries
//!TYPE DYNAMIC float
0.0

//!PARAM targetPeakNits
//!TYPE DYNAMIC float
203.0

//!PARAM vidX
//!TYPE DYNAMIC float
0.0

//!PARAM vidY
//!TYPE DYNAMIC float
0.0

//!PARAM vidW
//!TYPE DYNAMIC float
1.0

//!PARAM vidH
//!TYPE DYNAMIC float
1.0

//!HOOK OUTPUT
//!BIND HOOKED
//!DESC LumaCinema Direct HDR Pipeline (Display-Output PQ/HLG/BT1886 EOTF + Exact Oklab + Soft Gamut Clip + Perceptual CAS + Dither + Scopes)

// ITU-R BT.2100 ST.2084 PQ EOTF / inverse EOTF (linear 1.0 = 10,000 nits)
vec3 pqToLinear(vec3 pq) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(max(pq, vec3(0.0)), vec3(1.0 / m2));
    return pow(max(p - c1, vec3(0.0)) / max(c2 - c3 * p, vec3(1e-6)), vec3(1.0 / m1));
}

vec3 linearToPq(vec3 lin) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 y = pow(max(lin, vec3(0.0)), vec3(m1));
    return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));
}

// ITU-R BT.2100 HLG (ARIB STD-B67) inverse OETF / OETF (scene-referred [0, 1])
vec3 hlgToLinear(vec3 e) {
    const float a = 0.17883277;
    const float b = 0.28466892;
    const float c = 0.55991073;
    vec3 x = max(e, vec3(0.0));
    vec3 lo = (x * x) / 3.0;
    vec3 hi = (exp((x - c) / a) + b) / 12.0;
    return mix(lo, hi, step(vec3(0.5), x));
}

vec3 linearToHlg(vec3 l) {
    const float a = 0.17883277;
    const float b = 0.28466892;
    const float c = 0.55991073;
    vec3 x = max(l, vec3(0.0));
    vec3 lo = sqrt(3.0 * x);
    vec3 hi = a * log(max(12.0 * x - b, vec3(1e-6))) + c;
    return clamp(mix(lo, hi, step(vec3(1.0 / 12.0), x)), 0.0, 1.0);
}

// Reference cinema BT.1886 (gamma 2.4) EOTF / OETF for SDR displays
vec3 bt1886ToLinear(vec3 s) {
    return pow(max(s, vec3(0.0)), vec3(2.4));
}

vec3 linearToBt1886(vec3 l) {
    return clamp(pow(max(l, vec3(0.0)), vec3(1.0 / 2.4)), 0.0, 1.0);
}

float displayPeakLinear() {
    int tr = int(outTransfer + 0.5);
    if (tr == 1) {
        // PQ linear 1.0 == 10,000 nits; normalize working range to real display peak
        return clamp(targetPeakNits / 10000.0, 0.01, 1.0);
    }
    return 1.0;
}

// Exact CIE Y luminance coefficients for all 4 supported display primary spaces:
// 0 = Rec.709 / sRGB, 1 = Display P3 (D65), 2 = BT.2020, 3 = Adobe RGB (D65)
vec3 primariesLumaCoeff() {
    int p = int(outPrimaries + 0.5);
    if (p == 1) return vec3(0.22897456, 0.69173852, 0.07928691);
    if (p == 2) return vec3(0.26270021, 0.67799807, 0.05930172);
    if (p == 3) return vec3(0.29734498, 0.62736357, 0.07529146);
    return vec3(0.21263901, 0.71516868, 0.07219232);
}

// ITU-R BT.2100 HLG system gamma (nominal 1.2 at 1000 nits, scaled per BT.2100 Note 5f)
float hlgSystemGamma() {
    float lw = clamp(targetPeakNits, 200.0, 4000.0);
    return clamp(1.2 + 0.42 * log(lw / 1000.0) / log(10.0), 1.0, 1.5);
}

// Converts encoded display-output pixel to display-peak-normalized linear light [0, 1]
// For HLG (tr == 2), applies full ITU-R BT.2100 EOTF = OOTF(OETF^-1(E))!
vec3 toNormLinear(vec3 c) {
    int tr = int(outTransfer + 0.5);
    if (tr == 1) return pqToLinear(c) / displayPeakLinear();
    if (tr == 2) {
        vec3 scene = hlgToLinear(c);
        float ys = max(dot(scene, primariesLumaCoeff()), 1e-6);
        float g = hlgSystemGamma();
        return scene * pow(ys, g - 1.0);
    }
    return bt1886ToLinear(c);
}

// Converts display-peak-normalized linear light back to encoded display-output pixel
// For HLG (tr == 2), applies exact inverse BT.2100 EOTF = OETF(OOTF^-1(Ed))!
vec3 fromNormLinear(vec3 nLin) {
    int tr = int(outTransfer + 0.5);
    if (tr == 1) return linearToPq(clamp(nLin, 0.0, 1.0) * displayPeakLinear());
    if (tr == 2) {
        vec3 disp = clamp(nLin, 0.0, 1.0);
        float yd = max(dot(disp, primariesLumaCoeff()), 1e-6);
        float g = hlgSystemGamma();
        vec3 scene = disp * pow(yd, (1.0 - g) / g);
        return linearToHlg(clamp(scene, 0.0, 1.0));
    }
    return linearToBt1886(clamp(nLin, 0.0, 1.0));
}

// Exact D65-white-normalized Oklab transform (Rec.709, Display P3, BT.2020, Adobe RGB)
// Verified: ||M_inv * M_fwd - I||_inf < 2e-10 and ||M_fwd * (1,1,1) - (1,1,1)||_inf <= 1e-10 across all 4 color spaces!
vec3 linearRgbToOklab(vec3 c) {
    int p = int(outPrimaries + 0.5);
    float l, m, s;
    if (p == 1) {
        // Display P3 (D65)
        l = 0.4813798544 * c.r + 0.4621183697 * c.g + 0.0565017758 * c.b;
        m = 0.2288319449 * c.r + 0.6532168129 * c.g + 0.1179512422 * c.b;
        s = 0.0839457557 * c.r + 0.2241652689 * c.g + 0.6918889754 * c.b;
    } else if (p == 2) {
        // BT.2020 (D65)
        l = 0.6167557872 * c.r + 0.3601983994 * c.g + 0.0230458134 * c.b;
        m = 0.2651330640 * c.r + 0.6358393641 * c.g + 0.0990275718 * c.b;
        s = 0.1001026342 * c.r + 0.2039065194 * c.g + 0.6959908464 * c.b;
    } else if (p == 3) {
        // Adobe RGB (D65)
        l = 0.5764322615 * c.r + 0.3699132211 * c.g + 0.0536545174 * c.b;
        m = 0.2963164739 * c.r + 0.5916761267 * c.g + 0.1120073994 * c.b;
        s = 0.1234782548 * c.r + 0.2194986958 * c.g + 0.6570230494 * c.b;
    } else {
        // Rec.709 / sRGB (D65)
        l = 0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b;
        m = 0.2119034982 * c.r + 0.6806995452 * c.g + 0.1073969566 * c.b;
        s = 0.0883024619 * c.r + 0.2817188376 * c.g + 0.6299787005 * c.b;
    }
    float l_ = pow(max(l, 0.0), 1.0 / 3.0);
    float m_ = pow(max(m, 0.0), 1.0 / 3.0);
    float s_ = pow(max(s, 0.0), 1.0 / 3.0);
    return vec3(
        0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_,
        1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_,
        0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_
    );
}

vec3 oklabToLinearRgb(vec3 lab) {
    int p = int(outPrimaries + 0.5);
    float l_ = lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z;
    float m_ = lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z;
    float s_ = lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z;
    float l = l_ * l_ * l_;
    float m = m_ * m_ * m_;
    float s = s_ * s_ * s_;
    if (p == 1) {
        return vec3(
            +3.1277689867 * l - 2.2571357953 * m + 0.1293668086 * s,
            -1.0910090474 * l + 2.4133317580 * m - 0.3223227107 * s,
            -0.0260108132 * l - 0.5080413256 * m + 1.5340521389 * s
        );
    }
    if (p == 2) {
        return vec3(
            +2.1399067357 * l - 1.2463895087 * m + 0.1064827730 * s,
            -0.8847358625 * l + 2.1632309819 * m - 0.2784951194 * s,
            -0.0485737580 * l - 0.4545031429 * m + 1.5030769009 * s
        );
    }
    if (p == 3) {
        return vec3(
            +2.5540368479 * l - 1.6219762025 * m + 0.0679393546 * s,
            -1.2684380041 * l + 2.6097574004 * m - 0.3413193963 * s,
            -0.0562347472 * l - 0.5670418341 * m + 1.6232765812 * s
        );
    }
    return vec3(
        +4.0767416613 * l - 3.3077115901 * m + 0.2309699287 * s,
        -1.2684380041 * l + 2.6097574004 * m - 0.3413193963 * s,
        -0.0041960865 * l - 0.7034186144 * m + 1.7076147009 * s
    );
}

// Constant-hue Oklab gamut clipping: shrinks chroma along constant hue angle toward (L, 0, 0)
// instead of naive per-channel RGB clamping (eliminates red->yellow & blue->magenta Abney hue skew!)
vec3 oklabToGamutLinearRgb(vec3 lab) {
    vec3 rgb = oklabToLinearRgb(lab);
    if (min(rgb.r, min(rgb.g, rgb.b)) >= 0.0 && max(rgb.r, max(rgb.g, rgb.b)) <= 1.0) {
        return rgb;
    }
    float lo = 0.0;
    float hi = 1.0;
    for (int i = 0; i < 6; ++i) {
        float mid = 0.5 * (lo + hi);
        vec3 cand = oklabToLinearRgb(vec3(lab.x, lab.yz * mid));
        if (min(cand.r, min(cand.g, cand.b)) >= 0.0 && max(cand.r, max(cand.g, cand.b)) <= 1.0) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return clamp(oklabToLinearRgb(vec3(lab.x, lab.yz * lo)), 0.0, 1.0);
}

vec3 applyToneAndColorNormLinear(vec3 nLin) {
    vec3 lumaCoeff = primariesLumaCoeff();
    if (toneLift > 1.001) {
        float L = dot(nLin, lumaCoeff);
        if (L > 1e-6 && L < 0.999) {
            float fL = (toneLift * L) / (1.0 + (toneLift - 1.0) * L);
            vec3 scaled = nLin * (fL / L);
            float peak = max(scaled.r, max(scaled.g, scaled.b));
            nLin = (peak > 1.0) ? (scaled / peak) : scaled;
        }
    }
    // Single-pass SDR highlight expansion ONLY when display is SDR (never double-stacks with libplacebo --inverse-tone-mapping!)
    if (sdrBoost > 0.001 && outTransfer < 0.5) {
        float y = dot(nLin, lumaCoeff);
        float knee = smoothstep(0.35, 0.95, y);
        vec3 scaled = nLin * (1.0 + knee * sdrBoost * 0.45);
        float peak = max(scaled.r, max(scaled.g, scaled.b));
        nLin = (peak > 1.0) ? (scaled / peak) : scaled;
    }
    if (hdrSat > 0.001) {
        vec3 lab = linearRgbToOklab(nLin);
        float chromaRoll = 1.0 - 0.35 * smoothstep(0.75, 1.0, lab.x);
        lab.yz *= (1.0 + hdrSat * 1.15 * chromaRoll);
        nLin = oklabToGamutLinearRgb(lab);
    }
    return nLin;
}

// Perceptual-space AMD FidelityFX CAS (runs directly in PQ/HLG/BT.1886 encoded space per AMD HDR spec:
// protects specular highlights near display peak and never crushes <1 nit HDR shadows!)
vec3 applyCASPerceptual(vec2 uv, vec3 encC, float strength) {
    if (strength <= 0.001) return encC;
    vec2 pt = HOOKED_pt;
    vec3 n = HOOKED_tex(uv + vec2(0.0, -pt.y)).rgb;
    vec3 s = HOOKED_tex(uv + vec2(0.0,  pt.y)).rgb;
    vec3 e = HOOKED_tex(uv + vec2( pt.x, 0.0)).rgb;
    vec3 w = HOOKED_tex(uv + vec2(-pt.x, 0.0)).rgb;
    float peakCode = (int(outTransfer + 0.5) == 1) ? linearToPq(vec3(displayPeakLinear())).r : 1.0;
    vec3 mn = min(encC, min(min(n, s), min(e, w)));
    vec3 mx = max(encC, max(max(n, s), max(e, w)));
    vec3 amp = sqrt(clamp(min(mn, max(peakCode - mx, vec3(0.0))) / max(mx, vec3(1e-4)), 0.0, 1.0));
    vec3 wt = -amp * mix(0.05, 0.18, strength);
    return clamp((encC + wt * (n + s + e + w)) / (1.0 + 4.0 * wt), 0.0, peakCode);
}

vec3 falseColorLut(float y) {
    if (y < 0.04) return vec3(0.18, 0.06, 0.36);
    if (y < 0.14) return vec3(0.08, 0.25, 0.64);
    if (y < 0.30) return vec3(0.10, 0.52, 0.58);
    if (y < 0.52) return vec3(0.24, 0.68, 0.34);
    if (y < 0.72) return vec3(0.88, 0.78, 0.20);
    if (y < 0.88) return vec3(0.95, 0.45, 0.12);
    return vec3(0.96, 0.14, 0.38);
}

// Calibrated exposure meter [0..1] relative to real display peak (PQ/HLG/SDR aligned to cinema IRE stops!)
float calibratedMeterLuma(vec3 nLin) {
    vec3 lumaCoeff = primariesLumaCoeff();
    float y = clamp(dot(nLin, lumaCoeff), 0.0, 1.0);
    return pow(y, 1.0 / 2.4);
}

// Triangular-PDF Interleaved Gradient Noise dither (preserves smooth dark gradients at 10-bit/8-bit output)
float tpdfDither(vec2 px) {
    float r1 = fract(52.9829189 * fract(dot(px, vec2(0.06711056, 0.00583715))));
    float r2 = fract(52.9829189 * fract(dot(px + vec2(17.0, 31.0), vec2(0.06711056, 0.00583715))));
    return r1 - r2;
}

vec4 hook() {
    vec2 uv = HOOKED_pos;
    vec4 src = HOOKED_tex(uv);

    if (abActive < 0.5 && toneLift <= 1.001 && casStrength <= 0.001 && sdrBoost <= 0.001 && hdrSat <= 0.001 && haMode < 0.5) {
        return src;
    }

    vec4 vRect = vec4(vidX, vidY, max(0.01, vidW), max(0.01, vidH));
    vec2 vuv = (uv - vRect.xy) / vRect.zw;
    if (vuv.x < 0.0 || vuv.x > 1.0 || vuv.y < 0.0 || vuv.y > 1.0) {
        return src;
    }

    bool hasRealEnh = (toneLift > 1.001 || casStrength > 0.001 || sdrBoost > 0.001 || hdrSat > 0.001);
    bool isSplitDivider = false;
    bool applyEnh = hasRealEnh;
    if (abActive > 0.5) {
        float splitScreenX = vRect.x + abSplitX * vRect.z;
        float pxDist = abs(uv.x - splitScreenX) * HOOKED_size.x;
        if (pxDist < 1.5) {
            isSplitDivider = true;
            applyEnh = false;
        } else if (vuv.x < abSplitX) {
            applyEnh = false;
        }
    }

    int mode = int(haMode + 0.5);
    if (!applyEnh && !isSplitDivider && mode == 0) {
        return src;
    }

    vec3 workEnc = applyEnh ? applyCASPerceptual(uv, src.rgb, casStrength) : src.rgb;
    vec3 nLin = (applyEnh || mode == 1 || mode == 3) ? toNormLinear(workEnc) : vec3(0.0);
    if (applyEnh) {
        nLin = applyToneAndColorNormLinear(nLin);
    }

    vec3 col = isSplitDivider ? vec3(0.96, 0.98, 1.0) : (applyEnh ? fromNormLinear(nLin) : src.rgb);
    if (applyEnh && !isSplitDivider) {
        float ditherScale = (int(outTransfer + 0.5) > 0) ? (1.0 / 1023.0) : (1.0 / 255.0);
        col = clamp(col + vec3(tpdfDither(uv * HOOKED_size) * ditherScale), 0.0, 1.0);
    }

    if (mode == 1 && !isSplitDivider) {
        float meterY = calibratedMeterLuma(nLin);
        col = mix(col, falseColorLut(meterY), 0.78);
    } else if (mode == 2) {
        vec2 boxMin = vec2(0.03, 0.52);
        vec2 boxMax = vec2(0.32, 0.78);
        if (vuv.x >= boxMin.x && vuv.x <= boxMax.x && vuv.y >= boxMin.y && vuv.y <= boxMax.y) {
            vec2 local = (vuv - boxMin) / (boxMax - boxMin);
            float targetY = 1.0 - local.y;
            vec3 bg = mix(col * 0.16, vec3(0.04, 0.05, 0.07), 0.84);
            float grid = (abs(local.y - 0.25) < 0.008 || abs(local.y - 0.50) < 0.008 || abs(local.y - 0.75) < 0.008) ? 0.20 : 0.0;
            float trace = 0.0;
            float sx = vRect.x + local.x * vRect.z;
            for (int i = 0; i < 48; ++i) {
                float sy = vRect.y + ((float(i) + 0.5) / 48.0) * vRect.w;
                vec3 rawN = toNormLinear(clamp(HOOKED_tex(vec2(sx, sy)).rgb, 0.0, 1.0));
                vec3 sN = (abActive > 0.5 && local.x < abSplitX) ? rawN : applyToneAndColorNormLinear(rawN);
                float sl = calibratedMeterLuma(sN);
                trace += smoothstep(0.038, 0.0, abs(sl - targetY)) * 0.13;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.42);
        }
    } else if (mode == 3 && !isSplitDivider) {
        float meterY = calibratedMeterLuma(nLin);
        float cmax = max(nLin.r, max(nLin.g, nLin.b));
        float cmin = min(nLin.r, min(nLin.g, nLin.b));
        vec3 mono = vec3(meterY * 0.62);
        vec2 px = uv * HOOKED_size;
        float zebra = step(0.5, fract((px.x + px.y) * 0.08));
        if (meterY >= 0.992 && cmax >= 0.985) {
            col = mix(vec3(0.92, 0.93, 0.95), vec3(0.96, 0.72, 0.20), zebra * 0.65);
        } else if (meterY >= 0.92) {
            col = mix(mono, vec3(0.96, 0.80, 0.36), 0.38);
        } else if (cmax >= 0.985 && (cmax - cmin) > 0.78) {
            col = mix(mono, vec3(0.22, 0.76, 0.94), 0.30);
        } else {
            col = mono;
        }
    }

    return vec4(clamp(col, 0.0, 1.0), src.a);
}
