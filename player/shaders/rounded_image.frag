#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec2 itemSize;   // logical pixel size (width, height)
    float radius;    // corner radius in pixels
};

layout(binding = 1) uniform sampler2D source;

// Zero-FBO analytical SDF rounded-rectangle alpha mask (replaces MultiEffect + maskRect FBO!)
void main() {
    vec4 tex = texture(source, qt_TexCoord0);
    vec2 halfSize = max(itemSize * 0.5, vec2(1.0));
    float r = min(max(radius, 0.0), min(halfSize.x, halfSize.y));
    vec2 p = abs(qt_TexCoord0 * itemSize - halfSize) - (halfSize - vec2(r));
    float dist = length(max(p, vec2(0.0))) + min(max(p.x, p.y), 0.0) - r;
    float aa = 1.0 - smoothstep(-0.75, 0.75, dist);
    fragColor = tex * (aa * qt_Opacity);
}
