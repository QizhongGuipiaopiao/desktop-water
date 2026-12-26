#version 450
// Water shading driven by the metaball density field (particle fluid surface).
// Iso-surface extraction by vertical march; normals from field gradient.
// Refraction + chromatic aberration + fresnel mirror reflection +
// Beer-Lambert absorption + foam + meniscus. PREMULTIPLIED alpha out.
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D desktop;
layout(binding = 1) uniform sampler2D field;
layout(std430, binding = 3) readonly buffer SiteIn { vec4 s[256]; } sites;
layout(std430, binding = 4) readonly buffer CntIn { uint n; } scnt;

layout(binding = 2) uniform RParams {
    vec2  screen;
    float time;
    float targetH;
    float fieldW;
    float fieldH;
    float heat;
    float alpha;
    float refr;
    float refl;
    float tintR, tintG, tintB;
} p;

const float ISO = 0.30;

float hash(vec2 q) {
    q = fract(q * vec2(123.34, 456.21));
    q += dot(q, q + 45.32);
    return fract(q.x * q.y);
}
float vnoise(vec2 q) {
    vec2 i = floor(q), f = fract(q);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash(i), b = hash(i + vec2(1, 0));
    float c = hash(i + vec2(0, 1)), d = hash(i + vec2(1, 1));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

void main() {
    vec2 fc = gl_FragCoord.xy;
    float W = p.screen.x, H = p.screen.y;
    float px = fc.x, py = fc.y;
    float t = p.time;
    vec2 uv = fc / p.screen;

    float F = texture(field, uv).r;

    // --- bubble beads: glassy lenses at the nucleation sites (the very sites
    // that push the fluid apart), so small rising cavities stay visible ---
    // clip against the ACTUAL wavy iso-surface: a pixel may only show a bead
    // when fluid exists above it (underwater cavity), never in the air gap
    bool underSurf = F >= ISO;
    if (!underSurf && py > H - p.targetH - 10.0) {
        for (int s = 1; s <= 80; s++) {
            if (texture(field, vec2(uv.x, uv.y - float(s) * 2.0 / H)).r >= ISO) { underSurf = true; break; }
        }
    }
    float bubA = 0.0;
    vec3 bubP = vec3(0.0);
    if (underSurf && py > H - p.targetH - 10.0) {
        uint ns = min(scnt.n, 256u);
        for (uint i = 0; i < ns; i++) {
            vec4 st = sites.s[i];
            if (st.w < 0.0) continue;                    // bursting site: crown only, no bead
            vec2 d = fc - st.xy;
            float rad = st.z * 2.6 + 2.0;
            if (abs(d.x) > rad || abs(d.y) > rad) continue;
            float r = length(d);
            if (r >= rad) continue;
            float q = r / rad;                              // 0 centre .. 1 rim
            float rim = smoothstep(0.35, 0.80, q) * (1.0 - smoothstep(0.90, 1.0, q));
            vec2 n = r > 1e-3 ? d / r : vec2(0.0, -1.0);
            vec2 luv = clamp(uv - n * (1.0 - q) * 5.0 * p.refr / p.screen, vec2(0.001), vec2(0.999));
            vec3 c = texture(desktop, luv).rgb * 0.95
                   + vec3(p.tintR, p.tintG, p.tintB) * 0.05;
            float spec = pow(clamp(dot(n, normalize(vec2(-0.45, -0.85))), 0.0, 1.0), 2.0);
            c += vec3(0.85, 0.95, 1.0) * (rim * 0.8 + spec * rim * 1.2);
            float a = 0.16 + 0.85 * rim + 0.50 * spec * rim;
            // fade out at the waterline so a bead never renders above the surface
            a *= smoothstep(H - p.targetH - 1.0, H - p.targetH + 5.0, py);
            bubP += c * a * (1.0 - bubA);
            bubA += a * (1.0 - bubA);
        }
    }

    if (F < ISO) { outColor = vec4(bubP, bubA); return; }   // outside fluid: beads only

    // march up to the local iso-surface -> sub-pixel depth below surface (px)
    float depth = 160.0;
    float prevF = F;
    for (int s = 1; s <= 80; s++) {
        float f = texture(field, vec2(uv.x, uv.y - float(s) * 2.0 / H)).r;
        if (f < ISO) {
            float frac = (prevF - ISO) / max(prevF - f, 1e-5);
            depth = (float(s - 1) + clamp(frac, 0.0, 1.0)) * 2.0;
            break;
        }
        prevF = f;
    }
    float surfY = py - depth;
    float coverage = clamp(F / ISO - 1.0, 0.0, 1.0);  // soft iso edge
    coverage = clamp(coverage * 4.0, 0.0, 1.0);

    // normal sampled AT the surface point (interior field gradient is zero)
    vec2 suv = vec2(uv.x, clamp(surfY / H, 0.0, 1.0));
    vec2 e = vec2(2.0 / W, 2.0 / H);
    float gx = texture(field, suv + vec2(e.x, 0)).r - texture(field, suv - vec2(e.x, 0)).r;
    float gy = texture(field, suv + vec2(0, e.y)).r - texture(field, suv - vec2(0, e.y)).r;
    vec3 N = normalize(vec3(-gx, -gy, 0.06));
    float up = clamp(-N.y, 0.0, 1.0);   // y-down screen: out-of-fluid normal
    float grad = length(vec2(gx, gy));

    float k = clamp(depth / 22.0, 0.0, 1.0);

    // --- refraction with chromatic aberration ---
    vec2 roff = vec2(N.x * 40.0, N.y * 12.0) * k;
    roff += vec2(vnoise(vec2(px * 0.03, py * 0.05 + t * 1.1)) - 0.5,
                 vnoise(vec2(py * 0.04 - t * 0.9, px * 0.03)) - 0.5) * (3.0 + 5.0 * p.heat) * k;
    vec2 ruv = clamp(uv + roff * p.refr / p.screen, vec2(0.001), vec2(0.999));
    vec2 ca = roff * p.refr * 0.06 / p.screen;
    vec3 refr;
    refr.r = texture(desktop, clamp(ruv - ca, vec2(0.001), vec2(0.999))).r;
    refr.g = texture(desktop, ruv).g;
    refr.b = texture(desktop, clamp(ruv + ca, vec2(0.001), vec2(0.999))).b;

    // Beer-Lambert depth absorption, tint = user water color
    vec3 tint = vec3(p.tintR, p.tintG, p.tintB);
    vec3 absorb = (vec3(1.0) - tint) * 0.012 + vec3(0.002);
    vec3 trans = exp(-depth * absorb);
    vec3 body = refr * trans + tint * 0.075 * (1.0 - trans.g);

    // --- fresnel reflection: mirror desktop about the local surface ---
    float fres = (0.12 + 0.60 * pow(1.0 - up, 2.0)) * p.refl;
    fres += 0.05 * (vnoise(vec2(px * 0.02, t * 0.4)) - 0.5);
    vec2 mirUV = vec2(uv.x + N.x * 0.03, (2.0 * surfY - py) / H);
    mirUV = clamp(mirUV, vec2(0.001), vec2(0.999));
    vec3 refl = texture(desktop, mirUV).rgb * 0.5
              + texture(desktop, clamp(mirUV + vec2(0.0, 1.5 / H), vec2(0.001), vec2(0.999))).rgb * 0.5;
    refl *= vec3(0.88, 0.96, 1.0);
    vec3 col = mix(body, refl, clamp(fres, 0.0, 0.85) * k);

    // sun glints (light dir in y-down screen space)
    vec3 L = normalize(vec3(-0.35, -0.85, 0.45));
    vec3 Hv = normalize(L + vec3(0.0, 0.0, 1.0));
    float spec = pow(clamp(dot(N, Hv), 0.0, 1.0), 300.0);
    float glint = smoothstep(0.60, 0.90, vnoise(vec2(px * 0.35, t * 2.0)));
    col += vec3(1.0, 0.98, 0.92) * spec * glint * 1.4;

    // foam: tilted/breaking surface facets + shallow churn
    float foamN = vnoise(vec2(px * 0.15, t * 1.5));
    float steep = (1.0 - up) * smoothstep(0.02, 0.08, grad);
    float foam = smoothstep(0.35, 0.70, steep) * smoothstep(0.45, 0.80, foamN);
    foam += (1.0 - smoothstep(0.0, 4.0, depth)) * smoothstep(0.75 - 0.30 * p.heat, 0.95 - 0.15 * p.heat, foamN) * (0.35 + 0.45 * p.heat);
    col = mix(col, vec3(0.92, 0.97, 1.0), clamp(foam, 0.0, 1.0) * 0.7);

    // meniscus contact line
    float line = exp(-depth * depth * 0.8);
    col += vec3(0.80, 0.90, 1.0) * line * 0.18;
    col -= vec3(0.05) * exp(-pow(depth - 1.8, 2.0) * 0.6);

    float alpha = (0.93 + 0.05 * foam) * coverage * p.alpha;
    outColor = vec4(col * alpha + bubP * (1.0 - alpha), alpha + bubA * (1.0 - alpha));
}