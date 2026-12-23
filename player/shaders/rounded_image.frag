#version 440

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec2 itemSize;   // logical pixel size (width, height)
    vec2 texSize;    // source texture pixel size (for zero-FBO PreserveAspectCrop; pass itemSize for 1:1)
    float radius;    // corner radius in pixels
};

layout(binding = 1) uniform sampler2D source;

// Zero-FBO PreserveAspectCrop + analytical SDF anti-aliased rounded-rectangle shader!
// Eliminates BOTH maskRect FBO AND MultiEffect offscreen pass (saves >150 MB RSS on poster walls!).
void main() {
    vec2 uv = qt_TexCoord0;
    float itemAspect = itemSize.x / max(itemSize.y, 1.0);
    float srcAspect  = (texSize.x > 0.5 && texSize.y > 0.5) ? (texSize.x / texSize.y) : itemAspect;

    if (srcAspect > itemAspect + 0.001) {
        float s = itemAspect / srcAspect;
        uv.x = (uv.x - 0.5) * s + 0.5;
    } else if (itemAspect > srcAspect + 0.001) {
        float s = srcAspect / itemAspect;
        uv.y = (uv.y - 0.5) * s + 0.5;
    }

    vec4 tex = texture(source, uv);
    vec2 halfSize = max(itemSize * 0.5, vec2(1.0));
    float r = min(max(radius, 0.0), min(halfSize.x, halfSize.y));
    vec2 p = abs(qt_TexCoord0 * itemSize - halfSize) - (halfSize - vec2(r));
    float dist = length(max(p, vec2(0.0))) + min(max(p.x, p.y), 0.0) - r;
    float aa = 1.0 - smoothstep(-0.75, 0.75, dist);
    fragColor = tex * (aa * qt_Opacity);
}
