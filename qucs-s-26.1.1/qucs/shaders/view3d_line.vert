// Multiphysics 3D's lines: each segment an instance, a quad round it its
// width in device pixels (square ends, as the CPU's brush), drawn a little
// toward the eye - an edge on a face shows -, its depth tested; the Cut
// cuts it where it crosses, in 3D; in perspective, its part nearer the eye than
// the nearest left out.
#version 440
layout(location = 0) in float corner;   // 0 to 3, a strip's
layout(location = 1) in vec3 a;
layout(location = 2) in vec3 b;
layout(location = 3) in vec4 color;
layout(location = 4) in float width;    // device pixels
layout(location = 0) flat out vec4 vColor;
layout(location = 1) out float vAlong;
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
// xy in clip space's -1 to 1, z its depth, w the distance from the eye
// (orthographic, 1); \a lift units toward the eye (in perspective, at the
// centre's distance: more where farther, as a pixel is).
vec4 project(vec3 p, float lift)
{
    vec3 d = p - center.xyz;
    float x = dot(d, right.xyz) * scale.x, y = dot(d, up.xyz) * scale.y, t = dot(d, toward.xyz);
    if (persp.x > 0.0) {
        float e = persp.x - t, f = persp.x / e, eb = e - lift * e / persp.x;
        return vec4(x * f, y * f, persp.z - persp.w / eb, e);
    }
    return vec4(x, y, -(t + lift) / depthRange, 1.0);
}
void main()
{
    vec3 qa = a, qb = b;
    // (Cut where it crosses the Cut, in 3D, as the CPU cuts it: across the
    // screen the quad is blended as the picture is, not as the line's own
    // length is in perspective.)
    if (clipOn > 0.5) {
        float ca = dot(qa, clip.xyz), cb = dot(qb, clip.xyz);
        if (ca > clip.w && cb > clip.w) {
            gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
            vColor = color;
            vAlong = 0.0;
            return;
        }
        if (ca > clip.w) qa = qb + (qa - qb) * ((clip.w - cb) / (ca - cb));
        else if (cb > clip.w) qb = qa + (qb - qa) * ((clip.w - ca) / (cb - ca));
    }
    if (persp.x > 0.0) {
        float ea = persp.x - dot(qa - center.xyz, toward.xyz), eb = persp.x - dot(qb - center.xyz, toward.xyz);
        if (ea < persp.y && eb < persp.y) {
            gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
            vColor = color;
            vAlong = 0.0;
            return;
        }
        if (ea < persp.y) qa = qb + (qa - qb) * ((persp.y - eb) / (ea - eb));
        else if (eb < persp.y) qb = qa + (qb - qa) * ((persp.y - ea) / (eb - ea));
    }
    vec4 pa = project(qa, bias), pb = project(qb, bias);
    vec2 sa = (pa.xy * 0.5 + 0.5) * viewport, sb = (pb.xy * 0.5 + 0.5) * viewport;
    vec2 e = sb - sa;
    float len = length(e);
    vec2 t = len > 1e-6 ? e / len : vec2(1.0, 0.0);
    vec2 n = vec2(-t.y, t.x);
    float h = 0.5 * max(1.0, width);
    int c = int(corner + 0.5);
    bool atB = c >= 2;
    vec2 at = (atB ? sb + t * h : sa - t * h) + n * ((c == 0 || c == 2) ? -h : h);
    float z = atB ? pb.z : pa.z;
    gl_Position = corr * vec4(at / viewport * 2.0 - 1.0, z, 1.0);
    vColor = color;
    vAlong = dot(atB ? qb : qa, clip.xyz);
}
