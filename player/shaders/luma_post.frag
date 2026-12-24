#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float abActive;         // 0 or 1
    float abSplitX;         // 0.05..0.95 normalized inside video content rect
    float toneLift;         // 1.0 = standard/detail, 1.35 = bright, 1.58 = dynamic
    float casStrength;      // 0.0..1.0 linear-light adaptive sharpening
    float sdrBoost;         // 0.0..1.0 perceptual highlight expansion
    float hdrSat;           // 0.0..0.30 Oklab perceptual chroma boost
    float hdrAnalysisMode;  // 0=off, 1=false-color, 2=bottom-left luma waveform, 3=peak clipping & chroma
    vec2 texSize;           // viewport pixel dimensions
    vec4 vidRect;           // (left, top, width, height) normalized 0..1 of actual video picture
};

layout(binding = 1) uniform sampler2D source;

// Exact IEC 61966-2-1 sRGB EOTF & inverse EOTF (replaces approximate pow(2.2))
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

// Perceptually uniform Oklab transform (Björn Ottosson) — prevents hue shift & skin-tone skew!
vec3 linSrgbToOklab(vec3 c) {
    float l = 0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b;
    float m = 0.2119034982 * c.r + 0.6806995451 * c.g + 0.1073969566 * c.b;
    float s = 0.0883024619 * c.r + 0.2817188376 * c.g + 0.6299787005 * c.b;
    float l_ = pow(max(l, 0.0), 1.0 / 3.0);
    float m_ = pow(max(m, 0.0), 1.0 / 3.0);
    float s_ = pow(max(s, 0.0), 1.0 / 3.0);
    return vec3(
        0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_,
        1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_,
        0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_
    );
}

vec3 oklabToLinSrgb(vec3 lab) {
    float l_ = lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z;
    float m_ = lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z;
    float s_ = lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z;
    float l = l_ * l_ * l_;
    float m = m_ * m_ * m_;
    float s = s_ * s_ * s_;
    return vec3(
        +4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
        -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
        -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s
    );
}

// Non-clipping linear tone lift + highlight expansion + Oklab soft-clipped chroma boost
vec3 applyToneAndColorLinear(vec3 lin) {
    if (toneLift > 1.001) {
        float L = dot(lin, vec3(0.2126, 0.7152, 0.0722));
        if (L > 1e-5 && L < 0.999) {
            float fL = (toneLift * L) / (1.0 + (toneLift - 1.0) * L);
            lin = min(lin * (fL / L), vec3(1.0));
        }
    }
    if (sdrBoost > 0.001) {
        float y = dot(lin, vec3(0.2126, 0.7152, 0.0722));
        float knee = smoothstep(0.35, 0.95, y);
        lin = min(lin * (1.0 + knee * sdrBoost * 0.45), vec3(1.0));
    }
    if (hdrSat > 0.001) {
        vec3 lab = linSrgbToOklab(lin);
        // Soft-rolloff chroma gain near high luminance so highlights never clip into neon blocks
        float chromaRoll = 1.0 - 0.35 * smoothstep(0.75, 1.0, lab.x);
        float gain = 1.0 + hdrSat * 1.15 * chromaRoll;
        lab.yz *= gain;
        lin = clamp(oklabToLinSrgb(lab), 0.0, 1.0);
    }
    return lin;
}

// Linear-light AMD FidelityFX CAS contrast-adaptive sharpening (zero dark gamma halos!)
vec3 applyCASLinear(vec2 uv, vec3 linC, float strength) {
    if (strength <= 0.001) return linC;
    vec2 pt = 1.0 / max(texSize, vec2(1.0));
    vec3 n = srgbToLinear(texture(source, uv + vec2(0.0, -pt.y)).rgb);
    vec3 s = srgbToLinear(texture(source, uv + vec2(0.0,  pt.y)).rgb);
    vec3 e = srgbToLinear(texture(source, uv + vec2( pt.x, 0.0)).rgb);
    vec3 w = srgbToLinear(texture(source, uv + vec2(-pt.x, 0.0)).rgb);
    vec3 mn = min(linC, min(min(n, s), min(e, w)));
    vec3 mx = max(linC, max(max(n, s), max(e, w)));
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
    vec3 wt = -amp * mix(0.06, 0.22, strength);
    return clamp((linC + wt * (n + s + e + w)) / (1.0 + 4.0 * wt), 0.0, 1.0);
}

