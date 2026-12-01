// frames.cpp — see frames.h.

#include <Arduino.h>
#include <math.h>
#include <string.h>
#include "frames.h"
#include "mesh.h"
#include "position.h"
#include "tools.h"
#include "../config/machine_cfg.h"
#include "../../ipc/shared_state.h"
#include "bus.h"
#include "../../ipc/core1_rpc.h"

static uint8_t selected = FRAMES_NONE;
static float   workX = 0, workY = 0, workZ[CFG_MAX_HEADS] = {0};
static bool    zSet[CFG_MAX_HEADS];   // false until a Z zero, and again on a tool change
static bool    xySet[2];              // false until set, and again on a reset
static bool    dotOn;
static float   dotLo[2], dotHi[2];

static void laserSet(bool on) {
    if (!machineCfgValid() || !machineCfg().laser.node) return;
    rpcNodeCmd(CMD_LASER, machineCfg().laser.node, on ? 1u : 0u);   // best effort
}

void framesClearWork(void) {
    if (!machineCfgValid()) return;
    framesResetWorkXY();
    for (uint8_t h = 0; h < CFG_MAX_HEADS; h++) framesUnsetWorkZ(h);
}

static uint32_t xyResets;

void framesResetWorkAxis(uint8_t k) {
    if (!machineCfgValid() || k > SLOT_Y) return;
    float o[2];
    configWorkOrigin(machineCfg(), &o[0], &o[1]);
    (k == SLOT_X ? workX : workY) = o[k];
    xySet[k] = false;
    xyResets++;
}

void framesResetWorkXY(void) {
    framesResetWorkAxis(SLOT_X);
    framesResetWorkAxis(SLOT_Y);
}

uint32_t framesWorkXYResets(void) { return xyResets; }

void framesUnsetWorkZ(uint8_t h) {
    if (h >= CFG_MAX_HEADS) return;
    workZ[h] = 0;
    zSet[h]  = false;
}

bool framesWorkZSet(uint8_t h) { return h < CFG_MAX_HEADS && zSet[h]; }

bool framesWorkSet(uint8_t k) {
    if (k <= SLOT_Y) return xySet[k];
    return k == SLOT_Z && framesWorkZSet(framesZHead());
}

void framesReset(void) {
    selected = FRAMES_NONE;
    framesClearWork();
}

static bool xyMapped(void) {
    return axesReqAt(SLOT_X) != SLOT_NONE && axesReqAt(SLOT_Y) != SLOT_NONE;
}

// True when the axes request maps X, Y and head h's Z and A (a head with no
// Z or A matches SLOT_NONE there).
static bool headMapped(uint8_t h) {
    if (!xyMapped()) return false;
    uint8_t map[4];
    configSlotMap(machineCfg(), h, SLOT_NONE, map);
    return map[SLOT_Z] == axesReqAt(SLOT_Z) && map[SLOT_A] == axesReqAt(SLOT_A);
}

// The stored selection while the axes request still carries it: a head needs
// its Z and A mapped, the anchor X and Y. Otherwise the anchor when X and Y are
// mapped and there is a laser, else none.
uint8_t framesSelected(void) {
    if (!machineCfgValid()) return FRAMES_NONE;
    const MachineCfg& c = machineCfg();
    if (selected < c.headCount && headMapped(selected)) return selected;
    return (xyMapped() && c.laser.node) ? FRAMES_ANCHOR : FRAMES_NONE;
}

bool framesSelectLaser(void) {
    if (!xyMapped()) return false;
    selected = FRAMES_ANCHOR;
    laserSet(true);
    return true;
}

void framesLaserOff(void) { laserSet(false); }

void framesDotWindow(float xlo, float xhi, float ylo, float yhi) {
    dotLo[0] = xlo; dotHi[0] = xhi;
    dotLo[1] = ylo; dotHi[1] = yhi;
    dotOn = true;
}

void framesDotWindowOff(void) { dotOn = false; }

bool framesDotWindowOn(void) { return dotOn; }

float framesDotClamp(uint8_t k, float v) {
    return dotOn && k <= SLOT_Y ? fminf(fmaxf(v, dotLo[k]), dotHi[k]) : v;
}

