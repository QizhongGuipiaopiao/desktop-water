// OBJ model import + 2D rigid body that interacts with the SPH water.
//   parse .obj (v / f with v/vt/vn, negative indices, polygon fan triangulation)
//   fixed 3/4 view rotation -> 2D convex hull = collision silhouette
//   CPU: gravity + Archimedes buoyancy (submerged hull area) + drag + righting torque
//   GPU: sph_force pushes particles out of the hull (displacement / splash)
//   render: painter-sorted flat-shaded triangles into the layered overlay bitmap
#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include <map>
#include <algorithm>

struct M2 { float x, y; };
struct M3 { float x, y, z; };
struct MTri { int a, b, c; M3 n; int face; };

static const int kMaxHull = 64;

struct Model {
    bool loaded = false;
    std::wstring path, name;
    std::vector<M3> v;        // view space, hull centroid at origin, max bbox dim = 1
    std::vector<MTri> tris;
    std::vector<M2> hull;     // unit silhouette, signed area > 0
    std::vector<M2> hullN;    // outward edge normals
    float area = 0;           // unit hull area
    float inertia = 0;        // unit hull inertia about centroid, density 1
    float radius = 1;         // unit bounding radius in xy
    float col[3] = { 0.86f, 0.62f, 0.36f };
};

struct Body {
    bool active = false;
    M2 pos{ 0, 0 }, vel{ 0, 0 };
    float ang = 0, va = 0;
    float density = 0.6f;     // relative to water (1.0): <1 floats, >1 sinks
    float scalePx = 90.0f;    // model max dimension in pixels
    float subFrac = 0;        // last submerged fraction (debug / UI)
    float surfY = 1e9f;       // smoothed local water surface used for buoyancy
    float rough = 0.35f;      // 0 mirror .. 1 matte: specular + env reflection
    float opacity = 1.0f;     // 1 opaque .. 0 invisible
};

// GPU mirror, std140 -- keep declaration order identical to sph_force.comp
struct BodyU {
    float pos[2];             // 0
    float cosA, sinA;         // 8
    float vx, vy, va, enabled; // 16
    uint32_t nHull;           // 32
    float radius;             // 36
    float pad0, pad1;         // 40
    float hull[kMaxHull][4];  // 48: xy = local point (scaled), zw = outward normal
};

