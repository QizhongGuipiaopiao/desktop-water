// Toolbar world objects: faucet (emitter), sink (absorber), pipe (pump),
// box / sphere (rigid bodies reusing the Model/Body pipeline).
// GPU mirrors keep std430 declaration order identical to sph_force.comp.
#pragma once

#include "model.h"

enum ObjType { OT_FAUCET = 0, OT_SINK = 1, OT_PIPE = 2, OT_BOX = 3, OT_SPHERE = 4 };

static const int kMaxWorld = 12;      // faucet / sink / pipe slots
static const int kMaxTBodies = 7;     // toolbar box / sphere (body slot 0 = imported OBJ)
static const int kMaxBodies = 1 + kMaxTBodies;
static const int kReserve = 4096;     // parked particle reserve for faucets

struct WorldObj {
    int type = -1;                    // -1 = free slot
    bool on = true;
    M2 pos{ 0, 0 };
    M2 dir{ 0, 1 };                   // unit: faucet outflow / pipe flow
    float r = 14;                     // faucet aperture / sink radius / pipe radius
    float flow = 220;                 // faucet particles/s | sink suction | pipe accel
    float speed = 260;                // faucet initial speed
    float halfLen = 60;               // pipe half length
    float acc = 0;                    // fractional emission accumulator
};

struct TBody {
    bool used = false;
    int kind = OT_BOX;
    int mode = 0;                   // 0 dynamic, 1 static (still blocks water/bodies), 2 spin in place
    int subdiv = 2;                 // sphere surface subdivision level 1..5
    Body body;
    Model model;
};

static WorldObj g_world[kMaxWorld];
static TBody g_tb[kMaxTBodies];
static int g_selWorld = -1, g_selBody = -1;   // selected object (toolbar UI)
static bool g_selImport = false;              // imported OBJ selected (desktop drag)
static int g_armedType = -1;                 // placement mode after clicking a type
static int g_dragWorld = -1, g_dragBody = -1;
static bool g_dragImport = false;

// GPU mirror, std430 -- 4 x vec4 per object, order identical to sph_force.comp
struct ObjU {
    float posDir[4];   // xy pos, zw dir
    float prm[4];      // x type, y radius, z flow, w speed
    float prm2[4];     // x halfLen, y on, z/w pad
    float pad[4];
};
struct ObjParams { uint32_t n, emitN, reserve, pad; };

static void WorldFillU(const WorldObj& o, ObjU& u) {
    memset(&u, 0, sizeof(u));
    u.posDir[0] = o.pos.x; u.posDir[1] = o.pos.y;
    u.posDir[2] = o.dir.x; u.posDir[3] = o.dir.y;
    u.prm[0] = (float)o.type; u.prm[1] = o.r; u.prm[2] = o.flow; u.prm[3] = o.speed;
    u.prm2[0] = o.halfLen; u.prm2[1] = o.on ? 1.0f : 0.0f;
}

// default parameters per type when placed
static void WorldInit(WorldObj& o, int type, M2 at) {
    o = WorldObj();
    o.type = type;
    o.pos = at;
    if (type == OT_FAUCET) { o.r = 10; o.flow = 420; o.speed = 380; o.dir = { 0, 1 }; }
    if (type == OT_SINK)   { o.r = 46; o.flow = 900; }
    if (type == OT_PIPE)   { o.r = 22; o.flow = 900; o.halfLen = 70; o.dir = { 1, 0 }; }
}

static int WorldCount() {
    int n = 0;
    for (int i = 0; i < kMaxWorld; i++) if (g_world[i].type >= 0) n++;
    return n;
}
static int TBodyCount() {
    int n = 0;
    for (int i = 0; i < kMaxTBodies; i++) if (g_tb[i].used) n++;
    return n;
}

static int WorldAlloc(int type, M2 at) {
    for (int i = 0; i < kMaxWorld; i++)
        if (g_world[i].type < 0) { WorldInit(g_world[i], type, at); return i; }
    return -1;
}
// pipe endpoints: pos/dir/halfLen stay the GPU capsule source of truth
static M2 PipeA(const WorldObj& o) { return { o.pos.x - o.dir.x * o.halfLen, o.pos.y - o.dir.y * o.halfLen }; }
static M2 PipeB(const WorldObj& o) { return { o.pos.x + o.dir.x * o.halfLen, o.pos.y + o.dir.y * o.halfLen }; }
static void WorldSetPipe(WorldObj& o, M2 a, M2 b) {
    M2 d{ b.x - a.x, b.y - a.y };
    float L = sqrtf(d.x * d.x + d.y * d.y);
    if (L < 4.0f) { o.pos = a; o.dir = { 1, 0 }; o.halfLen = 70; return; }
    o.pos = { (a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f };
    o.dir = { d.x / L, d.y / L };
    o.halfLen = L * 0.5f < 12.0f ? 12.0f : L * 0.5f;
}
static int TBodyAlloc(int kind, M2 at) {
    for (int i = 0; i < kMaxTBodies; i++)
        if (!g_tb[i].used) {
            TBody& t = g_tb[i];
            t.used = true; t.kind = kind;
            bool ok = (kind == OT_BOX) ? MakeBoxModel(t.model) : MakeSphereModel(t.model);
            if (!ok) { t.used = false; return -1; }
            BodySpawn(t.body, at);
            t.body.density = (kind == OT_BOX) ? 0.55f : 0.85f;
            t.body.scalePx = (kind == OT_BOX) ? 80.0f : 70.0f;
            return i;
        }
    return -1;
}

// hit test for desktop drag / selection (topmost = last placed wins)
static int WorldHit(M2 p) {
    for (int i = kMaxWorld - 1; i >= 0; i--) {
        const WorldObj& o = g_world[i];
        if (o.type < 0) continue;
        float dx = p.x - o.pos.x, dy = p.y - o.pos.y;
        if (o.type == OT_PIPE) {
            float t = dx * o.dir.x + dy * o.dir.y;
            if (t < -o.halfLen || t > o.halfLen) continue;
            float qx = dx - o.dir.x * t, qy = dy - o.dir.y * t;
            if (qx * qx + qy * qy < (o.r + 6) * (o.r + 6)) return i;
        } else {
            float R = o.r + 8;
            if (dx * dx + dy * dy < R * R) return i;
        }
    }
    return -1;
}
static int TBodyHit(M2 p) {
    for (int i = kMaxTBodies - 1; i >= 0; i--) {
        const TBody& t = g_tb[i];
        if (!t.used) continue;
        float dx = p.x - t.body.pos.x, dy = p.y - t.body.pos.y;
        float R = t.model.radius * t.body.scalePx + 6;
        if (dx * dx + dy * dy < R * R) return i;
    }
    return -1;
}
