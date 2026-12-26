#version 450
// Spray sprites: only isolated, fast particles (low SPH density) get a
// bright droplet sprite on top of the metaball surface.
layout(std430, binding = 0) readonly buffer Particles {
    vec4 pv[1004096];
    vec4 aux[1004096];
} pt;
layout(binding = 1) uniform RParams {
    vec2  screen;
    float time;
    float targetH;
    float fieldW;
    float fieldH;
    float heat;
} p;

layout(location = 0) out float vFade;

void main() {
    vec4 pv = pt.pv[gl_VertexIndex];
    vec4 aux = pt.aux[gl_VertexIndex];
    float dens = aux.x;
    float speed = aux.y;
    vFade = clamp((0.60 - dens) * 2.5, 0.0, 1.0) * clamp(speed / 700.0, 0.0, 1.0);
    if (pv.x < -500.0 || vFade <= 0.01) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        gl_PointSize = 0.0;
        return;
    }
    vec2 ndc = pv.xy / p.screen * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    gl_PointSize = 2.0 + clamp(speed / 600.0, 0.0, 2.0);
}