// ---------------------------------------------------------------------------
// geometry helpers
// ---------------------------------------------------------------------------
static float M2Cross(const M2& o, const M2& a, const M2& b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

static std::vector<M2> ConvexHull2D(std::vector<M2> p) {
    std::sort(p.begin(), p.end(), [](const M2& a, const M2& b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    p.erase(std::unique(p.begin(), p.end(), [](const M2& a, const M2& b) {
        return fabsf(a.x - b.x) < 1e-6f && fabsf(a.y - b.y) < 1e-6f;
    }), p.end());
    int n = (int)p.size();
    if (n < 3) return p;
    std::vector<M2> h(2 * n);
    int k = 0;
    for (int i = 0; i < n; i++) {
        while (k >= 2 && M2Cross(h[k - 2], h[k - 1], p[i]) <= 0) k--;
        h[k++] = p[i];
    }
    for (int i = n - 2, t = k + 1; i >= 0; i--) {
        while (k >= t && M2Cross(h[k - 2], h[k - 1], p[i]) <= 0) k--;
        h[k++] = p[i];
    }
    h.resize(k - 1);
    return h;
}

// signed area (positive for our hull order) + area centroid
static float PolyAreaCentroid(const std::vector<M2>& p, M2& c) {
    float a = 0, cx = 0, cy = 0;
    int n = (int)p.size();
    for (int i = 0; i < n; i++) {
        const M2& q = p[(i + 1) % n];
        float cr = p[i].x * q.y - q.x * p[i].y;
        a += cr;
        cx += (p[i].x + q.x) * cr;
        cy += (p[i].y + q.y) * cr;
    }
    a *= 0.5f;
    if (fabsf(a) < 1e-9f) { c = { 0, 0 }; return 0; }
    c = { cx / (6 * a), cy / (6 * a) };
    return a;
}

static float PolyInertia(const std::vector<M2>& p, const M2& c) {
    float s = 0;
    int n = (int)p.size();
    for (int i = 0; i < n; i++) {
        M2 a{ p[i].x - c.x, p[i].y - c.y };
        M2 b{ p[(i + 1) % n].x - c.x, p[(i + 1) % n].y - c.y };
        float cr = a.x * b.y - b.x * a.y;
        s += cr * (a.x * a.x + a.y * a.y + a.x * b.x + a.y * b.y + b.x * b.x + b.y * b.y);
    }
    return fabsf(s) / 12.0f;
}

// local water surface height near x, measured from the particle column:
// topmost bin holding a continuous sheet of water (sparse droplets don't count)
static float WaterSurfaceAt(const float* pv, int pn, float x, float halfW, float H) {
    const int NB = 60;
    int cnt[NB] = { 0 };
    int nearN = 0;
    for (int i = 0; i < pn; i++) {
        float px = pv[i * 4], py = pv[i * 4 + 1];
        if (px < -500.0f || fabsf(px - x) > halfW || py < 0 || py > H) continue;
        nearN++;
        int b = (int)(py / H * NB); if (b >= NB) b = NB - 1;
        cnt[b]++;
    }
    if (nearN < 10) return H + 1000.0f;   // no meaningful water here -> no buoyancy
    for (int b = 0; b < NB; b++)
        if (cnt[b] >= 5 && (b + 1 >= NB || cnt[b + 1] >= 3))
            return (float)b / NB * H;
    return H + 1000.0f;
}

// Sutherland-Hodgman clip against the half plane y >= waterY (the wet part)
static float ClipSubmerged(const std::vector<M2>& p, float waterY, std::vector<M2>& out, M2& c) {
    out.clear();
    int n = (int)p.size();
    if (n < 3) { c = { 0, 0 }; return 0; }
    for (int i = 0; i < n; i++) {
        const M2& a = p[i];
        const M2& b = p[(i + 1) % n];
        bool ia = a.y >= waterY, ib = b.y >= waterY;
        if (ia) out.push_back(a);
        if (ia != ib) {
            float t = (waterY - a.y) / (b.y - a.y);
            out.push_back({ a.x + (b.x - a.x) * t, waterY });
        }
    }
    if (out.size() < 3) { out.clear(); c = { 0, 0 }; return 0; }
    float a = PolyAreaCentroid(out, c);
    return fabsf(a);
}

// ---------------------------------------------------------------------------
// OBJ / MTL loading
// ---------------------------------------------------------------------------
static bool ReadMtlDiffuse(const std::wstring& objPath, const std::string& mtlFile,
                           const std::string& want, float c[3]) {
    size_t slash = objPath.find_last_of(L"\\/");
    std::wstring dir = (slash == std::wstring::npos) ? L"" : objPath.substr(0, slash + 1);
    std::wstring full = dir + std::wstring(mtlFile.begin(), mtlFile.end());
    FILE* f = nullptr;
    if (_wfopen_s(&f, full.c_str(), L"rb") != 0 || !f) return false;
    char line[1024];
    bool inWant = want.empty(), found = false;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "newmtl", 6) == 0) {
            char nm[128] = { 0 };
            sscanf_s(line + 6, " %127s", nm, (unsigned)sizeof(nm));
            inWant = (want == nm);
        } else if (inWant && strncmp(line, "Kd", 2) == 0 &&
                   (line[2] == ' ' || line[2] == '\t')) {
            float r, g, b;
            if (sscanf_s(line + 2, " %f %f %f", &r, &g, &b) == 3) {
                c[0] = r; c[1] = g; c[2] = b;
                found = true;
                break;
            }
        }
    }
    fclose(f);
    return found;
}

