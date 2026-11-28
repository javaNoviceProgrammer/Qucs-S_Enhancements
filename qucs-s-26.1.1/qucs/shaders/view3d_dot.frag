#version 440
layout(location = 0) flat in vec4 vColor;
layout(location = 1) in vec2 vOffset;
layout(location = 2) flat in float vRadius;
layout(location = 3) flat in float vAlong;
layout(location = 0) out vec4 fragColor;
layout(std140, binding = 0) uniform Buf {
    mat4 corr;
    vec4 right;
    vec4 up;
    vec4 toward;
    vec4 center;
    vec4 clip;
    vec2 scale;
    vec2 viewport;
    float depthRange;
    float bias;
    float clipOn;
    float pixel;
    vec4 key;          // xyz the key light's direction
    vec4 halfway;      // xyz its highlight's: halfway to the eye
    vec4 partShade;    // a part's light: ambient, by the eye, by the key, highlight
    vec4 fieldShade;   // a field's
    vec4 persp;        // x the eye's distance (0 orthographic), y the nearest, depth z - w / distance
};
void main()
{
    if (clipOn > 0.5 && vAlong > clip.w) discard;
    if (dot(vOffset, vOffset) > (vRadius + 0.5) * (vRadius + 0.5)) discard;
    fragColor = vColor;
}
