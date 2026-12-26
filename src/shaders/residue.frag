#version 450
// Rain-on-glass look: each drop is a tiny convex lens showing an inverted,
// slightly wide-angle view of the desktop behind it, with a bright rim and
// a specular glint; sliding drops leave faint wet trails (type 1).
layout(location = 0) in float vFade;
layout(location = 1) in float vType;
layout(location = 2) in float vSize;
layout(binding = 1) uniform RParams {
    vec2  screen;
    float time;
    float targetH;
    float fieldW;
    float fieldH;
    float heat;
} p;
layout(binding = 2) uniform sampler2D desktop;
layout(location = 0) out vec4 outColor;

void main() {
    vec2 pc = gl_PointCoord;
    vec2 d = pc * 2.0 - 1.0;
    float r2 = dot(d, d);
    if (r2 > 1.0) discard;
    if (vType > 0.5) {
        // wet trail: faint soft streak left behind a sliding drop
        float fall = 1.0 - r2;
        float a = fall * fall * vFade * 0.14;
        outColor = vec4(vec3(0.82, 0.91, 0.99) * a, a);
        return;
    }
    float r = sqrt(r2);
    // lens refraction: inverted minified view of the desktop through the drop
    vec2 uv = gl_FragCoord.xy / p.screen;
    vec2 luv = clamp(uv - d * (vSize / p.screen) * 0.62, vec2(0.001), vec2(0.999));
    vec3 bg = texture(desktop, luv).rgb;
    float rim = smoothstep(0.58, 0.90, r) * (1.0 - smoothstep(0.90, 1.0, r));
    vec2 hd = pc - vec2(0.34, 0.28);
    float spec = exp(-dot(hd, hd) * 36.0);
    vec3 col = bg * (0.94 + 0.14 * (1.0 - r))
             + vec3(0.88, 0.96, 1.0) * (rim * 0.40 + spec * 0.75);
    float body = 1.0 - smoothstep(0.88, 1.0, r);
    float a = body * vFade * 0.94;
    outColor = vec4(col * a, a);
}