// geometry pipeline shared by OBJ import and procedural solids
static bool BuildModelFromRaw(const std::vector<M3>& raw, const std::vector<MTri>& tris,
                              const wchar_t* path, Model& out) {
    if (raw.size() < 3 || tris.empty()) return false;

    // center on the raw bounding box
    M3 lo = raw[0], hi = raw[0];
    for (const M3& p : raw) {
        lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y); lo.z = std::min(lo.z, p.z);
        hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y); hi.z = std::max(hi.z, p.z);
    }
    M3 ctr{ (lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f };

    // fixed 3/4 view: tilt about X then Y, so the silhouette reads as a solid
    const float ax = -0.42f, ay = 0.62f;
    float cx = cosf(ax), sx = sinf(ax), cy = cosf(ay), sy = sinf(ay);
    std::vector<M3> view(raw.size());
    for (size_t i = 0; i < raw.size(); i++) {
        float x = raw[i].x - ctr.x, y = raw[i].y - ctr.y, z = raw[i].z - ctr.z;
        float y1 = y * cx - z * sx, z1 = y * sx + z * cx;
        view[i] = { x * cy + z1 * sy, y1, -x * sy + z1 * cy };
    }

    std::vector<M2> proj(view.size());
    for (size_t i = 0; i < view.size(); i++) proj[i] = { view[i].x, view[i].y };
    std::vector<M2> hull = ConvexHull2D(proj);
    if (hull.size() < 3 || hull.size() > kMaxHull) return false;
    M2 hc;
    float harea = PolyAreaCentroid(hull, hc);
    if (harea <= 1e-8f) return false;

    float dimx = hi.x - lo.x, dimy = hi.y - lo.y;
    float maxDim = std::max(dimx, dimy);
    if (maxDim < 1e-6f) return false;
    float s = 1.0f / maxDim;

    out = Model();
    out.loaded = true;
    out.path = path;
    const wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* slash2 = wcsrchr(path, L'/');
    if (slash2 && (!slash || slash2 > slash)) slash = slash2;
    out.name = slash ? slash + 1 : path;
    out.v.resize(view.size());
    for (size_t i = 0; i < view.size(); i++)
        out.v[i] = { (view[i].x - hc.x) * s, (view[i].y - hc.y) * s, view[i].z * s };
    out.tris = tris;
    out.hull.resize(hull.size());
    out.hullN.resize(hull.size());
    for (size_t i = 0; i < hull.size(); i++) {
        out.hull[i] = { (hull[i].x - hc.x) * s, (hull[i].y - hc.y) * s };
        const M2& a = hull[i];
        const M2& b = hull[(i + 1) % hull.size()];
        float dx = b.x - a.x, dy = b.y - a.y;
        float L = sqrtf(dx * dx + dy * dy);
        if (L < 1e-9f) L = 1e-9f;
        out.hullN[i] = { dy / L, -dx / L };   // outward for signed-area > 0 order
    }
    out.area = harea * s * s;
    out.inertia = PolyInertia(hull, hc) * s * s * s * s;
    out.radius = 0;
    for (const M3& p : out.v) out.radius = std::max(out.radius, sqrtf(p.x * p.x + p.y * p.y));
    out.radius += 0.02f;

    // face normals in view space, flipped outward for closed solids
    std::vector<M3> fnorms;
    for (MTri& t : out.tris) {
        const M3& a = out.v[t.a]; const M3& b = out.v[t.b]; const M3& c = out.v[t.c];
        M3 u{ b.x - a.x, b.y - a.y, b.z - a.z }, w{ c.x - a.x, c.y - a.y, c.z - a.z };
        M3 n{ u.y * w.z - u.z * w.y, u.z * w.x - u.x * w.z, u.x * w.y - u.y * w.x };
        float L = sqrtf(n.x * n.x + n.y * n.y + n.z * n.z);
        if (L < 1e-9f) { t.n = { 0, 0, 1 }; continue; }
        n.x /= L; n.y /= L; n.z /= L;
        M3 fc{ (a.x + b.x + c.x) / 3, (a.y + b.y + c.y) / 3, (a.z + b.z + c.z) / 3 };
        if (n.x * fc.x + n.y * fc.y + n.z * fc.z < 0) { n.x = -n.x; n.y = -n.y; n.z = -n.z; }
        t.n = n;
        int fid = -1;
        for (size_t j = 0; j < fnorms.size(); j++)
            if (fnorms[j].x * n.x + fnorms[j].y * n.y + fnorms[j].z * n.z > 0.9999f) { fid = (int)j; break; }
        if (fid < 0) { fnorms.push_back(n); fid = (int)fnorms.size() - 1; }
        t.face = fid;
    }
    return true;
}

