// Multiphysics 3D's triangles' fragments: lit on both sides (a face between
// two domains is seen from either) by a light at the eye and a key light,
// with a highlight - a field's colours lit less, its values what they say -;
// see-through by their colour's alpha. As the CPU's (View3D::lit).
#version 440
layout(location = 0) in vec4 vColor;
layout(location = 1) in float vAlong;
layout(location = 2) in vec3 vNormal;
layout(location = 3) in float vField;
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
    float len = length(vNormal);
    vec3 n = len > 0.0 ? vNormal / len : vNormal;
    if (dot(n, toward.xyz) < 0.0) n = -n;
    float head = max(0.0, dot(n, toward.xyz)), k = max(0.0, dot(n, key.xyz));
    float spec = max(0.0, dot(n, halfway.xyz));
    spec *= spec;
    spec *= spec;
    spec *= spec;
    spec *= spec;
    spec *= spec;
    vec4 s = vField > 0.5 ? fieldShade : partShade;
    float light = s.x + s.y * head + s.z * k;
    fragColor = vec4(min(vColor.rgb * light + vec3(s.w * spec), vec3(1.0)), vColor.a);
}
