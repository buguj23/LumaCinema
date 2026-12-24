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

//!PARAM isPq
//!TYPE DYNAMIC float
0.0

//!HOOK OUTPUT
//!BIND HOOKED
//!DESC LumaCinema Direct HDR Pipeline (Linear PQ/sRGB EOTF + Oklab Chroma + Linear CAS + True A/B + Optical Scope)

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

vec3 srgbToLinear(vec3 s) {
    vec3 c = max(s, vec3(0.0));
    vec3 lo = c / 12.92;
    vec3 hi = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(lo, hi, step(vec3(0.04045), c));
}

vec3 linearToSrgb(vec3 l) {
    vec3 c = max(l, vec3(0.0));
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return clamp(mix(lo, hi, step(vec3(0.0031308), c)), 0.0, 1.0);
}

vec3 toLinear(vec3 c) {
    return (isPq > 0.5) ? pqToLinear(c) : srgbToLinear(c);
}

vec3 fromLinear(vec3 lin) {
    return (isPq > 0.5) ? linearToPq(lin) : linearToSrgb(lin);
}

// Perceptual Oklab transform supporting both Rec.709 (SDR) and BT.2020 (PQ HDR) linear RGB
vec3 linearRgbToOklab(vec3 c) {
    float l, m, s;
    if (isPq > 0.5) {
        // BT.2020 linear -> LMS (Oklab M1 * BT.2020->XYZ)
        l = 0.6167596970 * c.r + 0.3601880240 * c.g + 0.0230522790 * c.b;
        m = 0.2651316740 * c.r + 0.6358515800 * c.g + 0.0990167460 * c.b;
        s = 0.1001279150 * c.r + 0.2038783840 * c.g + 0.6959937010 * c.b;
    } else {
        l = 0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b;
        m = 0.2119034982 * c.r + 0.6806995451 * c.g + 0.1073969566 * c.b;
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
    float l_ = lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z;
    float m_ = lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z;
    float s_ = lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z;
    float l = l_ * l_ * l_;
    float m = m_ * m_ * m_;
    float s = s_ * s_ * s_;
    if (isPq > 0.5) {
        // LMS -> BT.2020 linear
        return vec3(
            +2.0562939330 * l - 1.1965734370 * m + 0.1402795040 * s,
            -0.8421409830 * l + 2.1380501950 * m - 0.2959092120 * s,
            -0.0493027950 * l - 0.4547380870 * m + 1.5040408820 * s
        );
    }
    return vec3(
        +4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
        -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
        -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s
    );
}

vec3 applyToneAndColorLinear(vec3 lin) {
    vec3 lumaCoeff = (isPq > 0.5) ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722);
    if (toneLift > 1.001) {
        float L = dot(lin, lumaCoeff);
        if (L > 1e-6 && L < 0.999) {
            float fL = (toneLift * L) / (1.0 + (toneLift - 1.0) * L);
            lin = min(lin * (fL / L), vec3(1.0));
        }
    }
    if (sdrBoost > 0.001 && isPq <= 0.5) {
        float y = dot(lin, lumaCoeff);
        float knee = smoothstep(0.35, 0.95, y);
        lin = min(lin * (1.0 + knee * sdrBoost * 0.45), vec3(1.0));
    }
    if (hdrSat > 0.001) {
        vec3 lab = linearRgbToOklab(lin);
        float chromaRoll = 1.0 - 0.35 * smoothstep(0.75, 1.0, lab.x);
        lab.yz *= (1.0 + hdrSat * 1.15 * chromaRoll);
        lin = clamp(oklabToLinearRgb(lab), 0.0, 1.0);
    }
    return lin;
}

// Linear-light contrast-adaptive sharpening (prevents dark PQ/gamma edge halos)
vec3 applyCASLinear(vec2 uv, vec3 linC, float strength) {
    if (strength <= 0.001) return linC;
    vec2 pt = HOOKED_pt;
    vec3 n = toLinear(HOOKED_tex(uv + vec2(0.0, -pt.y)).rgb);
    vec3 s = toLinear(HOOKED_tex(uv + vec2(0.0,  pt.y)).rgb);
    vec3 e = toLinear(HOOKED_tex(uv + vec2( pt.x, 0.0)).rgb);
    vec3 w = toLinear(HOOKED_tex(uv + vec2(-pt.x, 0.0)).rgb);
    vec3 mn = min(linC, min(min(n, s), min(e, w)));
    vec3 mx = max(linC, max(max(n, s), max(e, w)));
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
    vec3 wt = -amp * mix(0.06, 0.22, strength);
    return clamp((linC + wt * (n + s + e + w)) / (1.0 + 4.0 * wt), 0.0, 1.0);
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

// Calibrated perceptual meter value (0..1): exact PQ code value for 10,000-nit HDR, sRGB IRE for SDR
float calibratedMeterLuma(vec3 lin) {
    vec3 lumaCoeff = (isPq > 0.5) ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722);
    float linY = clamp(dot(lin, lumaCoeff), 0.0, 1.0);
    return fromLinear(vec3(linY)).r;
}