static bool LoadObjModel(const wchar_t* path, Model& out) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return false;
    std::vector<M3> raw;
    std::vector<MTri> tris;
    std::string mtlFile, useMtl;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == 'v' && (line[1] == ' ' || line[1] == '\t')) {
            float x, y, z;
            if (sscanf_s(line + 1, " %f %f %f", &x, &y, &z) == 3) raw.push_back({ x, y, z });
        } else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t')) {
            int idx[128], n = 0;
            char* ctx = nullptr;
            char* tok = strtok_s(line + 2, " \t\r\n", &ctx);
            while (tok && n < 128) {
                int vi = atoi(tok);
                if (vi < 0) vi = (int)raw.size() + vi + 1;
                if (vi >= 1 && vi <= (int)raw.size()) idx[n++] = vi - 1;
                tok = strtok_s(nullptr, " \t\r\n", &ctx);
            }
            for (int i = 1; i + 1 < n; i++) tris.push_back({ idx[0], idx[i], idx[i + 1], { 0, 0, 0 }, 0 });
        } else if (strncmp(line, "mtllib", 6) == 0) {
            char nm[256] = { 0 };
            sscanf_s(line + 6, " %255s", nm, (unsigned)sizeof(nm));
            mtlFile = nm;
        } else if (strncmp(line, "usemtl", 6) == 0) {
            char nm[128] = { 0 };
            sscanf_s(line + 6, " %127s", nm, (unsigned)sizeof(nm));
            useMtl = nm;
        }
    }
    fclose(f);
    if (!BuildModelFromRaw(raw, tris, path, out)) return false;
    if (!mtlFile.empty()) ReadMtlDiffuse(out.path, mtlFile, useMtl, out.col);
    for (int i = 0; i < 3; i++) out.col[i] = std::min(std::max(out.col[i], 0.0f), 1.0f);
    return true;
}

// procedural solids for the toolbar (same view / hull / physics pipeline)
static bool MakeBoxModel(Model& out) {
    std::vector<M3> raw = { {1,1,-1},{1,-1,-1},{1,1,1},{1,-1,1},
                            {-1,1,-1},{-1,-1,-1},{-1,1,1},{-1,-1,1} };
    std::vector<MTri> tris;
    auto quad = [&](int a, int b, int c, int d) {
        tris.push_back({ a, b, c, { 0, 0, 0 }, 0 });
        tris.push_back({ a, c, d, { 0, 0, 0 }, 0 });
    };
    quad(0, 4, 6, 2); quad(3, 2, 6, 7); quad(7, 6, 4, 5);
    quad(5, 1, 3, 7); quad(1, 0, 2, 3); quad(5, 4, 0, 1);
    if (!BuildModelFromRaw(raw, tris, L"box", out)) return false;
    out.col[0] = 0.72f; out.col[1] = 0.76f; out.col[2] = 0.82f;
    return true;
}

static bool MakeSphereModel(Model& out, int level = 2) {
    const int R = 3 + level * 2, S = 6 + level * 4;
    const float PI = 3.14159265f;
    std::vector<M3> raw;
    std::vector<MTri> tris;
    raw.push_back({ 0, 1, 0 });
    for (int i = 1; i < R; i++) {
        float ph = PI * i / R;
        for (int j = 0; j < S; j++) {
            float th = 2 * PI * j / S;
            raw.push_back({ sinf(ph) * cosf(th), cosf(ph), sinf(ph) * sinf(th) });
        }
    }
    raw.push_back({ 0, -1, 0 });
    int bot = (int)raw.size() - 1;
    for (int j = 0; j < S; j++) tris.push_back({ 0, 1 + j, 1 + (j + 1) % S, { 0, 0, 0 }, 0 });
    for (int i = 0; i < R - 2; i++)
        for (int j = 0; j < S; j++) {
            int a = 1 + i * S + j, b = 1 + i * S + (j + 1) % S;
            int c = 1 + (i + 1) * S + (j + 1) % S, d = 1 + (i + 1) * S + j;
            tris.push_back({ a, b, c, { 0, 0, 0 }, 0 });
            tris.push_back({ a, c, d, { 0, 0, 0 }, 0 });
        }
    for (int j = 0; j < S; j++)
        tris.push_back({ bot, 1 + (R - 2) * S + (j + 1) % S, 1 + (R - 2) * S + j, { 0, 0, 0 }, 0 });
    if (!BuildModelFromRaw(raw, tris, L"sphere", out)) return false;
    out.col[0] = 0.88f; out.col[1] = 0.62f; out.col[2] = 0.30f;
    return true;
}

// ---------------------------------------------------------------------------
// rigid body stepping
// ---------------------------------------------------------------------------
static void BodySpawn(Body& b, M2 at) {
    b.active = true;
    b.pos = at;
    b.vel = { 0, 40.0f };
    b.ang = 0.20f;
    b.va = 0.9f;
    b.subFrac = 0;
    b.surfY = 1e9f;
}

