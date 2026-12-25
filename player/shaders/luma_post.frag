#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float abActive;         // 0 or 1
    float abSplitX;         // 0.05..0.95 normalized inside video content rect
    float toneLift;         // 1.0 = standard/detail, 1.35 = bright, 1.58 = dynamic
    float casStrength;      // 0.0..1.0 perceptual contrast-adaptive sharpening
    float sdrBoost;         // 0.0..1.0 perceptual highlight expansion
    float hdrSat;           // 0.0..0.30 Oklab perceptual chroma boost
    float hdrAnalysisMode;  // 0=off, 1=false-color, 2=bottom-left luma waveform, 3=peak clipping & chroma
    float outPrimaries;     // 0=Rec.709/sRGB, 1=Display P3, 2=BT.2020, 3=Adobe RGB
    vec2 texSize;           // viewport pixel dimensions
    vec4 vidRect;           // (left, top, width, height) normalized 0..1 of actual video picture
};

layout(binding = 1) uniform sampler2D source;

// Reference cinema BT.1886 (gamma 2.4) EOTF & inverse EOTF
vec3 bt1886ToLinear(vec3 s) {
    return pow(max(s, vec3(0.0)), vec3(2.4));
}

vec3 linearToBt1886(vec3 l) {
    return clamp(pow(max(l, vec3(0.0)), vec3(1.0 / 2.4)), 0.0, 1.0);
}

vec3 primariesLumaCoeff() {
    int p = int(outPrimaries + 0.5);
    if (p == 1) return vec3(0.22897456, 0.69173852, 0.07928691);
    if (p == 2) return vec3(0.26270021, 0.67799807, 0.05930172);
    if (p == 3) return vec3(0.29734498, 0.62736357, 0.07529146);
    return vec3(0.21263901, 0.71516868, 0.07219232);
}

