#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float isDark;           // 1.0 = darkroom charcoal + film grain, 0.0 = museum cotton paper
    float ambientStrength;  // 0.0..0.14 subtle Oklab ambient poster spill
    vec2 viewportSize;
    vec4 baseColor;         // base canvas rgb
    vec4 ambientColor;      // focused film Oklab dominant rgb
};

// High-frequency Interleaved Gradient Noise (zero blocky artifacts, eliminates 8-bit gradient banding)
float ign(vec2 px) {
    return fract(52.9829189 * fract(dot(px, vec2(0.06711056, 0.00583715))));
}

float hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

void main() {
    vec2 uv = qt_TexCoord0;
    vec2 px = uv * max(viewportSize, vec2(1.0));
    vec3 col = baseColor.rgb;

    // Gentle overhead projector / cinema screen diffuse ambient bounce (5% - 8% restraint)
    vec2 spillOrigin = vec2(0.50, 0.14);
    float dist = length((uv - spillOrigin) * vec2(1.15, 0.85));
    float spill = exp(-dist * dist * 2.6) * clamp(ambientStrength, 0.0, 0.14);

    if (isDark > 0.5) {
        // Darkroom: subtle top overhead bounce + very soft corner vignette + 1.6% fine 35mm grain
        col += ambientColor.rgb * spill;
        float vig = smoothstep(1.15, 0.25, length((uv - vec2(0.5, 0.45)) * vec2(1.0, 0.9)));
        col *= mix(0.92, 1.0, vig);
        float grain = (ign(px) - 0.5) * 0.017;
        col += vec3(grain);
    } else {
        // Museum Ivory Cotton Paper: subtle woven horizontal/vertical fiber micro-texture + warm bounce
        col = mix(col, ambientColor.rgb, spill * 0.45);
        float fH = (hash21(floor(px * vec2(0.18, 1.0))) - 0.5) * 0.014;
        float fV = (hash21(floor(px * vec2(1.0, 0.20))) - 0.5) * 0.010;
        float fine = (ign(px) - 0.5) * 0.011;
        col += vec3(fH + fV + fine);
    }

    fragColor = vec4(clamp(col, 0.0, 1.0), 1.0) * qt_Opacity;
}