vec4 hook() {
    vec2 uv = HOOKED_pos;
    vec4 src = HOOKED_tex(uv);

    if (abActive < 0.5 && toneLift <= 1.001 && casStrength <= 0.001 && sdrBoost <= 0.001 && hdrSat <= 0.001 && haMode < 0.5) {
        return src;
    }

    vec3 lin = toLinear(src.rgb);
    bool isSplitDivider = false;
    if (abActive > 0.5) {
        float pxDist = abs(uv.x - abSplitX) * HOOKED_size.x;
        if (pxDist < 1.5) {
            isSplitDivider = true;
        } else if (uv.x >= abSplitX) {
            lin = applyToneAndColorLinear(applyCASLinear(uv, lin, casStrength));
        }
    } else {
        lin = applyToneAndColorLinear(applyCASLinear(uv, lin, casStrength));
    }

    vec3 col = isSplitDivider ? vec3(0.96, 0.98, 1.0) : fromLinear(lin);

    int mode = int(haMode + 0.5);
    if (mode == 1 && !isSplitDivider) {
        float meterY = calibratedMeterLuma(lin);
        col = mix(col, falseColorLut(meterY), 0.78);
    } else if (mode == 2) {
        vec2 boxMin = vec2(0.03, 0.64);
        vec2 boxMax = vec2(0.34, 0.94);
        if (uv.x >= boxMin.x && uv.x <= boxMax.x && uv.y >= boxMin.y && uv.y <= boxMax.y) {
            vec2 local = (uv - boxMin) / (boxMax - boxMin);
            float targetY = 1.0 - local.y;
            vec3 bg = mix(col * 0.16, vec3(0.04, 0.05, 0.07), 0.84);
            float grid = (abs(local.y - 0.25) < 0.008 || abs(local.y - 0.50) < 0.008 || abs(local.y - 0.75) < 0.008) ? 0.20 : 0.0;
            float trace = 0.0;
            for (int i = 0; i < 24; ++i) {
                float sy = (float(i) + 0.5) / 24.0;
                vec3 rawLin = toLinear(clamp(HOOKED_tex(vec2(local.x, sy)).rgb, 0.0, 1.0));
                vec3 sLin = (abActive > 0.5 && local.x < abSplitX) ? rawLin : applyToneAndColorLinear(rawLin);
                float sl = calibratedMeterLuma(sLin);
                trace += smoothstep(0.042, 0.0, abs(sl - targetY)) * 0.22;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.42);
        }
    } else if (mode == 3 && !isSplitDivider) {
        float meterY = calibratedMeterLuma(lin);
        float cmax = max(col.r, max(col.g, col.b));
        vec3 mono = vec3(meterY * 0.62);
        vec2 px = uv * HOOKED_size;
        float zebra = step(0.5, fract((px.x + px.y) * 0.08));
        // For PQ HDR, 0.75 ~= 1000 nit specular peak; for SDR, 0.996 is full white clip
        float clipThresh = (isPq > 0.5) ? 0.76 : 0.996;
        float highThresh = (isPq > 0.5) ? 0.68 : 0.92;
        if (meterY >= clipThresh) {
            col = mix(vec3(0.92, 0.93, 0.95), vec3(0.96, 0.72, 0.20), zebra * 0.65);
        } else if (meterY >= highThresh) {
            col = mix(mono, vec3(0.96, 0.80, 0.36), 0.38);
        } else if (cmax >= 0.985 && (cmax - min(col.r, min(col.g, col.b))) > 0.75) {
            col = mix(mono, vec3(0.22, 0.76, 0.94), 0.30);
        } else {
            col = mono;
        }
    }

    return vec4(clamp(col, 0.0, 1.0), src.a);
}
