#version 450
layout(binding = 1) uniform F {
    float fieldW, fieldH, amp, sigma, pointSize;
} p;
layout(location = 0) out vec4 outField;

void main() {
    vec2 d = (gl_PointCoord * 2.0 - 1.0) * (p.pointSize * 0.5);
    float r2 = dot(d, d);
    float w = p.amp * exp(-r2 / (2.0 * p.sigma * p.sigma));
    outField = vec4(w, 0.0, 0.0, 0.0);
}