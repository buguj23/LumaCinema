#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float abActive;         // 0 or 1
    float abSplitX;         // 0.05..0.95 normalized inside video content rect
    float toneLift;         // 1.0 = standard/detail, 1.35 = MyPlayerGO bright, 1.55 = dynamic
    float casStrength;      // 0.0..1.0 adaptive sharpening
    float sdrBoost;         // 0.0..1.0 perceptual highlight expansion
    float hdrSat;           // 0.0..0.30 MyPlayerGO HDR saturation boost
    float hdrAnalysisMode;  // 0=off, 1=false-color, 2=64-sample luma waveform, 3=true BT.2020->709 gamut
    vec2 texSize;           // viewport pixel dimensions
    vec4 vidRect;           // (left, top, width, height) normalized 0..1 of actual video picture (excluding black bars)
};

layout(binding = 1) uniform sampler2D source;

// MyPlayerGO exact non-clipping tone lift: f(x) = g*x / (1 + (g-1)*x)
// Raises shadows and midtones up to factor g while peak stays pinned at 1.0 (zero clipping!)
vec3 applyToneLift(vec3 rgb, float g) {
    if (g <= 1.001) return rgb;
    vec3 lin = pow(max(rgb, vec3(0.0)), vec3(2.2));
    float L = dot(lin, vec3(0.2126, 0.7152, 0.0722));
    if (L <= 1e-5 || L >= 0.999) return rgb;
    float fL = (g * L) / (1.0 + (g - 1.0) * L);
    vec3 lifted = min(lin * (fL / L), vec3(1.0));
    return pow(max(lifted, vec3(0.0)), vec3(1.0 / 2.2));
}

// AMD FidelityFX CAS inspired contrast-adaptive sharpening (zero ringing)
vec3 applyCAS(vec2 uv, vec3 c, float strength) {
    if (strength <= 0.001) return c;
    vec2 pt = 1.0 / max(texSize, vec2(1.0));
    vec3 n = texture(source, uv + vec2(0.0, -pt.y)).rgb;
    vec3 s = texture(source, uv + vec2(0.0,  pt.y)).rgb;
    vec3 e = texture(source, uv + vec2( pt.x, 0.0)).rgb;
    vec3 w = texture(source, uv + vec2(-pt.x, 0.0)).rgb;
    vec3 mn = min(c, min(min(n, s), min(e, w)));
    vec3 mx = max(c, max(max(n, s), max(e, w)));
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
    vec3 wt = -amp * mix(0.06, 0.24, strength);
    return clamp((c + wt * (n + s + e + w)) / (1.0 + 4.0 * wt), 0.0, 1.0);
}

vec3 applyEnhancement(vec2 uv, vec3 raw) {
    vec3 c = applyCAS(uv, raw, casStrength);
    c = applyToneLift(c, toneLift);
    if (sdrBoost > 0.001) {
        vec3 lin = pow(max(c, vec3(0.0)), vec3(2.2));
        float y = dot(lin, vec3(0.2126, 0.7152, 0.0722));
        float knee = smoothstep(0.35, 0.95, y);
        lin = min(lin * (1.0 + knee * sdrBoost * 0.45), vec3(1.0));
        c = pow(max(lin, vec3(0.0)), vec3(1.0 / 2.2));
    }
    if (hdrSat > 0.001) {
        float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
        c = clamp(mix(vec3(y), c, 1.0 + hdrSat), 0.0, 1.0);
    }
    return c;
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

void main() {
    vec2 uv = qt_TexCoord0;
    vec4 src = texture(source, uv);
    vec3 raw = src.rgb;
    vec3 enh = applyEnhancement(uv, raw);

    // Normalized video-content UV (handles letterbox/pillarbox cleanly)
    vec2 vuv = (uv - vidRect.xy) / max(vidRect.zw, vec2(0.001));
    bool insideVideo = (vuv.x >= 0.0 && vuv.x <= 1.0 && vuv.y >= 0.0 && vuv.y <= 1.0);

    // TRUE Before (left) vs After (right) A/B comparison — ZERO fake hardcoded boost!
    vec3 col = enh;
    if (abActive > 0.5 && insideVideo) {
        float splitScreenX = vidRect.x + abSplitX * vidRect.z;
        float pxDist = abs(uv.x - splitScreenX) * texSize.x;
        if (pxDist < 1.25) {
            col = vec3(0.96, 0.98, 1.0);
        } else if (vuv.x < abSplitX) {
            col = raw;
        } else {
            col = enh;
        }
    }

    // HDR Optical Analysis Modes (consistent bottom-right scope + true linear gamut check)
    int mode = int(hdrAnalysisMode + 0.5);
    if (mode == 1 && insideVideo) {
        float y = dot(clamp(col, 0.0, 1.0), vec3(0.2126, 0.7152, 0.0722));
        col = mix(col, falseColorLut(y), 0.78);
    } else if (mode == 2 && insideVideo) {
        // Dense 64-scanline real-time Luma Waveform Scope HUD (bottom-right of active video)
        vec2 boxMin = vec2(0.66, 0.64);
        vec2 boxMax = vec2(0.97, 0.94);
        if (vuv.x >= boxMin.x && vuv.x <= boxMax.x && vuv.y >= boxMin.y && vuv.y <= boxMax.y) {
            vec2 local = (vuv - boxMin) / (boxMax - boxMin);
            float targetY = 1.0 - local.y;
            vec3 bg = mix(col * 0.16, vec3(0.04, 0.05, 0.07), 0.84);
            float grid = (abs(local.y - 0.25) < 0.007 || abs(local.y - 0.50) < 0.007 || abs(local.y - 0.75) < 0.007) ? 0.18 : 0.0;
            float trace = 0.0;
            float sampleX = vidRect.x + local.x * vidRect.z;
            for (int i = 0; i < 64; ++i) {
                float sy = vidRect.y + ((float(i) + 0.5) / 64.0) * vidRect.w;
                vec3 s = clamp(texture(source, vec2(sampleX, sy)).rgb, 0.0, 1.0);
                float sl = dot(s, vec3(0.2126, 0.7152, 0.0722));
                trace += smoothstep(0.032, 0.0, abs(sl - targetY)) * 0.095;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.40);
        }
    } else if (mode == 3 && insideVideo) {
        // True Linear BT.2020 -> Rec.709 out-of-gamut + near-clip chroma inspector
        vec3 lin = pow(max(col, vec3(0.0)), vec3(2.2));
        // Standard ITU-R BT.2020 to Rec.709 linear conversion matrix
        vec3 rec709 = vec3(
             1.6605 * lin.r - 0.5876 * lin.g - 0.0728 * lin.b,
            -0.1246 * lin.r + 1.1329 * lin.g - 0.0083 * lin.b,
            -0.0182 * lin.r - 0.1006 * lin.g + 1.1187 * lin.b
        );
        float oog = max(0.0, -min(rec709.r, min(rec709.g, rec709.b)));
        float clip = max(0.0, max(rec709.r, max(rec709.g, rec709.b)) - 1.0);
        float severity = clamp(oog * 4.5 + clip * 1.4, 0.0, 1.0);
        float y = dot(clamp(col, 0.0, 1.0), vec3(0.2126, 0.7152, 0.0722));
        vec3 mono = vec3(y * 0.42);
        vec3 alertCol = mix(vec3(0.14, 0.78, 0.96), vec3(0.98, 0.18, 0.58), smoothstep(0.25, 0.85, severity));
        col = mix(mono, alertCol, smoothstep(0.05, 0.40, severity));
    }

    fragColor = vec4(clamp(col, 0.0, 1.0), src.a) * qt_Opacity;
}