// Calibrated perceptual IRE false-color LUT (input is perceptual luminance 0..1)
vec3 falseColorLut(float y) {
    if (y < 0.04) return vec3(0.18, 0.06, 0.36);
    if (y < 0.14) return vec3(0.08, 0.25, 0.64);
    if (y < 0.30) return vec3(0.10, 0.52, 0.58);
    if (y < 0.52) return vec3(0.24, 0.68, 0.34);
    if (y < 0.72) return vec3(0.88, 0.78, 0.20);
    if (y < 0.88) return vec3(0.95, 0.45, 0.12);
    return vec3(0.96, 0.14, 0.38);
}

void main() {
    vec2 uv = qt_TexCoord0;
    vec4 src = texture(source, uv);

    // Normalized video-content UV (handles letterbox/pillarbox cleanly)
    vec2 vuv = (uv - vidRect.xy) / max(vidRect.zw, vec2(0.001));
    bool insideVideo = (vuv.x >= 0.0 && vuv.x <= 1.0 && vuv.y >= 0.0 && vuv.y <= 1.0);

    if (!insideVideo) {
        fragColor = vec4(src.rgb, src.a) * qt_Opacity;
        return;
    }

    vec3 lin = srgbToLinear(src.rgb);
    bool isSplitDivider = false;
    if (abActive > 0.5) {
        float splitScreenX = vidRect.x + abSplitX * vidRect.z;
        float pxDist = abs(uv.x - splitScreenX) * texSize.x;
        if (pxDist < 1.25) {
            isSplitDivider = true;
        } else if (vuv.x >= abSplitX) {
            lin = applyToneAndColorLinear(applyCASLinear(uv, lin, casStrength));
        }
    } else {
        lin = applyToneAndColorLinear(applyCASLinear(uv, lin, casStrength));
    }

    vec3 col = isSplitDivider ? vec3(0.96, 0.98, 1.0) : linearToSrgb(lin);

    int mode = int(hdrAnalysisMode + 0.5);
    if (mode == 1 && !isSplitDivider) {
        float linY = dot(lin, vec3(0.2126, 0.7152, 0.0722));
        float ire = linearToSrgb(vec3(linY)).r;
        col = mix(col, falseColorLut(ire), 0.78);
    } else if (mode == 2) {
        // Bottom-left calibrated IRE Luma Waveform Scope
        vec2 boxMin = vec2(0.03, 0.64);
        vec2 boxMax = vec2(0.34, 0.94);
        if (vuv.x >= boxMin.x && vuv.x <= boxMax.x && vuv.y >= boxMin.y && vuv.y <= boxMax.y) {
            vec2 local = (vuv - boxMin) / (boxMax - boxMin);
            float targetY = 1.0 - local.y;
            vec3 bg = mix(col * 0.16, vec3(0.04, 0.05, 0.07), 0.84);
            float grid = (abs(local.y - 0.25) < 0.008 || abs(local.y - 0.50) < 0.008 || abs(local.y - 0.75) < 0.008) ? 0.20 : 0.0;
            float trace = 0.0;
            float sampleX = vidRect.x + local.x * vidRect.z;
            for (int i = 0; i < 24; ++i) {
                float sy = vidRect.y + ((float(i) + 0.5) / 24.0) * vidRect.w;
                vec3 rawLin = srgbToLinear(clamp(texture(source, vec2(sampleX, sy)).rgb, 0.0, 1.0));
                vec3 sLin = (abActive > 0.5 && local.x < abSplitX) ? rawLin : applyToneAndColorLinear(rawLin);
                float sl = linearToSrgb(vec3(dot(sLin, vec3(0.2126, 0.7152, 0.0722)))).r;
                trace += smoothstep(0.042, 0.0, abs(sl - targetY)) * 0.22;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.42);
        }
    } else if (mode == 3 && !isSplitDivider) {
        float linY = dot(lin, vec3(0.2126, 0.7152, 0.0722));
        float ire = linearToSrgb(vec3(linY)).r;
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
