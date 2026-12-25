#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float materialMode;  // 0 = imax_foil, 1 = criterion_cotton, 2 = film_cell, 3 = hanken_jp
    float tiltX;         // -1..+1 physical pointer tilt X
    float tiltY;         // -1..+1 physical pointer tilt Y
    float hoverAmt;      // 0..1 pointer hover intensity
    vec2 cardSize;
    vec4 accentColor;    // film Oklab accent color
};

float ign(vec2 px) {
    return fract(52.9829189 * fract(dot(px, vec2(0.06711056, 0.00583715))));
}

float hash21(vec2 p) {
    p = fract(p * vec2(127.1, 311.7));
    p += dot(p, p + 34.5);
    return fract(p.x * p.y);
}

// Physical thin-film interference spectral rainbow (cosine diffraction grating)
vec3 thinFilmIridescence(float phase) {
    vec3 rgb = 0.5 + 0.5 * cos(6.28318 * (phase + vec3(0.00, 0.33, 0.67)));
    // Blend with warm laser gold so it feels like luxury cinema foil, not cheap neon
    return mix(vec3(0.95, 0.80, 0.44), rgb, 0.52);
}

void main() {
    vec2 uv = qt_TexCoord0;
    vec2 px = uv * max(cardSize, vec2(1.0));
    int mode = int(materialMode + 0.5);
    float h = clamp(hoverAmt, 0.0, 1.0);

    // Light normal angle driven by 3D tilt
    vec2 lightDir = vec2(tiltX * 0.65, tiltY * 0.65);

    if (mode == 0) {
        // 0: IMAX Laser Iridescent Black-Gold Foil
        float brushed = (hash21(vec2(floor(px.y * 0.85), floor(px.x * 0.04))) - 0.5) * 0.032;
        float diag = dot(uv - vec2(0.5) - lightDir * 0.35, normalize(vec2(0.82, 0.57)));
        float foilBand = exp(-diag * diag * 16.0);
        float foilBand2 = exp(-(diag + 0.24) * (diag + 0.24) * 42.0);
        float phase = diag * 1.45 + tiltX * 0.55 - tiltY * 0.35;
        vec3 irid = thinFilmIridescence(phase);
        float topRim = smoothstep(0.02, 0.0, uv.y) * 0.22;
        vec3 col = irid * (foilBand * (0.14 + 0.22 * h) + foilBand2 * (0.06 + 0.10 * h))
                 + vec3(0.95, 0.84, 0.55) * topRim
                 + vec3(brushed);
        float alpha = clamp(foilBand * (0.18 + 0.26 * h) + foilBand2 * 0.12 + topRim + abs(brushed), 0.0, 0.42);
        fragColor = vec4(clamp(col, 0.0, 1.0), alpha) * qt_Opacity;
    } else if (mode == 1) {
        // 1: Criterion Museum Ivory Cotton Letterpress Paper
        float fH = (hash21(floor(px * vec2(0.16, 1.0))) - 0.5) * 0.038;
        float fV = (hash21(floor(px * vec2(1.0, 0.16))) - 0.5) * 0.030;
        float fine = (ign(px) - 0.5) * 0.025;
        float paper = fH + fV + fine;
        // Soft directional gallery light across cotton sheet
        float sheen = exp(-dot(uv - (vec2(0.45, 0.25) + lightDir * 0.25), uv - (vec2(0.45, 0.25) + lightDir * 0.25)) * 2.2);
        vec3 col = vec3(0.96, 0.94, 0.89) * (0.12 * sheen * (0.4 + 0.6 * h)) + vec3(paper * 0.55);
        float alpha = clamp(0.10 + abs(paper) * 1.2 + sheen * 0.08 * h, 0.0, 0.24);
        fragColor = vec4(clamp(col, 0.0, 1.0), alpha) * qt_Opacity;
    } else if (mode == 2) {
        // 2: 35mm Translucent Celluloid Film Cell (Darkroom Lightbox Backlight Transmission)
        float dist = length((uv - vec2(0.5) + lightDir * 0.18) * vec2(1.05, 1.25));
        float backlight = exp(-dist * dist * 1.9);
        float grain = (ign(px) - 0.5) * 0.035;
        vec3 warmBase = mix(vec3(0.96, 0.66, 0.22), clamp(accentColor.rgb + vec3(0.25), 0.0, 1.0), 0.35);
        vec3 col = warmBase * (backlight * (0.14 + 0.14 * h)) + vec3(grain);
        float edgeRim = smoothstep(0.03, 0.0, min(uv.x, 1.0 - uv.x)) * 0.12;
        float alpha = clamp(backlight * (0.16 + 0.14 * h) + edgeRim + abs(grain), 0.0, 0.34);
        fragColor = vec4(clamp(col, 0.0, 1.0), alpha) * qt_Opacity;
    } else {
        // 3: Japanese Independent Cinema "Hanken" (Washi Paper + Subtle Gloss)
        float speck = step(0.985, hash21(floor(px * 0.5))) * 0.09;
        float fiber = (hash21(floor(px * vec2(0.12, 0.85))) - 0.5) * 0.030;
        float diag = dot(uv - vec2(0.5) - lightDir * 0.3, normalize(vec2(0.6, 0.8)));
        float gloss = exp(-diag * diag * 14.0) * 0.10 * h;
        vec3 col = vec3(0.95, 0.92, 0.85) * (gloss + speck) + vec3(fiber);
        float alpha = clamp(0.08 + gloss + speck + abs(fiber), 0.0, 0.24);
        fragColor = vec4(clamp(col, 0.0, 1.0), alpha) * qt_Opacity;
    }
}
