#version 450
layout(location = 0) in float vFade;
layout(location = 0) out vec4 outColor;

void main() {
    vec2 d = gl_PointCoord * 2.0 - 1.0;
    float r2 = dot(d, d);
    if (r2 > 1.0) discard;
    float fall = 1.0 - r2;
    fall *= fall;
    vec3 col = mix(vec3(0.62, 0.80, 0.92), vec3(0.92, 0.98, 1.0), fall);
    float a = fall * vFade * 0.8;
    outColor = vec4(col * a, a);
}