static void BodyFillU(const Body& b, const Model& m, BodyU& u) {
    memset(&u, 0, sizeof(u));
    if (!b.active || !m.loaded) return;
    float sc = b.scalePx, ca = cosf(b.ang), sa = sinf(b.ang);
    u.pos[0] = b.pos.x; u.pos[1] = b.pos.y;
    u.cosA = ca; u.sinA = sa;
    u.vx = b.vel.x; u.vy = b.vel.y; u.va = b.va; u.enabled = 1.0f;
    u.nHull = (uint32_t)m.hull.size();
    u.radius = m.radius * sc + 4.0f;
    for (size_t i = 0; i < m.hull.size() && i < kMaxHull; i++) {
        u.hull[i][0] = m.hull[i].x * sc;
        u.hull[i][1] = m.hull[i].y * sc;
        u.hull[i][2] = m.hullN[i].x;
        u.hull[i][3] = m.hullN[i].y;
    }
}

static void BodyHullWorld(const Body& b, const Model& m, std::vector<M2>& w) {
    float sc = b.scalePx, ca = cosf(b.ang), sa = sinf(b.ang);
    w.resize(m.hull.size());
    for (size_t i = 0; i < m.hull.size(); i++) {
        float x = m.hull[i].x * sc, y = m.hull[i].y * sc;
        w[i] = { b.pos.x + x * ca - y * sa, b.pos.y + x * sa + y * ca };
    }
}

static void BodyStep(Body& b, const Model& m, float dt, float W, float H, float waterY,
                     const float* pv, int pn) {
    if (!b.active || !m.loaded) return;
    const float G = 1500.0f;               // same gravity as the fluid
    float sc = b.scalePx, ca = cosf(b.ang), sa = sinf(b.ang);
    float area = m.area * sc * sc;
    float mass = b.density * area;
    float inertia = b.density * m.inertia * sc * sc * sc * sc;
    if (mass < 1e-4f || inertia < 1e-4f) return;
    float invI = 1.0f / inertia;

    std::vector<M2> world, sub;
    BodyHullWorld(b, m, world);
    // buoyancy follows the actual local water surface measured from particles,
    // not the nominal fill level -- otherwise bodies hover where water used to be
    float wy = waterY;
    if (pv && pn > 0) {
        float meas = WaterSurfaceAt(pv, pn, b.pos.x, m.radius * sc + 12.0f, H);
        if (b.surfY > H + 500.0f) b.surfY = meas;
        else { float k = dt * 10.0f; if (k > 1.0f) k = 1.0f; b.surfY += (meas - b.surfY) * k; }
        wy = b.surfY;
    }
    M2 bc;
    float subArea = ClipSubmerged(world, wy, sub, bc);
    float subFrac = std::min(std::max(subArea / area, 0.0f), 1.0f);
    b.subFrac = subFrac;
    if (subArea <= 0) bc = b.pos;

    // gravity + Archimedes: a = g * (1 - submergedFraction / density)
    float ax = 0, ay = G * (1.0f - subFrac / b.density);
    float speed = sqrtf(b.vel.x * b.vel.x + b.vel.y * b.vel.y);
    float dl = 0.15f + 2.6f * subFrac;
    float dq = 0.010f * subFrac;
    ax -= b.vel.x * (dl + dq * speed);
    ay -= b.vel.y * (dl + dq * speed);

    // buoyancy acts at the wet centroid -> righting torque about the centre of mass
    float Fb = G * subArea;
    float aa = -(bc.x - b.pos.x) * Fb * invI;
    aa -= b.va * (0.6f + 4.5f * subFrac);

    // two-way coupling: particles the GPU is about to eject push back on the body
    if (pv && subFrac > 0.0f) {
        float rad = m.radius * sc + 6.0f, rad2 = rad * rad;
        float jm = 16.0f * 0.5f;            // particle mass * coupling factor
        for (int i = 0; i < pn; i++) {
            float x = pv[i * 4], y = pv[i * 4 + 1];
            if (x < -500.0f) continue;
            float dx = x - b.pos.x, dy = y - b.pos.y;
            if (dx * dx + dy * dy > rad2) continue;
            float qx = dx * ca + dy * sa, qy = -dx * sa + dy * ca;
            float maxS = -1e9f;
            int bi = -1;
            for (size_t k = 0; k < m.hull.size(); k++) {
                float d = (qx - m.hull[k].x * sc) * m.hullN[k].x +
                          (qy - m.hull[k].y * sc) * m.hullN[k].y;
                if (d > maxS) { maxS = d; bi = (int)k; }
            }
            if (maxS >= 0 || bi < 0) continue;
            float nx = m.hullN[bi].x * ca - m.hullN[bi].y * sa;
            float ny = m.hullN[bi].x * sa + m.hullN[bi].y * ca;
            float bsx = b.vel.x - b.va * dy, bsy = b.vel.y + b.va * dx;
            float rel = (pv[i * 4 + 2] - bsx) * nx + (pv[i * 4 + 3] - bsy) * ny;
            float dv = -rel * 1.4f + 30.0f;  // mirrors the GPU ejection
            float j = jm * dv;
            b.vel.x -= j * nx / mass;
            b.vel.y -= j * ny / mass;
            b.va -= (dx * (-j * ny) - dy * (-j * nx)) * invI;
        }
    }

    b.vel.x += ax * dt;
    b.vel.y += ay * dt;
    b.va += aa * dt;
    float vs = sqrtf(b.vel.x * b.vel.x + b.vel.y * b.vel.y);
    if (vs > 1400.0f) { b.vel.x *= 1400.0f / vs; b.vel.y *= 1400.0f / vs; }
    if (b.va > 12.0f) b.va = 12.0f;
    if (b.va < -12.0f) b.va = -12.0f;
    b.pos.x += b.vel.x * dt;
    b.pos.y += b.vel.y * dt;
    b.ang += b.va * dt;

    // screen bounds: rest on the bottom, bounce off the sides
    BodyHullWorld(b, m, world);
    float minx = 1e9f, maxx = -1e9f, maxy = -1e9f, miny = 1e9f;
    for (const M2& p : world) {
        minx = std::min(minx, p.x); maxx = std::max(maxx, p.x);
        miny = std::min(miny, p.y); maxy = std::max(maxy, p.y);
    }
    if (maxy > H - 2.0f) {
        b.pos.y -= maxy - (H - 2.0f);
        if (b.vel.y > 0) b.vel.y *= -0.22f;
        b.vel.x *= 0.90f;
        b.va *= 0.60f;
    }
    if (minx < 2.0f) { b.pos.x += 2.0f - minx; if (b.vel.x < 0) b.vel.x *= -0.3f; }
    if (maxx > W - 2.0f) { b.pos.x -= maxx - (W - 2.0f); if (b.vel.x > 0) b.vel.x *= -0.3f; }
    if (miny < -600.0f) { b.pos.y += -600.0f - miny; if (b.vel.y < 0) b.vel.y = 0; }
}

