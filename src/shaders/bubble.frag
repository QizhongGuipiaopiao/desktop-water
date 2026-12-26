#version 450
// Hollow bubble: bright rim + specular highlight dot, premultiplied alpha.
layout(location = 0) in float vFade;
layout(location = 0) out vec4 outColor;

void main() {
    vec2 d = gl_PointCoord * 2.0 - 1.0;
    float r = length(d);
    if (r > 1.0) discard;
    float ring = smoothstep(0.45, 0.70, r) * (1.0 - smoothstep(0.80, 1.0, r));
    vec2 hd = d - vec2(-0.35, -0.35);
    float highlight = exp(-dot(hd, hd) * 6.0);
    vec3 col = mix(vec3(0.70, 0.88, 1.0), vec3(1.0), highlight);
    float a = (ring * 0.30 + highlight * 0.35) * vFade;
    outColor = vec4(col * a, a);
}