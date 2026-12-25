#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float materialMode;  // 0=classic(黑卡哑金), 1=swiss(棉纸压纹), 2=film(银盐暗房), 3=hanken(越前和纸), 4=holo(云母珠光), 5=velvet(精装亚麻)
    float tiltX;         // -1..+1 physical pointer tilt X
    float tiltY;         // -1..+1 physical pointer tilt Y
    float hoverAmt;      // 0..1 pointer hover intensity
    float pressWipe;     // 0.0 = settled normal card; (0.001..0.999) = sweeping brass press roller L->R
    float photoFlash;    // 0.0 = no flash; (0.0..1.0) = warm darkroom optical exposure bloom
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

float valueNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + vec2(1.0, 0.0));
    float c = hash21(i + vec2(0.0, 1.0));
    float d = hash21(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

// Fine museum cotton rag paper fiber (refined isotropic rag tooth — zero streaky woodgrain!)
float cottonGrain(vec2 px) {
    float fH = (hash21(floor(px * vec2(0.28, 1.0))) - 0.5) * 0.012;
    float fV = (hash21(floor(px * vec2(1.0, 0.28))) - 0.5) * 0.012;
    float tooth = (valueNoise(px * 0.42) - 0.5) * 0.026;
    float fine = (ign(px) - 0.5) * 0.016;
    return fH + fV + tooth + fine;
}

void main() {
    vec2 uv = qt_TexCoord0;
    vec2 px = uv * max(cardSize, vec2(1.0));
    int mode = int(materialMode + 0.5);
    float h = clamp(hoverAmt, 0.0, 1.0);
    vec2 lightDir = vec2(tiltX * 0.55, tiltY * 0.55);

    vec3 matCol = vec3(0.0);
    float matAlpha = 0.0;

    if (mode == 0) {
        // 0: 400gsm Uncoated Black Cotton Card + Restrained Satin 22k Matte Gold Foil (ZERO neon rainbow!)
        float grain = cottonGrain(px);
        // Subtle anisotropic brushed satin brass sheen moving calmly with tilt
        float brushed = (hash21(vec2(floor(px.y * 0.9), floor(px.x * 0.05))) - 0.5) * 0.022;
        vec2 lightPos = vec2(0.42, 0.26) + lightDir * 0.28;
        float raking = exp(-dot((uv - lightPos) * vec2(1.1, 1.4), (uv - lightPos) * vec2(1.1, 1.4)) * 2.6);
        float diag = dot(uv - vec2(0.5) - lightDir * 0.26, normalize(vec2(0.78, 0.62)));
        float satinBand = exp(-diag * diag * 11.0);
        float edgeBevel = smoothstep(0.018, 0.0, uv.y) * 0.16;

        vec3 matteGold = vec3(0.84, 0.72, 0.48);
        vec3 warmCharcoal = vec3(0.28, 0.26, 0.23);
        matCol = matteGold * (satinBand * (0.07 + 0.10 * h) + edgeBevel)
               + warmCharcoal * (raking * 0.14)
               + vec3(grain * 0.65 + brushed);
        matAlpha = clamp(0.08 + satinBand * (0.09 + 0.11 * h) + raking * 0.07 + edgeBevel + abs(grain) * 1.1, 0.0, 0.28);

    } else if (mode == 1) {
        // 1: Criterion 350gsm Museum Ivory Cotton Letterpress Paper (user-favorite benchmark!)
        float paper = cottonGrain(px);
        vec2 lightPos = vec2(0.45, 0.25) + lightDir * 0.25;
        float sheen = exp(-dot(uv - lightPos, uv - lightPos) * 2.2);
        // Subtle blind-debossed letterpress plate edge impression
        float dEdge = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
        float deboss = smoothstep(0.036, 0.028, dEdge) * smoothstep(0.020, 0.028, dEdge) * 0.07;
        matCol = vec3(0.97, 0.95, 0.90) * (0.12 * sheen * (0.45 + 0.55 * h)) + vec3(paper * 0.60) - vec3(deboss * 0.35);
        matAlpha = clamp(0.11 + abs(paper) * 1.25 + sheen * 0.08 * h + deboss, 0.0, 0.25);

    } else if (mode == 2) {
        // 2: Silver-Halide Darkroom Archival Contact Sheet (organic silver grain + cool baryta fiber, ZERO orange blob!)
        float silverFine = (ign(px * 1.0) - 0.5) * 0.042;
        float silverClump = (valueNoise(px * 0.42) - 0.5) * 0.036;
        float baryta = cottonGrain(px * 0.85) * 0.55;
        // Subtle directional darkroom studio light gloss on semi-matte fiber paper
        vec2 lightPos = vec2(0.36, 0.22) + lightDir * 0.28;
        float gloss = exp(-dot((uv - lightPos) * vec2(1.0, 1.35), (uv - lightPos) * vec2(1.0, 1.35)) * 3.2);
        vec3 silverTone = vec3(0.76, 0.74, 0.69);
        matCol = silverTone * (gloss * (0.09 + 0.08 * h)) + vec3(silverFine + silverClump + baryta);
        matAlpha = clamp(0.09 + gloss * (0.08 + 0.08 * h) + abs(silverFine + silverClump) * 1.15, 0.0, 0.26);

    } else if (mode == 3) {
        // 3: Authentic Handmade Echizen Kozo Japanese Washi (organic curved mulberry wisps + warm deckle rag!)
        float basePaper = cottonGrain(px * 0.85);
        // Long organic mulberry (kozo) fibers flowing subtly in 2 asymmetric directions
        float warp = valueNoise(px * 0.055) * 4.2;
        float wisp1 = smoothstep(0.86, 0.96, valueNoise(vec2(px.x * 0.03 + warp, px.y * 0.24)));
        float wisp2 = smoothstep(0.88, 0.97, valueNoise(vec2(px.x * 0.21, px.y * 0.035 + warp * 0.8)));
        float mulberry = (wisp1 * 0.055 + wisp2 * 0.045);
        vec2 lightPos = vec2(0.50, 0.28) + lightDir * 0.22;
        float softLight = exp(-dot(uv - lightPos, uv - lightPos) * 2.0);
        matCol = vec3(0.95, 0.91, 0.82) * (0.10 * softLight + mulberry * 1.4) + vec3(basePaper * 0.58);
        matAlpha = clamp(0.11 + mulberry * 1.2 + abs(basePaper) * 1.15 + softLight * 0.06 * h, 0.0, 0.26);

    } else if (mode == 4) {
        // 4: Mineral Pearl-Mica Specialty Paper (delicate silk laid paper + whisper-soft desaturated nacre luster, ZERO neon!)
        // Fine horizontal silk-laid watermark lines (classic Japanese Takeo / Curious Metallics pearl stock)
        float laidLines = sin(px.y * 1.45) * 0.014;
        float silkGrain = cottonGrain(px * 1.15) * 0.65;
        float diag = dot(uv - vec2(0.5) - lightDir * 0.34, normalize(vec2(0.72, 0.69)));
        float pearlSweep = exp(-diag * diag * 7.5);
        float pearlSub = exp(-(diag + 0.26) * (diag + 0.26) * 20.0);
        // Whisper-soft mineral nacre shift (warm champagne ivory <-> cool mineral mist, max ~10% chroma)
        float nacreT = 0.5 + 0.5 * sin(diag * 3.8 + tiltX * 1.4 - tiltY * 0.9);
        vec3 nacreTint = mix(vec3(0.96, 0.93, 0.88), vec3(0.88, 0.92, 0.95), nacreT);
        float microMica = step(0.972, hash21(floor(px * 0.65))) * (0.04 + 0.05 * h);
        matCol = nacreTint * (pearlSweep * (0.11 + 0.12 * h) + pearlSub * 0.05 + microMica)
               + vec3(laidLines + silkGrain);
        matAlpha = clamp(0.09 + pearlSweep * (0.10 + 0.12 * h) + abs(silkGrain) + microMica, 0.0, 0.28);

    } else {
        // 5: Bookbinder's Archival Linen Buckram (authentic fine warp & weft woven cloth + soft suede nap!)
        float warpThread = sin(px.x * 2.15 + hash21(vec2(0.0, floor(px.y * 0.4))) * 0.5) * 0.022;
        float weftThread = sin(px.y * 2.15 + hash21(vec2(floor(px.x * 0.4), 0.0)) * 0.5) * 0.022;
        float clothCross = (warpThread + weftThread) * 0.72;
        float nap = (valueNoise(px * 0.30) - 0.5) * 0.032 + (ign(px) - 0.5) * 0.016;
        vec2 lightPos = vec2(0.46, 0.30) + lightDir * 0.24;
        float softSheen = exp(-dot(uv - lightPos, uv - lightPos) * 2.4);
        vec3 pewterWarm = vec3(0.76, 0.75, 0.72);
        matCol = pewterWarm * (softSheen * (0.07 + 0.08 * h)) + vec3(clothCross + nap * 0.65);
        matAlpha = clamp(0.10 + abs(clothCross) * 1.4 + abs(nap) * 0.9 + softSheen * 0.06 * h, 0.0, 0.27);
    }

    // Ceremony VFX 1: Sweeping brass hot-foil press roller (zero overhead when pressWipe == 0.0)
    if (pressWipe > 0.001 && pressWipe < 0.999) {
        float unpressedMask = smoothstep(pressWipe - 0.015, pressWipe + 0.015, uv.x);
        float matKeep = mix(1.0, 0.08, unpressedMask);
        matCol *= matKeep;
        matAlpha *= matKeep;

        float dist = abs(uv.x - pressWipe);
        float core = exp(-dist * dist * 900.0);
        float halo = exp(-dist * dist * 140.0);
        vec3 brassGlow = vec3(0.95, 0.84, 0.58) * (core * 0.88 + halo * 0.28);
        matCol += brassGlow;
        matAlpha = clamp(matAlpha + core * 0.70 + halo * 0.22, 0.0, 0.92);
    }

    // Ceremony VFX 2: Warm tungsten darkroom optical exposure bloom (zero overhead when photoFlash == 0.0)
    if (photoFlash > 0.001) {
        float pf = clamp(photoFlash, 0.0, 1.0);
        vec2 dFlash = (uv - vec2(0.5, 0.32)) * vec2(1.0, 1.35);
        float radial = exp(-dot(dFlash, dFlash) * 4.2);
        float hotCore = exp(-dot(dFlash, dFlash) * 18.0);
        vec3 tungsten = mix(vec3(0.98, 0.86, 0.62), vec3(1.0, 0.97, 0.90), hotCore);
        matCol += tungsten * (radial * 0.56 + hotCore * 0.48) * pf;
        matAlpha = clamp(matAlpha + (radial * 0.46 + hotCore * 0.38) * pf, 0.0, 0.90);
    }

    fragColor = vec4(clamp(matCol, 0.0, 1.0), matAlpha) * qt_Opacity;
}