// push a dynamic body out of another solid's hull (static / spinner bodies
// keep their pose but still block everything that moves)
static void BodySeparate(Body& b, const Model& m, const Body& o, const Model& om) {
    if (!b.active || !m.loaded || !o.active || !om.loaded) return;
    std::vector<M2> w;
    BodyHullWorld(o, om, w);
    float ca = cosf(o.ang), sa = sinf(o.ang);
    float maxS = -1e9f;
    int bi = -1;
    for (size_t k = 0; k < w.size(); k++) {
        float nx = om.hullN[k].x * ca - om.hullN[k].y * sa;
        float ny = om.hullN[k].x * sa + om.hullN[k].y * ca;
        float d = (b.pos.x - w[k].x) * nx + (b.pos.y - w[k].y) * ny;
        if (d > maxS) { maxS = d; bi = (int)k; }
    }
    if (bi < 0 || maxS >= 0) return;
    float nx = om.hullN[bi].x * ca - om.hullN[bi].y * sa;
    float ny = om.hullN[bi].x * sa + om.hullN[bi].y * ca;
    float push = -maxS + 1.0f;
    b.pos.x += nx * push;
    b.pos.y += ny * push;
    float vn = b.vel.x * nx + b.vel.y * ny;
    if (vn < 0) { b.vel.x -= nx * vn * 1.2f; b.vel.y -= ny * vn * 1.2f; }
}

// ---------------------------------------------------------------------------
// drawing: opaque triangles composited into the premultiplied layered bitmap
// ---------------------------------------------------------------------------
// environment reflection map (BGRA): left half sky wallpaper, right half camera
static const unsigned char* g_envBits = nullptr;
static int g_envW = 0, g_envH = 0;
static float g_reflK = 0.0f;

