#version 440

layout(location = 0) in vec4 qt_Vertex;
layout(location = 1) in vec2 qt_MultiTexCoord0;

layout(location = 0) out vec2 qt_TexCoord0;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float abActive;
    float abSplitX;
    float toneLift;
    float casStrength;
    float sdrBoost;
    float hdrSat;
    float hdrAnalysisMode;
    float outPrimaries;
    vec2 texSize;
    vec4 vidRect;
};

void main()
{
    qt_TexCoord0 = qt_MultiTexCoord0;
    gl_Position = qt_Matrix * qt_Vertex;
}
