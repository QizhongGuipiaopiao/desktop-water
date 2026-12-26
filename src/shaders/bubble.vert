#version 450
layout(std430, binding = 0) readonly buffer Bubbles {
    vec4 pv[2048];
    vec4 bs[2048];
} bb;
layout(binding = 1) uniform BP {
    float dt, time, heat, W, H, waterY;
    float spawnProb, seed;
} p;

layout(location = 0) out float vFade;

void main() {
    vec4 pv = bb.pv[gl_VertexIndex];
    vec4 bs = bb.bs[gl_VertexIndex];
    vFade = clamp(bs.x * 2.0, 0.0, 1.0) * 0.45;
    if (bs.x <= 0.0 || pv.y < p.waterY + 1.0 || pv.x < -500.0) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        gl_PointSize = 0.0;
        return;
    }
    vec2 ndc = pv.xy / vec2(p.W, p.H) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    gl_PointSize = bs.y * 2.0 + 2.0;
}