static void BodyDraw(const Body& b, const Model& m, HDC dc, void* bits, int W, int H) {
    if (!b.active || !m.loaded) return;
    float shine = 1.0f - b.rough;
    const int TS = 400;
    static HDC tdc = nullptr;
    static HBITMAP tbmp = nullptr;
    static void* tbits = nullptr;
    if (!tdc) {
        tdc = CreateCompatibleDC(dc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = TS;
        bmi.bmiHeader.biHeight = -TS;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        tbmp = CreateDIBSection(tdc, &bmi, DIB_RGB_COLORS, &tbits, nullptr, 0);
        if (!tbmp) { DeleteDC(tdc); tdc = nullptr; return; }
        SelectObject(tdc, tbmp);
    }
    memset(tbits, 0, (size_t)TS * TS * 4);

    float sc = b.scalePx, ca = cosf(b.ang), sa = sinf(b.ang);
    std::vector<M3> tv(m.v.size());
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (size_t i = 0; i < m.v.size(); i++) {
        float x = m.v[i].x * sc, y = m.v[i].y * sc;
        float rx = TS * 0.5f + x * ca - y * sa;
        float ry = TS * 0.5f + x * sa + y * ca;
        tv[i] = { rx, ry, m.v[i].z * sc };
        minx = std::min(minx, rx); maxx = std::max(maxx, rx);
        miny = std::min(miny, ry); maxy = std::max(maxy, ry);
    }
    int x0 = std::max(0, (int)floorf(minx) - 2), x1 = std::min(TS, (int)ceilf(maxx) + 2);
    int y0 = std::max(0, (int)floorf(miny) - 2), y1 = std::min(TS, (int)ceilf(maxy) + 2);
    if (x1 <= x0 || y1 <= y0) return;

    // light from the upper left, slightly toward the viewer
    float lx = -0.45f, ly = -0.65f, lz = 0.62f;
    float ll = sqrtf(lx * lx + ly * ly + lz * lz);
    lx /= ll; ly /= ll; lz /= ll;
    float hx = lx, hy = ly, hz = lz + 1.0f;
    float hl = sqrtf(hx * hx + hy * hy + hz * hz);
    hx /= hl; hy /= hl; hz /= hl;

    struct Face { int id; float z; float r, g, bl; std::vector<int> tris; float nx, ny, nz; };
    std::vector<Face> fs;
    for (size_t i = 0; i < m.tris.size(); i++) {
        const MTri& t = m.tris[i];
        float nx = t.n.x * ca - t.n.y * sa;
        float ny = t.n.x * sa + t.n.y * ca;
        float nz = t.n.z;
        if (nz <= 0.0f) continue;                       // back face
        float diff = std::max(nx * lx + ny * ly + nz * lz, 0.0f);
        float sp = std::max(nx * hx + ny * hy + nz * hz, 0.0f);
        sp = powf(sp, 8.0f + 52.0f * shine) * (0.06f + 0.44f * shine);
        float k = 0.30f + 0.70f * diff;
        int gi = -1;
        for (size_t j = 0; j < fs.size(); j++) if (fs[j].id == t.face) { gi = (int)j; break; }
        if (gi < 0) { fs.push_back({ t.face, 0, 0, 0, 0, {}, nx, ny, nz }); gi = (int)fs.size() - 1; }
        Face& f = fs[gi];
        f.z += (tv[t.a].z + tv[t.b].z + tv[t.c].z) / 3.0f;
        f.r = std::min(m.col[0] * k + sp, 1.0f);
        f.g = std::min(m.col[1] * k + sp, 1.0f);
        f.bl = std::min(m.col[2] * k + sp, 1.0f);
        f.tris.push_back((int)i);
    }
    for (Face& f : fs) f.z /= (float)f.tris.size();
    // environment reflection: sample the sky/camera panorama by face normal,
    // fresnel-weighted so edge-on facets mirror more of the environment
    if (g_envBits && g_envW > 1 && g_envH > 1 && g_reflK > 0.0f) {
        for (Face& f : fs) {
            // sky wraps the top, camera sits in front (viewer side): angle in the
            // up/front plane so viewer-facing facets mirror the camera, not the bottom
            float u = 0.25f + atan2f(f.nz, -f.ny) / 3.14159265f;
            if (u >= 1.0f) u -= 1.0f; if (u < 0) u += 1.0f;
            float v = 0.5f - f.nz * 0.35f;
            if (u < 0) u = 0; if (u > 1) u = 1;
            if (v < 0) v = 0; if (v > 1) v = 1;
            int ex = (int)(u * (g_envW - 1)), ey = (int)(v * (g_envH - 1));
            const unsigned char* p = g_envBits + ((size_t)ey * g_envW + ex) * 4;
            float er = p[2] / 255.0f, eg = p[1] / 255.0f, eb = p[0] / 255.0f;
            float fr = g_reflK * (0.25f + 0.75f * (1.0f - f.nz) * (1.0f - f.nz));
            if (fr > 0.9f) fr = 0.9f;
            fr *= 0.3f + 0.7f * shine;   // rough surfaces scatter the reflection
            f.r = f.r * (1 - fr) + er * fr;
            f.g = f.g * (1 - fr) + eg * fr;
            f.bl = f.bl * (1 - fr) + eb * fr;
        }
    }
    std::sort(fs.begin(), fs.end(), [](const Face& a, const Face& b) { return a.z < b.z; });

    {
        Gdiplus::Graphics g(tdc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        // opaque silhouette base: adjacent triangle AA seams would otherwise stay
        // semi-transparent and leak the bright desktop through as white dashes
        float br0 = 0, bg0 = 0, bb0 = 0;
        for (const Face& fc : fs) { br0 += fc.r; bg0 += fc.g; bb0 += fc.bl; }
        if (!fs.empty()) { br0 /= fs.size(); bg0 /= fs.size(); bb0 /= fs.size(); }
        std::vector<Gdiplus::PointF> hp(m.hull.size());
        for (size_t i = 0; i < m.hull.size(); i++) {
            float x = m.hull[i].x * sc, y = m.hull[i].y * sc;
            hp[i] = { TS * 0.5f + x * ca - y * sa, TS * 0.5f + x * sa + y * ca };
        }
        Gdiplus::SolidBrush base(Gdiplus::Color(255, (int)(br0 * 255), (int)(bg0 * 255), (int)(bb0 * 255)));
        g.FillPolygon(&base, hp.data(), (INT)hp.size());
        for (const Face& fc : fs) {
            // coplanar triangles merged into one polygon: internal edges cancel,
            // so AA seams exist only at real face boundaries
            std::map<std::pair<int, int>, int> ec;
            for (int ti : fc.tris) {
                const MTri& t = m.tris[ti];
                ec[{t.a, t.b}]++; ec[{t.b, t.c}]++; ec[{t.c, t.a}]++;
            }
            std::map<int, int> next;
            for (const auto& kv : ec)
                if (ec.find({ kv.first.second, kv.first.first }) == ec.end())
                    next[kv.first.first] = kv.first.second;
            Gdiplus::SolidBrush br(Gdiplus::Color(255, (int)(fc.r * 255), (int)(fc.g * 255), (int)(fc.bl * 255)));
            while (!next.empty()) {
                int start = next.begin()->first, cur = start;
                std::vector<Gdiplus::PointF> pts;
                do {
                    pts.push_back({ tv[cur].x, tv[cur].y });
                    auto it = next.find(cur);
                    cur = it->second;
                    next.erase(it);
                } while (cur != start);
                g.FillPolygon(&br, pts.data(), (INT)pts.size());
            }
        }
    }

    // premultiplied "over" onto the water bitmap, clipped to the screen
    int dx = (int)lroundf(b.pos.x) - TS / 2 + x0;
    int dy = (int)lroundf(b.pos.y) - TS / 2 + y0;
    int sx = x0, sy = y0;
    int cw = x1 - x0, ch = y1 - y0;
    if (dx < 0) { sx -= dx; cw += dx; dx = 0; }
    if (dy < 0) { sy -= dy; ch += dy; dy = 0; }
    if (dx + cw > W) cw = W - dx;
    if (dy + ch > H) ch = H - dy;
    if (cw <= 0 || ch <= 0) return;
    const uint32_t* src = (const uint32_t*)tbits;
    uint32_t* dst = (uint32_t*)bits;
    float op = b.opacity;
    for (int y = 0; y < ch; y++) {
        const uint32_t* srow = src + (size_t)(sy + y) * TS + sx;
        uint32_t* drow = dst + (size_t)(dy + y) * W + dx;
        for (int x = 0; x < cw; x++) {
            uint32_t s = srow[x];
            uint32_t a = (uint32_t)((s >> 24) * op);
            if (!a) continue;
            if (a >= 255) { drow[x] = s; continue; }
            uint32_t spm = (a << 24) |
                           ((uint32_t)(((s >> 16) & 255) * op) << 16) |
                           ((uint32_t)(((s >> 8) & 255) * op) << 8) |
                           (uint32_t)((s & 255) * op);
            uint32_t d = drow[x], inv = 255 - a;
            uint32_t rb = ((spm & 0x00FF00FF) + ((d & 0x00FF00FF) * inv >> 8)) & 0x00FF00FF;
            uint32_t gg = ((spm & 0x0000FF00) + ((d & 0x0000FF00) * inv >> 8)) & 0x0000FF00;
            uint32_t da = (d >> 24) + ((a * inv) >> 8);
            if (da > 255) da = 255;
            drow[x] = rb | gg | (da << 24);
        }
    }
}