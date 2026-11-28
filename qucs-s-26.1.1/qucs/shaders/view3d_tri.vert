// Multiphysics 3D's triangles: an orthographic or a perspective camera, each
// lit at its fragments (view3d_tri.frag) by its corners' normals blended, the
// Cut's half-space their fragments' to discard. As the CPU's (view3d.cpp).
#version 440
layout(location = 0) in vec3 position;   // relative to the scene's origin
layout(location = 1) in vec4 normal;     // xyz the corner's, w 1 a field's colours
layout(location = 2) in vec4 color;      // a its opacity
layout(location = 0) out vec4 vColor;
layout(location = 1) out float vAlong;
layout(location = 2) out vec3 vNormal;
layout(location = 3) out float vField;
layout(std140, binding = 0) uniform Buf {
    mat4 corr;
    vec4 right;
    vec4 up;
    vec4 toward;
    vec4 center;       // xyz, relative to the origin
    vec4 clip;         // xyz the Cut's axis, w where (relative)
    vec2 scale;        // clip space a unit, across and up
    vec2 viewport;     // device pixels
    float depthRange;  // the units from the centre to the clip space's depth ±1
    float bias;        // units toward the eye: lines' and dots'
    float clipOn;
    float pixel;       // units a device pixel
    vec4 key;          // xyz the key light's direction
    vec4 halfway;      // xyz its highlight's: halfway to the eye
    vec4 partShade;    // a part's light: ambient, by the eye, by the key, highlight
    vec4 fieldShade;   // a field's
    vec4 persp;        // x the eye's distance (0 orthographic), y the nearest, depth z - w / distance
};
void main()
{
    vec3 d = position - center.xyz;
    float x = dot(d, right.xyz) * scale.x, y = dot(d, up.xyz) * scale.y, t = dot(d, toward.xyz);
    if (persp.x > 0.0) {
        float e = persp.x - t;
        gl_Position = corr * vec4(x * persp.x, y * persp.x, persp.z * e - persp.w, e);
    } else {
        gl_Position = corr * vec4(x, y, -t / depthRange, 1.0);
    }
    vColor = color;
    vNormal = normal.xyz;
    vField = normal.w;
    vAlong = dot(position, clip.xyz);
}