// The head whose node on slot k (Z or A) is `node`, or FRAMES_NONE.
static uint8_t headOwning(uint8_t k, uint8_t node) {
    if (node == SLOT_NONE || !machineCfgValid()) return FRAMES_NONE;
    const MachineCfg& c = machineCfg();
    for (uint8_t h = 0; h < c.headCount; h++) {
        const CfgNode& n = k == SLOT_Z ? c.heads[h].z.node : c.heads[h].a.node;
        if (busIncludes(n.id) && n.id == node) return h;
    }
    return FRAMES_NONE;
}

void framesOnMap(void) {
    static uint8_t lastBound = FRAMES_NONE;
    if (!machineCfgValid()) { selected = lastBound = FRAMES_NONE; return; }
    const MachineCfg& c = machineCfg();

    // The head the request binds: Z and A both its own (an absent node is
    // SLOT_NONE on both sides).
    uint8_t bound = FRAMES_NONE;
    for (uint8_t h = 0; h < c.headCount && bound == FRAMES_NONE; h++)
        if (headMapped(h)) bound = h;
    const bool switched = bound != lastBound;
    lastBound = bound;

    // A map that leaves the head as it was keeps a laser selection: the laser
    // has no slot. A head switch selects that head and turns the laser off.
    if (!switched && selected == FRAMES_ANCHOR && c.laser.node) return;
    if (bound != FRAMES_NONE) {
        if (switched || selected != bound) laserSet(false);
        selected = bound;
    } else {
        selected = c.laser.node ? FRAMES_ANCHOR : FRAMES_NONE;
    }
}

void framesSelectHead(uint8_t h) {
    if (!machineCfgValid() || h >= machineCfg().headCount || !headMapped(h)) return;
    if (selected != h) laserSet(false);
    selected = h;
}

bool framesTipOffset(float* dx, float* dy, uint8_t head, uint8_t tool) {
    const uint8_t sel = head != FRAMES_NONE ? head : framesSelected();
    if (sel == FRAMES_NONE) return false;
    if (sel == FRAMES_ANCHOR) { *dx = 0; *dy = 0; return true; }
    const MachineCfg& c = machineCfg();
    const CfgHead& h = c.heads[sel];
    const CfgTool* t = configTool(c, tool != FRAMES_MOUNTED ? tool : toolsMounted(sel));
    *dx = h.xOffset + (t ? t->toolOffset.xOffset : 0);
    *dy = h.yOffset + (t ? t->toolOffset.yOffset : 0);
    return true;
}

void framesBlade(float* d, float* aOffsetDeg, uint8_t head, uint8_t tool) {
    *d = 0;
    *aOffsetDeg = 0;
    const uint8_t sel = head != FRAMES_NONE ? head : framesSelected();
    if (sel >= machineCfg().headCount) return;
    if (const CfgTool* t = configTool(machineCfg(), tool != FRAMES_MOUNTED ? tool : toolsMounted(sel))) {
        *d = t->offsetMm;
        *aOffsetDeg = t->aOffsetDeg;
    }
}

bool framesTipMPos(float* x, float* y) {
    if (!framesMPos(SLOT_X, x) || !framesMPos(SLOT_Y, y)) return false;
    PlannerBlade b;
    float a;
    framesBlade(&b.d, &b.aOffsetDeg);
    if (b.d == 0 || !framesMPos(SLOT_A, &a)) return true;
    const planner::Vec2 lead = bladeLead(b, a);
    *x -= lead.x;
    *y -= lead.y;
    return true;
}

bool framesTipRange(uint8_t k, float* lo, float* hi, float mesh) {
    const CfgAxis* a = framesAxis(k);
    if (!a || !configAxisRange(*a, lo, hi)) return false;
    if (k == SLOT_Z) {
        const uint8_t h = framesZHead();
        if (framesWorkZSet(h)) *lo = fmaxf(*lo, workZ[h] - machineCfg().maxOvercut + mesh);
    }
    if (k > SLOT_Y) return true;
    float d, off;
    framesBlade(&d, &off);
    *lo += d;
    *hi -= d;
    if (dotOn) {
        *lo = fmaxf(*lo, dotLo[k]);
        *hi = fminf(*hi, dotHi[k]);
    }
    return true;
}

