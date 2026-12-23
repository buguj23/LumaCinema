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
//!DESC LumaCinema Direct HDR Pipeline (PQ-Aware MyPlayerGO Tone Lift + CAS + True A/B + Scope)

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

vec3 toLinear(vec3 c) {
    return (isPq > 0.5) ? pqToLinear(c) : pow(max(c, vec3(0.0)), vec3(2.2));
}

vec3 fromLinear(vec3 lin) {
    return (isPq > 0.5) ? linearToPq(lin) : pow(max(lin, vec3(0.0)), vec3(1.0 / 2.2));
}

vec3 applyToneLift(vec3 rgb, float g) {
    if (g <= 1.001) return rgb;
    vec3 lin = toLinear(rgb);
    vec3 lumaCoeff = (isPq > 0.5) ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722);
    float L = dot(lin, lumaCoeff);
    if (L <= 1e-6 || L >= 0.999) return rgb;
    float fL = (g * L) / (1.0 + (g - 1.0) * L);
    vec3 lifted = min(lin * (fL / L), vec3(1.0));
    return fromLinear(lifted);
}

vec3 applyToneAndColor(vec3 c) {
    c = applyToneLift(c, toneLift);
    if (sdrBoost > 0.001 && isPq <= 0.5) {
        vec3 lin = pow(max(c, vec3(0.0)), vec3(2.2));
        float y = dot(lin, vec3(0.2126, 0.7152, 0.0722));
        float knee = smoothstep(0.35, 0.95, y);
        lin = min(lin * (1.0 + knee * sdrBoost * 0.45), vec3(1.0));
        c = pow(max(lin, vec3(0.0)), vec3(1.0 / 2.2));
    }
    if (hdrSat > 0.001) {
        float y = dot(c, (isPq > 0.5) ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722));
        c = clamp(mix(vec3(y), c, 1.0 + hdrSat), 0.0, 1.0);
    }
    return c;
}

vec3 applyCAS(vec2 uv, vec3 c, float strength) {
    if (strength <= 0.001) return c;
    vec2 pt = HOOKED_pt;
    vec3 n = HOOKED_tex(uv + vec2(0.0, -pt.y)).rgb;
    vec3 s = HOOKED_tex(uv + vec2(0.0,  pt.y)).rgb;
    vec3 e = HOOKED_tex(uv + vec2( pt.x, 0.0)).rgb;
    vec3 w = HOOKED_tex(uv + vec2(-pt.x, 0.0)).rgb;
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
    vec2 uv = HOOKED_pos;
    vec4 src = HOOKED_tex(uv);

    // Zero-overhead fast bypass when all enhancements, A/B split, and analysis overlays are off
    if (abActive < 0.5 && toneLift <= 1.001 && casStrength <= 0.001 && sdrBoost <= 0.001 && hdrSat <= 0.001 && haMode < 0.5) {
        return src;
    }

    vec3 lumaCoeff = (isPq > 0.5) ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722);
    vec3 col = src.rgb;
    if (abActive > 0.5) {
        float pxDist = abs(uv.x - abSplitX) * HOOKED_size.x;
        if (pxDist < 1.5) {
            col = vec3(0.96, 0.98, 1.0);
        } else if (uv.x >= abSplitX) {
            col = applyToneAndColor(applyCAS(uv, src.rgb, casStrength));
        }
    } else {
        col = applyToneAndColor(applyCAS(uv, src.rgb, casStrength));
    }

    int mode = int(haMode + 0.5);
    if (mode == 1) {
        float y = dot(clamp(col, 0.0, 1.0), lumaCoeff);
        col = mix(col, falseColorLut(y), 0.78);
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
                vec3 rawS = clamp(HOOKED_tex(vec2(local.x, sy)).rgb, 0.0, 1.0);
                vec3 s = (abActive > 0.5 && local.x < abSplitX) ? rawS : applyToneAndColor(rawS);
                float sl = dot(s, lumaCoeff);
                trace += smoothstep(0.042, 0.0, abs(sl - targetY)) * 0.22;
            }
            vec3 traceCol = mix(vec3(0.20, 0.88, 0.64), vec3(0.98, 0.72, 0.22), smoothstep(0.65, 0.95, targetY));
            col = bg + vec3(grid) + traceCol * clamp(trace, 0.0, 1.35);
            vec2 edge = min(local, 1.0 - local);
            if (min(edge.x, edge.y) < 0.009) col = mix(col, vec3(0.88, 0.91, 0.96), 0.42);
        }
    } else if (mode == 3) {
        float cmax = max(col.r, max(col.g, col.b));
        float y = dot(clamp(col, 0.0, 1.0), lumaCoeff);
        vec3 mono = vec3(y * 0.62);
        vec2 px = uv * HOOKED_size;
        float zebra = step(0.5, fract((px.x + px.y) * 0.08));
        if (y >= 0.996 && cmax >= 0.996) {
            col = mix(vec3(0.92, 0.93, 0.95), vec3(0.96, 0.72, 0.20), zebra * 0.65);
        } else if (y >= 0.92) {
            col = mix(mono, vec3(0.96, 0.80, 0.36), 0.38);
        } else if (cmax >= 0.985 && (cmax - min(col.r, min(col.g, col.b))) > 0.75) {
            col = mix(mono, vec3(0.22, 0.76, 0.94), 0.30);
        } else {
            col = mono;
        }
    }

    return vec4(clamp(col, 0.0, 1.0), src.a);
}
