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

//!HOOK OUTPUT
//!BIND HOOKED
//!DESC LumaCinema Direct HDR Unified Pipeline (MyPlayerGO Tone Lift + CAS + True A/B + 64-Sample Scope)

vec3 applyToneLift(vec3 rgb, float g) {
    if (g <= 1.001) return rgb;
    vec3 lin = pow(max(rgb, vec3(0.0)), vec3(2.2));
    float L = dot(lin, vec3(0.2627, 0.6780, 0.0593));
    if (L <= 1e-5 || L >= 0.999) return rgb;
    float fL = (g * L) / (1.0 + (g - 1.0) * L);
    vec3 lifted = min(lin * (fL / L), vec3(1.0));
    return pow(max(lifted, vec3(0.0)), vec3(1.0 / 2.2));
}

vec3 applyCAS(vec3 c, float strength) {
    if (strength <= 0.001) return c;
    vec3 n = HOOKED_texOff(vec2( 0.0, -1.0)).rgb;
    vec3 s = HOOKED_texOff(vec2( 0.0,  1.0)).rgb;
    vec3 e = HOOKED_texOff(vec2( 1.0,  0.0)).rgb;
    vec3 w = HOOKED_texOff(vec2(-1.0,  0.0)).rgb;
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

vec4 hook() {
    vec4 src = HOOKED_texOff(0);
    if (abActive < 0.5 && toneLift <= 1.001 && casStrength <= 0.001 && sdrBoost <= 0.001 && hdrSat <= 0.001 && haMode < 0.5) {
        return src;
    }

    vec3 raw = src.rgb;
    vec3 enh = applyCAS(raw, casStrength);
    enh = applyToneLift(enh, toneLift);
    if (sdrBoost > 0.001) {
        float y = dot(max(enh, vec3(0.0)), vec3(0.2627, 0.6780, 0.0593));
        enh = enh * (1.0 + smoothstep(0.45, 0.95, y) * sdrBoost * 0.42);
    }
    if (hdrSat > 0.001) {
        float y = dot(max(enh, vec3(0.0)), vec3(0.2627, 0.6780, 0.0593));
        enh = mix(vec3(y), enh, 1.0 + hdrSat);
    }

    vec2 uv = HOOKED_pos;
    vec3 col = enh;
    if (abActive > 0.5) {
        if (abs(uv.x - abSplitX) < HOOKED_pt.x * 1.2) {
            col = vec3(1.0);
        } else if (uv.x < abSplitX) {
            col = raw;
        }
    }

    int mode = int(haMode + 0.5);
    if (mode == 1) {
        float y = dot(clamp(col, 0.0, 1.0), vec3(0.2627, 0.6780, 0.0593));
        col = mix(col, falseColorLut(y), 0.78);
    } else if (mode == 2) {
        vec2 boxMin = vec2(0.66, 0.64);
        vec2 boxMax = vec2(0.97, 0.94);
        if (uv.x >= boxMin.x && uv.x <= boxMax.x && uv.y >= boxMin.y && uv.y <= boxMax.y) {
            vec2 local = (uv - boxMin) / (boxMax - boxMin);
            float targetY = 1.0 - local.y;
            vec3 bg = mix(col * 0.16, vec3(0.04, 0.05, 0.07), 0.84);
            float grid = (abs(local.y - 0.25) < 0.007 || abs(local.y - 0.50) < 0.007 || abs(local.y - 0.75) < 0.007) ? 0.18 : 0.0;
            float trace = 0.0;
            for (int i = 0; i < 64; ++i) {
                float sy = (float(i) + 0.5) / 64.0;
                vec3 s = clamp(HOOKED_tex(vec2(local.x, sy)).rgb, 0.0, 1.0);
                float sl = dot(s, vec3(0.2627, 0.6780, 0.0593));
                trace += smoothstep(0.032, 0.0, abs(sl - targetY)) * 0.095;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.40);
        }
    } else if (mode == 3) {
        vec3 lin = pow(max(col, vec3(0.0)), vec3(2.2));
        vec3 rec709 = vec3(
             1.6605 * lin.r - 0.5876 * lin.g - 0.0728 * lin.b,
            -0.1246 * lin.r + 1.1329 * lin.g - 0.0083 * lin.b,
            -0.0182 * lin.r - 0.1006 * lin.g + 1.1187 * lin.b
        );
        float oog = max(0.0, -min(rec709.r, min(rec709.g, rec709.b)));
        float clip = max(0.0, max(rec709.r, max(rec709.g, rec709.b)) - 1.0);
        float severity = clamp(oog * 4.5 + clip * 1.4, 0.0, 1.0);
        float y = dot(clamp(col, 0.0, 1.0), vec3(0.2627, 0.6780, 0.0593));
        vec3 mono = vec3(y * 0.42);
        vec3 alertCol = mix(vec3(0.14, 0.78, 0.96), vec3(0.98, 0.18, 0.58), smoothstep(0.25, 0.85, severity));
        col = mix(mono, alertCol, smoothstep(0.05, 0.40, severity));
    }

    return vec4(col, src.a);
}