uint8_t framesZHead(void) { return headOwning(SLOT_Z, axisNode(SLOT_Z)); }

const CfgAxis* framesAxis(uint8_t k) {
    if (!machineCfgValid()) return nullptr;
    const MachineCfg& c = machineCfg();
    if (k == SLOT_X) return &c.x;
    if (k == SLOT_Y) return &c.y;
    const uint8_t h = headOwning(k, axisNode(k));
    if (h == FRAMES_NONE) return nullptr;
    return k == SLOT_Z ? &c.heads[h].z : &c.heads[h].a;
}

bool framesMPos(uint8_t k, float* out) {
    const CfgAxis* a = framesAxis(k);
    if (!a) return false;
    const float u = (float)machinePos[k] / a->stepsPerUnit;
    *out = (a->invertDir ? -u : u) + 0.0f;   // no -0

    return true;
}

float framesWork(uint8_t k) {
    if (k == SLOT_X) return workX;
    if (k == SLOT_Y) return workY;
    const uint8_t h = framesZHead();
    return (k == SLOT_Z && h != FRAMES_NONE) ? workZ[h] : 0;
}

bool framesSetWork(uint8_t k, float v) {
    if (k == SLOT_X) { workX = v; xySet[k] = true; return true; }
    if (k == SLOT_Y) { workY = v; xySet[k] = true; return true; }
    const uint8_t h = framesZHead();
    if (k != SLOT_Z || h == FRAMES_NONE) return false;
    workZ[h] = v;
    zSet[h]  = true;
    return true;
}

bool framesWPos(uint8_t k, float* out) {
    float m;
    if (!framesMPos(k, &m)) return false;
    if (k == SLOT_A) {
        // The edge heading: the mounted tool's offset from unlock (machine 0).
        const uint8_t sel = framesSelected();
        if (sel < machineCfg().headCount) {
            const CfgTool* t = configTool(machineCfg(), toolsMounted(sel));
            if (t) m += t->aOffsetDeg;
        }
        const float f = fmodf(fmodf(m, 360.0f) + 360.0f, 360.0f);
        *out = f > 180.0f ? f - 360.0f : f;
        return true;
    }
    float dx = 0, dy = 0, tx, ty;
    if (k != SLOT_Z && !framesTipOffset(&dx, &dy)) return false;
    if (k != SLOT_Z && framesTipMPos(&tx, &ty)) m = k == SLOT_X ? tx : ty;
    if (k == SLOT_Z && !framesWorkZSet(framesZHead())) return false;
    if (k == SLOT_Z) m -= framesMeshOffset();
    *out = m + (k == SLOT_X ? dx : k == SLOT_Y ? dy : 0) - framesWork(k);
    return true;
}

float framesMeshOffset(void) {
    float x, y, dx, dy;
    if (!framesTipOffset(&dx, &dy) || !framesTipMPos(&x, &y)) return 0;
    return meshOffsetAt(x + dx, y + dy);
}

const char* framesToMachine(float wx, float wy, float* mx, float* my) {
    float dx, dy;
    if (!framesTipOffset(&dx, &dy)) return "no_head";
    *mx = wx + workX - dx;
    *my = wy + workY - dy;
    return nullptr;
}

const char* framesWorkToMachine(uint8_t k, float w, float from, float* m) {
    if (k == SLOT_Z) {
        const uint8_t h = framesZHead();
        if (h == FRAMES_NONE)    return "no_head";
        if (!framesWorkZSet(h))  return "no_work";
        *m = w + framesWork(SLOT_Z) + framesMeshOffset();
        return nullptr;
    }
    // A: machine = heading − the tool's aOffsetDeg, one turn of which. A
    // cabled tool takes the turn within aMaxDeg of machine 0, else the nearest.
    const uint8_t sel = framesSelected();
    if (sel >= machineCfg().headCount) return "no_head";
    const CfgTool* t = configTool(machineCfg(), toolsMounted(sel));
    const float base = w - (t ? t->aOffsetDeg : 0.0f);
    float best = base + 360.0f * roundf((from - base) / 360.0f);
    if (t && t->aMaxDeg > 0) {
        bool found = false;
        for (float c = base + 360.0f * ceilf((-t->aMaxDeg - base) / 360.0f);
             c <= t->aMaxDeg; c += 360.0f) {
            if (!found || fabsf(c - from) < fabsf(best - from)) best = c;
            found = true;
        }
        if (!found) return "too_far";
    }
    *m = best + 0.0f;   // no -0
    return nullptr;
}

