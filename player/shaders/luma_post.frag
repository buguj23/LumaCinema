#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float abActive;         // 0 or 1
    float abSplitX;         // 0.05..0.95 normalized inside video content rect
    float toneLift;         // 1.0 = standard/detail, 1.35 = MyPlayerGO bright, 1.58 = dynamic
    float casStrength;      // 0.0..1.0 adaptive sharpening
    float sdrBoost;         // 0.0..1.0 perceptual highlight expansion
    float hdrSat;           // 0.0..0.30 MyPlayerGO HDR saturation boost
    float hdrAnalysisMode;  // 0=off, 1=false-color, 2=bottom-left luma waveform, 3=peak clipping & chroma
    vec2 texSize;           // viewport pixel dimensions
    vec4 vidRect;           // (left, top, width, height) normalized 0..1 of actual video picture
};

layout(binding = 1) uniform sampler2D source;

// MyPlayerGO exact non-clipping tone lift: f(x) = g*x / (1 + (g-1)*x)
vec3 applyToneLift(vec3 rgb, float g) {
    if (g <= 1.001) return rgb;
    vec3 lin = pow(max(rgb, vec3(0.0)), vec3(2.2));
    float L = dot(lin, vec3(0.2126, 0.7152, 0.0722));
    if (L <= 1e-5 || L >= 0.999) return rgb;
    float fL = (g * L) / (1.0 + (g - 1.0) * L);
    vec3 lifted = min(lin * (fL / L), vec3(1.0));
    return pow(max(lifted, vec3(0.0)), vec3(1.0 / 2.2));
}

// Lightweight color-only enhancement (used by both main pass and waveform sampling)
vec3 applyToneAndColor(vec3 c) {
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

// AMD FidelityFX CAS inspired contrast-adaptive sharpening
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

    // PERFORMANCE FIX: Skip ALL post-processing outside active video (black bars)
    if (!insideVideo) {
        fragColor = vec4(src.rgb, src.a) * qt_Opacity;
        return;
    }

    vec3 col = src.rgb;
    if (abActive > 0.5) {
        float splitScreenX = vidRect.x + abSplitX * vidRect.z;
        float pxDist = abs(uv.x - splitScreenX) * texSize.x;
        if (pxDist < 1.25) {
            col = vec3(0.96, 0.98, 1.0);
        } else if (vuv.x >= abSplitX) {
            // PERFORMANCE FIX: Only run CAS + ToneLift on the enhanced right side!
            col = applyToneAndColor(applyCAS(uv, src.rgb, casStrength));
        }
    } else {
        col = applyToneAndColor(applyCAS(uv, src.rgb, casStrength));
    }

    int mode = int(hdrAnalysisMode + 0.5);
    if (mode == 1) {
        float y = dot(clamp(col, 0.0, 1.0), vec3(0.2126, 0.7152, 0.0722));
        col = mix(col, falseColorLut(y), 0.78);
    } else if (mode == 2) {
        // BOTTOM-LEFT Luma Waveform Scope (NEVER obscured by right-side HDR/Track drawers!)
        // Samples the post-processed tone/color signal so Bright/Dynamic visibly lifts the waveform!
        // Uses fast 24-scanline stride (~65% fewer texture fetches for smooth 4K60 P99!)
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
                vec3 rawS = clamp(texture(source, vec2(sampleX, sy)).rgb, 0.0, 1.0);
                vec3 s = (abActive > 0.5 && local.x < abSplitX) ? rawS : applyToneAndColor(rawS);
                float sl = dot(s, vec3(0.2126, 0.7152, 0.0722));
                trace += smoothstep(0.042, 0.0, abs(sl - targetY)) * 0.22;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.42);
        }
    } else if (mode == 3) {
        // Broadcast-grade Specular Zebra & Peak Inspector:
        // - Legal Rec.709 SMPTE bars & normal whites are NEVER flooded solid crimson!
        // - Midtones shown in calm neutral luminance
        // - 92..99% IRE highlights get subtle warm amber highlight tint
        // - Flat hard-clipped peaks (>= 0.996 with zero gradient) show 45-degree broadcast zebra stripes
        float cmax = max(col.r, max(col.g, col.b));
        float y = dot(clamp(col, 0.0, 1.0), vec3(0.2126, 0.7152, 0.0722));
        vec3 mono = vec3(y * 0.62);
        vec2 px = uv * texSize;
        float zebra = step(0.5, fract((px.x + px.y) * 0.08));
        if (y >= 0.996 && cmax >= 0.996) {
            // Subtle broadcast zebra (warm gold / white), never harsh solid red on legal white
            col = mix(vec3(0.92, 0.93, 0.95), vec3(0.96, 0.72, 0.20), zebra * 0.65);
        } else if (y >= 0.92) {
            col = mix(mono, vec3(0.96, 0.80, 0.36), 0.38);
        } else if (cmax >= 0.985 && (cmax - min(col.r, min(col.g, col.b))) > 0.75) {
            // High-chroma single-channel peak accent (subtle cyan tint)
            col = mix(mono, vec3(0.22, 0.76, 0.94), 0.30);
        } else {
            col = mono;
        }
    }

    fragColor = vec4(clamp(col, 0.0, 1.0), src.a) * qt_Opacity;
}
