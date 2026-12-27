#version 440

layout(location = 0) in vec2 v_texcoord;
layout(location = 0) out vec4 fragColor;
layout(binding = 0) uniform sampler2D tex;

// Fullscreen present pass: samples the 16F external video texture imported from
// libmpv's OpenGL FBO (Vulkan external memory / OpenGL RHI native texture) and
// writes unmodified RGBA16F into QQuickRhiItem's color buffer.
// libmpv renders with GL's bottom-left origin; Vulkan texture rows are top-down,
// so flip V while sampling to present the frame upright.
void main()
{
    vec4 c = texture(tex, vec2(v_texcoord.x, 1.0 - v_texcoord.y));
    fragColor = vec4(c.rgb, 1.0);
}