const char* framesNamed(const char* name, float* mx, float* my) {
    const MachineCfg& c = machineCfg();
    if (strcmp(name, "park") == 0) {
        *mx = c.positions.hasPark ? c.positions.park.x : configParkPos(c.x);
        *my = c.positions.hasPark ? c.positions.park.y : configParkPos(c.y);
        return nullptr;
    }
    if (strcmp(name, "load") == 0) {
        if (!c.positions.hasLoad) return "no_position";
        *mx = c.positions.load.x;
        *my = c.positions.load.y;
        return nullptr;
    }
    if (strcmp(name, "mount") == 0) {
        if (!c.positions.hasMount) return "no_position";
        *mx = c.positions.mount.x;
        *my = c.positions.mount.y;
        return nullptr;
    }
    if (strcmp(name, "probe") == 0) {
        const uint8_t sel = framesSelected();
        if (sel >= c.headCount) return "no_head";
        const CfgTool* t = configTool(c, toolsMounted(sel));
        if (!t) return "no_tool";
        const CfgHead& h = c.heads[sel];
        if (!h.hasProbeSwitch) return "no_position";
        *mx = h.probeSwitch.x - h.xOffset - t->toolOffset.xOffset;
        *my = h.probeSwitch.y - h.yOffset - t->toolOffset.yOffset;
        return nullptr;
    }
    return "usage";
}

const char* framesCheckNode(uint8_t node, int32_t machineSteps) {
    if (!machineCfgValid()) return nullptr;
    const MachineCfg& c = machineCfg();
    const CfgAxis* found = nullptr;
    if (c.x.node.id == node) found = &c.x;
    if (c.y.node.id == node) found = &c.y;
    for (uint8_t h = 0; h < c.headCount; h++) {
        if (c.heads[h].z.node.id == node) found = &c.heads[h].z;
        if (c.heads[h].a.node.id == node) found = &c.heads[h].a;
    }
    float lo, hi;
    if (!found || !found->softLimits || !configAxisRange(*found, &lo, &hi)) return nullptr;
    const float u = (float)machineSteps / found->stepsPerUnit;
    const float m = found->invertDir ? -u : u;
    return (m < lo || m > hi) ? "soft_limit" : nullptr;
}

const char* framesCheckMove(uint8_t k, float from, float to, float* left, float off) {
    static const char* const kWhy[3] = { "soft_limit x", "soft_limit y", "soft_limit z" };
    if (k > SLOT_Z) return nullptr;
    const CfgAxis* a = framesAxis(k);
    float lo, hi;
    if (!a || !a->softLimits || !(axes_homed & (1u << k)) || !framesTipRange(k, &lo, &hi, off))
        return nullptr;
    if (to >= lo && to <= hi) return nullptr;
    // Outside already (a blade mounted near the edge): it may hold or head in.
    if ((to < lo && to >= from) || (to > hi && to <= from)) return nullptr;
    *left = fmaxf(0.0f, to > from ? hi - from : from - lo);
    return kWhy[k];
}

const char* framesCheckXY(float mx, float my) {
    if (!machineCfgValid()) return nullptr;
    const MachineCfg& c = machineCfg();
    const CfgAxis* axes[2] = { &c.x, &c.y };
    const float v[2] = { mx, my };
    static const char* const kWhy[2] = { "soft_limit x", "soft_limit y" };
    for (uint8_t k = 0; k < 2; k++) {
        float lo, hi;
        if (!axes[k]->softLimits || !(axes_homed & (1u << k))) continue;
        if (framesTipRange(k, &lo, &hi) && (v[k] < lo || v[k] > hi)) return kWhy[k];
    }
    return nullptr;
}