// Perceptually uniform D65-white-normalized Oklab transform (Rec.709, Display P3, BT.2020, Adobe RGB)
vec3 linRgbToOklab(vec3 c) {
    int p = int(outPrimaries + 0.5);
    float l, m, s;
    if (p == 1) {
        l = 0.4813798544 * c.r + 0.4621183697 * c.g + 0.0565017758 * c.b;
        m = 0.2288319449 * c.r + 0.6532168129 * c.g + 0.1179512422 * c.b;
        s = 0.0839457557 * c.r + 0.2241652689 * c.g + 0.6918889754 * c.b;
    } else if (p == 2) {
        l = 0.6167557872 * c.r + 0.3601983994 * c.g + 0.0230458134 * c.b;
        m = 0.2651330640 * c.r + 0.6358393641 * c.g + 0.0990275718 * c.b;
        s = 0.1001026342 * c.r + 0.2039065194 * c.g + 0.6959908464 * c.b;
    } else if (p == 3) {
        l = 0.5764322615 * c.r + 0.3699132211 * c.g + 0.0536545174 * c.b;
        m = 0.2963164739 * c.r + 0.5916761267 * c.g + 0.1120073994 * c.b;
        s = 0.1234782548 * c.r + 0.2194986958 * c.g + 0.6570230494 * c.b;
    } else {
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

vec3 oklabToLinRgb(vec3 lab) {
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

// Constant-hue Oklab gamut clipping (prevents Abney hue skew on saturated highlights)
vec3 oklabToGamutLinRgb(vec3 lab) {
    vec3 rgb = oklabToLinRgb(lab);
    if (min(rgb.r, min(rgb.g, rgb.b)) >= 0.0 && max(rgb.r, max(rgb.g, rgb.b)) <= 1.0) {
        return rgb;
    }
    float lo = 0.0;
    float hi = 1.0;
    for (int i = 0; i < 6; ++i) {
        float mid = 0.5 * (lo + hi);
        vec3 cand = oklabToLinRgb(vec3(lab.x, lab.yz * mid));
        if (min(cand.r, min(cand.g, cand.b)) >= 0.0 && max(cand.r, max(cand.g, cand.b)) <= 1.0) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return clamp(oklabToLinRgb(vec3(lab.x, lab.yz * lo)), 0.0, 1.0);
}

// Hue-preserving linear tone lift + highlight expansion + Oklab constant-hue chroma boost
vec3 applyToneAndColorLinear(vec3 lin) {
    vec3 lumaCoeff = primariesLumaCoeff();
    if (toneLift > 1.001) {
        float L = dot(lin, lumaCoeff);
        if (L > 1e-5 && L < 0.999) {
            float fL = (toneLift * L) / (1.0 + (toneLift - 1.0) * L);
            vec3 scaled = lin * (fL / L);
            float peak = max(scaled.r, max(scaled.g, scaled.b));
            lin = (peak > 1.0) ? (scaled / peak) : scaled;
        }
    }
    if (sdrBoost > 0.001) {
        float y = dot(lin, lumaCoeff);
        float knee = smoothstep(0.35, 0.95, y);
        vec3 scaled = lin * (1.0 + knee * sdrBoost * 0.45);
        float peak = max(scaled.r, max(scaled.g, scaled.b));
        lin = (peak > 1.0) ? (scaled / peak) : scaled;
    }
    if (hdrSat > 0.001) {
        vec3 lab = linRgbToOklab(lin);
        float chromaRoll = 1.0 - 0.35 * smoothstep(0.75, 1.0, lab.x);
        lab.yz *= (1.0 + hdrSat * 1.15 * chromaRoll);
        lin = oklabToGamutLinRgb(lab);
    }
    return lin;
}

// Perceptual-space AMD FidelityFX CAS (clean highlight anti-ringing & shadow preservation)
vec3 applyCASPerceptual(vec2 uv, vec3 encC, float strength) {
    if (strength <= 0.001) return encC;
    vec2 pt = 1.0 / max(texSize, vec2(1.0));
    vec3 n = texture(source, uv + vec2(0.0, -pt.y)).rgb;
    vec3 s = texture(source, uv + vec2(0.0,  pt.y)).rgb;
    vec3 e = texture(source, uv + vec2( pt.x, 0.0)).rgb;
    vec3 w = texture(source, uv + vec2(-pt.x, 0.0)).rgb;
    vec3 mn = min(encC, min(min(n, s), min(e, w)));
    vec3 mx = max(encC, max(max(n, s), max(e, w)));
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
    vec3 wt = -amp * mix(0.05, 0.18, strength);
    return clamp((encC + wt * (n + s + e + w)) / (1.0 + 4.0 * wt), 0.0, 1.0);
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

// Triangular-PDF Interleaved Gradient Noise dither before 8-bit backbuffer output (zero dark banding!)
float tpdfDither(vec2 px) {
    float r1 = fract(52.9829189 * fract(dot(px, vec2(0.06711056, 0.00583715))));
    float r2 = fract(52.9829189 * fract(dot(px + vec2(17.0, 31.0), vec2(0.06711056, 0.00583715))));
    return r1 - r2;
}

void main() {
    vec2 uv = qt_TexCoord0;
    vec4 src = texture(source, uv);

    vec2 vuv = (uv - vidRect.xy) / max(vidRect.zw, vec2(0.001));
    bool insideVideo = (vuv.x >= 0.0 && vuv.x <= 1.0 && vuv.y >= 0.0 && vuv.y <= 1.0);
    if (!insideVideo) {
        fragColor = vec4(src.rgb, src.a) * qt_Opacity;
        return;
    }

    bool hasRealEnh = (toneLift > 1.001 || casStrength > 0.001 || sdrBoost > 0.001 || hdrSat > 0.001);
    bool isSplitDivider = false;
    bool applyEnh = hasRealEnh;
    if (abActive > 0.5) {
        float splitScreenX = vidRect.x + abSplitX * vidRect.z;
        float pxDist = abs(uv.x - splitScreenX) * texSize.x;
        if (pxDist < 1.25) {
            isSplitDivider = true;
            applyEnh = false;
        } else if (vuv.x < abSplitX) {
            applyEnh = false;
        }
    }

    int mode = int(hdrAnalysisMode + 0.5);
    if (!applyEnh && !isSplitDivider && mode == 0) {
        fragColor = vec4(src.rgb, src.a) * qt_Opacity;
        return;
    }

    vec3 workEnc = applyEnh ? applyCASPerceptual(uv, src.rgb, casStrength) : src.rgb;
    vec3 lin = (applyEnh || mode == 1 || mode == 3) ? bt1886ToLinear(workEnc) : vec3(0.0);
    if (applyEnh) {
        lin = applyToneAndColorLinear(lin);
    }

    vec3 col = isSplitDivider ? vec3(0.96, 0.98, 1.0) : (applyEnh ? linearToBt1886(lin) : src.rgb);
    if (applyEnh && !isSplitDivider) {
        col = clamp(col + vec3(tpdfDither(uv * texSize) / 255.0), 0.0, 1.0);
    }

    vec3 meterLuma = primariesLumaCoeff();
    if (mode == 1 && !isSplitDivider) {
        float linY = dot(lin, meterLuma);
        float ire = linearToBt1886(vec3(linY)).r;
        col = mix(col, falseColorLut(ire), 0.78);
    } else if (mode == 2) {
        // Raised bottom-left 48-scanline calibrated IRE Luma Waveform Scope (strictly above PlayerControlBar!)
        vec2 boxMin = vec2(0.03, 0.52);
        vec2 boxMax = vec2(0.32, 0.78);
        if (vuv.x >= boxMin.x && vuv.x <= boxMax.x && vuv.y >= boxMin.y && vuv.y <= boxMax.y) {
            vec2 local = (vuv - boxMin) / (boxMax - boxMin);
            float targetY = 1.0 - local.y;
            vec3 bg = mix(col * 0.16, vec3(0.04, 0.05, 0.07), 0.84);
            float grid = (abs(local.y - 0.25) < 0.008 || abs(local.y - 0.50) < 0.008 || abs(local.y - 0.75) < 0.008) ? 0.20 : 0.0;
            float trace = 0.0;
            float sampleX = vidRect.x + local.x * vidRect.z;
            for (int i = 0; i < 48; ++i) {
                float sy = vidRect.y + ((float(i) + 0.5) / 48.0) * vidRect.w;
                vec3 rawLin = bt1886ToLinear(clamp(texture(source, vec2(sampleX, sy)).rgb, 0.0, 1.0));
                vec3 sLin = (abActive > 0.5 && local.x < abSplitX) ? rawLin : applyToneAndColorLinear(rawLin);
                float sl = linearToBt1886(vec3(dot(sLin, meterLuma))).r;
                trace += smoothstep(0.038, 0.0, abs(sl - targetY)) * 0.13;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.42);
        }
    } else if (mode == 3 && !isSplitDivider) {
        float linY = dot(lin, meterLuma);
        float ire = linearToBt1886(vec3(linY)).r;
        float cmax = max(col.r, max(col.g, col.b));
        vec3 mono = vec3(ire * 0.62);
        vec2 px = uv * texSize;
        float zebra = step(0.5, fract((px.x + px.y) * 0.08));
        if (ire >= 0.996 && cmax >= 0.996) {
            col = mix(vec3(0.92, 0.93, 0.95), vec3(0.96, 0.72, 0.20), zebra * 0.65);
        } else if (ire >= 0.92) {
            col = mix(mono, vec3(0.96, 0.80, 0.36), 0.38);
        } else if (cmax >= 0.985 && (cmax - min(col.r, min(col.g, col.b))) > 0.75) {
            col = mix(mono, vec3(0.22, 0.76, 0.94), 0.30);
        } else {
            col = mono;
        }
    }

    fragColor = vec4(clamp(col, 0.0, 1.0), src.a) * qt_Opacity;
}
