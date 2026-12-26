#version 450
// Metaball splat: each fluid particle adds a gaussian blob into the
// low-res density field (additive blending, R32F target).
layout(std430, binding = 0) readonly buffer Particles {
    vec4 pv[1004096];
    vec4 aux[1004096];
} pt;
layout(binding = 1) uniform F {
    float fieldW, fieldH, amp, sigma, pointSize;
} p;

void main() {
    vec4 pv = pt.pv[gl_VertexIndex];
    if (pv.x < -500.0 || pt.aux[gl_VertexIndex].x <= 0.0) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        gl_PointSize = 0.0;
        return;
    }
    // field viewport is screen/2, so NDC mapping is identical to screen space
    vec2 ndc = pv.xy / vec2(p.fieldW * 2.0, p.fieldH * 2.0) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    gl_PointSize = p.pointSize;
}