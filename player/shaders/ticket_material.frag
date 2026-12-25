#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float materialMode;  // 0=classic(IMAX箔金), 1=swiss(棉纸压纹), 2=film(35mm胶片), 3=hanken(映画半券), 4=holo(全息镭射), 5=velvet(暗银丝绒)
    float tiltX;         // -1..+1 physical pointer tilt X
    float tiltY;         // -1..+1 physical pointer tilt Y
    float hoverAmt;      // 0..1 pointer hover intensity
    float pressWipe;     // 0.0 (default) = settled normal card; (0.001..0.999) = sweeping hot-foil roller left->right
    float photoFlash;    // 0.0 (default) = no flash; (0.0..1.0) = warm darkroom optical press exposure bloom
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

    vec3 matCol = vec3(0.0);
    float matAlpha = 0.0;

    if (mode == 0) {
        // 0: IMAX Laser Iridescent Black-Gold Foil (refined anisotropic brushed sheen)
        float brushed = (hash21(vec2(floor(px.y * 0.85), floor(px.x * 0.04))) - 0.5) * 0.032;
        float anisoD = uv.y - (0.34 - tiltY * 0.22);
        float aniso = exp(-anisoD * anisoD * 10.0) * (0.05 + 0.07 * h);
        float diag = dot(uv - vec2(0.5) - lightDir * 0.35, normalize(vec2(0.82, 0.57)));
        float foilBand = exp(-diag * diag * 16.0);
        float foilBand2 = exp(-(diag + 0.24) * (diag + 0.24) * 42.0);
        float phase = diag * 1.45 + tiltX * 0.55 - tiltY * 0.35;
        vec3 irid = thinFilmIridescence(phase);
        float topRim = smoothstep(0.02, 0.0, uv.y) * 0.22;
        matCol = irid * (foilBand * (0.14 + 0.22 * h) + foilBand2 * (0.06 + 0.10 * h))
               + vec3(0.95, 0.84, 0.55) * (topRim + aniso)
               + vec3(brushed);
        matAlpha = clamp(foilBand * (0.18 + 0.26 * h) + foilBand2 * 0.12 + topRim + aniso + abs(brushed), 0.0, 0.44);
    } else if (mode == 1) {
        // 1: Criterion Museum Ivory Cotton Letterpress Emboss Paper
        float fH = (hash21(floor(px * vec2(0.16, 1.0))) - 0.5) * 0.038;
        float fV = (hash21(floor(px * vec2(1.0, 0.16))) - 0.5) * 0.030;
        float fine = (ign(px) - 0.5) * 0.025;
        float paper = fH + fV + fine;
        // Soft directional gallery light across cotton sheet
        vec2 lightPos = vec2(0.45, 0.25) + lightDir * 0.25;
        float sheen = exp(-dot(uv - lightPos, uv - lightPos) * 2.2);
        matCol = vec3(0.96, 0.94, 0.89) * (0.12 * sheen * (0.4 + 0.6 * h)) + vec3(paper * 0.55);
        matAlpha = clamp(0.10 + abs(paper) * 1.2 + sheen * 0.08 * h, 0.0, 0.24);
    } else if (mode == 2) {
        // 2: 35mm Translucent Celluloid Film Cell (Darkroom Lightbox Backlight Transmission)
        float dist = length((uv - vec2(0.5) + lightDir * 0.18) * vec2(1.05, 1.25));
        float backlight = exp(-dist * dist * 1.9);
        float grain = (ign(px) - 0.5) * 0.035;
        vec3 warmBase = mix(vec3(0.96, 0.66, 0.22), clamp(accentColor.rgb + vec3(0.25), 0.0, 1.0), 0.35);
        float edgeRim = smoothstep(0.03, 0.0, min(uv.x, 1.0 - uv.x)) * 0.12;
        matCol = warmBase * (backlight * (0.14 + 0.14 * h) + edgeRim * 0.7) + vec3(grain);
        matAlpha = clamp(backlight * (0.16 + 0.14 * h) + edgeRim + abs(grain), 0.0, 0.34);
    } else if (mode == 3) {
        // 3: Japanese Independent Cinema "Hanken" (Washi Paper + Subtle Diagonal Gloss)
        float speck = step(0.985, hash21(floor(px * 0.5))) * 0.09;
        float fiber = (hash21(floor(px * vec2(0.12, 0.85))) - 0.5) * 0.030;
        float diag = dot(uv - vec2(0.5) - lightDir * 0.3, normalize(vec2(0.6, 0.8)));
        float gloss = exp(-diag * diag * 14.0) * 0.10 * h;
        matCol = vec3(0.95, 0.92, 0.85) * (gloss + speck) + vec3(fiber);
        matAlpha = clamp(0.08 + gloss + speck + abs(fiber), 0.0, 0.24);
    } else if (mode == 4) {
        // 4: Holographic Prism Diffraction Foil (multi-order micro-grating + guilloche + crisp sparkle)
        vec2 p0 = uv - vec2(0.5);
        float g1 = dot(p0 - lightDir * 0.55, normalize(vec2(0.76, 0.65)));
        float g2 = dot(p0 + lightDir * 0.42, normalize(vec2(-0.58, 0.81)));

        float caustic1 = exp(-g1 * g1 * 18.0);
        float caustic2 = exp(-(g1 - 0.22) * (g1 - 0.22) * 52.0);
        float crossCaustic = exp(-g2 * g2 * 26.0);

        // Fine hairline guilloche wave micro-grating reacting to tilt
        float guilloche = 0.5 + 0.5 * sin(px.x * 0.32 + px.y * 0.24 + sin(px.y * 0.045) * 3.4 + (tiltX - tiltY) * 8.0);
        float microRib = smoothstep(0.62, 0.96, guilloche);

        // Multi-order cosine diffraction dispersion tempered with pearl platinum & film accent
        float specPhase = g1 * 2.3 + g2 * 0.9 + tiltX * 1.15 - tiltY * 0.85;
        vec3 prismRgb = 0.5 + 0.5 * cos(6.28318 * (specPhase + vec3(0.00, 0.33, 0.67)));
        vec3 pearlBase = mix(vec3(0.90, 0.94, 1.0), clamp(accentColor.rgb + vec3(0.28), 0.0, 1.0), 0.25);
        vec3 holoTone = mix(pearlBase, prismRgb, 0.68);

        // Angle-selective crisp micro-glint specular sparkle
        float cellRand = hash21(floor(px * 0.45));
        float glintAngle = 0.5 + 0.5 * sin(cellRand * 42.0 + tiltX * 11.0 + tiltY * 9.0);
        float glint2 = glintAngle * glintAngle;
        float sparkle = step(0.988, cellRand) * (glint2 * glint2 * glint2);
        float topRim = smoothstep(0.025, 0.0, uv.y) * 0.18;

        float bandEnergy = caustic1 * (0.16 + 0.24 * h)
                         + caustic2 * (0.09 + 0.14 * h)
                         + crossCaustic * (0.07 + 0.11 * h);
        matCol = holoTone * bandEnergy * (0.78 + 0.42 * microRib)
               + vec3(0.96, 0.98, 1.0) * (sparkle * (0.28 + 0.32 * h) + topRim);
        matAlpha = clamp(bandEnergy * 0.95 + microRib * 0.035 + sparkle * 0.22 + topRim * 0.85, 0.0, 0.46);
    } else {
        // 5: Sterling Velvet Silver (deep charcoal directional nap + cool platinum filigree edge reflection)
        float nap = (hash21(floor(px * vec2(0.75, 0.28))) - 0.5) * 0.024 + (ign(px) - 0.5) * 0.018;
        vec2 centerVec = uv - vec2(0.5);
        float edgeDist = max(abs(centerVec.x) * 2.0, abs(centerVec.y) * 2.0);
        float velvetRim = smoothstep(0.58, 1.0, edgeDist) * (0.14 + 0.12 * h);
        float napBand = dot(centerVec - lightDir * 0.28, normalize(vec2(0.35, 0.94)));
        float napSweep = exp(-napBand * napBand * 5.5);

        // Cool sterling platinum filigree catching top & bottom edges
        float topEdge = smoothstep(0.035, 0.0, uv.y) * (0.24 + 0.18 * h * (0.6 + 0.4 * cos((uv.x - 0.5 - tiltX * 0.45) * 4.5)));
        float botEdge = smoothstep(0.035, 0.0, 1.0 - uv.y) * (0.16 + 0.14 * h * (0.6 + 0.4 * cos((uv.x - 0.5 + tiltX * 0.45) * 4.5)));
        float filigreeMask = smoothstep(0.014, 0.004, abs(uv.y - 0.045)) + smoothstep(0.014, 0.004, abs(uv.y - 0.955));
        float filigreeDx = uv.x - (0.5 + tiltX * 0.35);
        float filigreeSpan = exp(-filigreeDx * filigreeDx * 6.0);
        float filigreeTrace = filigreeMask * filigreeSpan * (0.16 + 0.16 * h);

        vec3 velvetTint = mix(vec3(0.52, 0.56, 0.64), clamp(accentColor.rgb + vec3(0.18), 0.0, 1.0), 0.14);
        vec3 sterling = vec3(0.86, 0.89, 0.94);

        matCol = velvetTint * (napSweep * (0.11 + 0.13 * h) + velvetRim * 0.65)
               + sterling * (topEdge + botEdge + filigreeTrace)
               + vec3(nap);
        matAlpha = clamp(napSweep * (0.12 + 0.12 * h) + velvetRim * 0.72 + topEdge * 0.85 + botEdge * 0.75 + filigreeTrace + abs(nap), 0.0, 0.40);
    }

    // Ceremony VFX 1: Sweeping hot-foil press roller (zero overhead when pressWipe == 0.0)
    if (pressWipe > 0.001 && pressWipe < 0.999) {
        float unpressedMask = smoothstep(pressWipe - 0.015, pressWipe + 0.015, uv.x);
        float matKeep = mix(1.0, 0.08, unpressedMask);
        matCol *= matKeep;
        matAlpha *= matKeep;

        float dist = abs(uv.x - pressWipe);
        float core = exp(-dist * dist * 900.0);
        float halo = exp(-dist * dist * 140.0);
        float rollerShimmer = 0.88 + 0.12 * sin(uv.y * 42.0 + pressWipe * 18.0);
        vec3 foilGlow = vec3(1.0, 0.86, 0.52) * (core * 0.95 + halo * 0.36) * rollerShimmer
                      + vec3(1.0, 0.97, 0.88) * (core * 0.35);
        matCol += foilGlow;
        matAlpha = clamp(matAlpha + core * 0.78 + halo * 0.28, 0.0, 0.96);
    }

    // Ceremony VFX 2: Warm tungsten darkroom optical exposure bloom (zero overhead when photoFlash == 0.0)
    if (photoFlash > 0.001) {
        float pf = clamp(photoFlash, 0.0, 1.0);
        vec2 dFlash = (uv - vec2(0.5, 0.32)) * vec2(1.0, 1.35);
        float radial = exp(-dot(dFlash, dFlash) * 4.2);
        float hotCore = exp(-dot(dFlash, dFlash) * 18.0);
        vec3 tungsten = mix(vec3(1.0, 0.84, 0.56), vec3(1.0, 0.96, 0.86), hotCore);
        matCol += tungsten * (radial * 0.62 + hotCore * 0.55) * pf;
        matAlpha = clamp(matAlpha + (radial * 0.52 + hotCore * 0.42) * pf, 0.0, 0.95);
    }

    fragColor = vec4(clamp(matCol, 0.0, 1.0), matAlpha) * qt_Opacity;
}
