#version 450
// Rain-on-glass residue: pv.xy = spot, aux.x = type (0 drop / 1 trail),
// aux.z = radius (px), aux.w = alpha. CPU-managed, drawn as point sprites.
layout(std430, binding = 0) readonly buffer Residue {
    vec4 pv[1024];
    vec4 aux[1024];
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
layout(location = 1) out float vType;
layout(location = 2) out float vSize;

void main() {
    vec4 pv = pt.pv[gl_VertexIndex];
    vec4 aux = pt.aux[gl_VertexIndex];
    vType = aux.x;
    if (pv.x < -500.0 || aux.w <= 0.01) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        gl_PointSize = 0.0;
        return;
    }
    vec2 ndc = pv.xy / p.screen * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    gl_PointSize = aux.z * 2.0;
    vSize = aux.z * 2.0;
    vFade = aux.w;
}