#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float hoverAmt;      // 0..1 smooth hover fade
    vec2 mouseUv;        // pointer 0..1 inside poster card
    vec4 accentTint;     // subtle film accent tint
};

// Coated Blu-ray slipcase / archival art-print diagonal specular sweep + optical top rim highlight
void main() {
    vec2 uv = qt_TexCoord0;
    float h = clamp(hoverAmt, 0.0, 1.0);

    // Diagonal light ribbon that glides across the print as the pointer moves
    float diag = dot(uv - mouseUv, normalize(vec2(0.76, 0.65)));
    float primarySheen = exp(-diag * diag * 26.0) * 0.14 * h;
    float secondarySheen = exp(-(diag - 0.18) * (diag - 0.18) * 65.0) * 0.05 * h;

    // Soft radial specular hotspot under pointer
    float spot = exp(-dot(uv - mouseUv, uv - mouseUv) * 5.5) * 0.065 * h;

    // Fine directional top rim reflection (anodized / gloss edge)
    float topRim = smoothstep(0.025, 0.0, uv.y) * (0.10 + 0.12 * h);

    vec3 sheenColor = mix(vec3(1.0, 0.99, 0.97), clamp(accentTint.rgb + vec3(0.45), 0.0, 1.0), 0.25);
    float alpha = clamp(primarySheen + secondarySheen + spot + topRim, 0.0, 0.30);

    fragColor = vec4(sheenColor * alpha, alpha) * qt_Opacity;
}
