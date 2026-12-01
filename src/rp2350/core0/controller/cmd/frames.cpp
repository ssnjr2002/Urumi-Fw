// frames.cpp — `select` and the work offset commands
// (docs/plans/coordinate-system.md). All from IDLE, PAUSED or ALARM;
// `select`, `wzero` and `wclear` also from JOB.TOOL_WAIT.
//
//   select <head>|anchor     the controlled point; a head binds its Z and A
//   wzero [x] [y] [z|z_switch]  work offset = the selected tip here (bare: all);
//                            Z with the tip on the bed, or on its switch;
//                            refused on an axis already set
//   wset <axis> <v> …        work offset in machine units
//   wclear [x] [y] [z]       XY back to the work area's min corner, Z (the
//                            selected head's) unset (bare: all)
//   mesh on|off              the bed mesh, from the next ring start

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>
#include "table.h"
#include "../../cmd/gate.h"
#include "../../config/machine_cfg.h"
#include "../../ops/axes_map.h"
#include "../../ops/frames.h"
#include "../../ops/mesh.h"
#include "../../ops/position.h"
#include "../../ops/machine.h"
#include "../../../ipc/shared_state.h"

// Axis letter to slot (x, y, z), or SLOT_NONE.
static uint8_t axisSlot(const char* w, size_t len) {
    if (len != 1) return SLOT_NONE;
    switch (w[0]) {
        case 'x': return SLOT_X;
        case 'y': return SLOT_Y;
        case 'z': return SLOT_Z;
    }
    return SLOT_NONE;
}

// The next space-separated word of *p, advancing past it; its length in *len.
static const char* word(const char** p, size_t* len) {
    while (**p == ' ') (*p)++;
    const char* w = *p;
    while (**p && **p != ' ') (*p)++;
    *len = (size_t)(*p - w);
    return w;
}

bool cmdSelect(const char* args) {
    if (machineFaults() & F_BUS) {
        Serial.println("err degraded"); return true;
    }

    const MachineCfg& c = machineCfg();
    size_t len;
    const char* p = args;
    const char* w = word(&p, &len);
    size_t rest;
    word(&p, &rest);
    if (len == 0 || rest != 0) { Serial.println("err usage"); return true; }

    const char* why;
    if (len == 6 && strncmp(w, "anchor", 6) == 0) {
        axesSelectAnchor(/*keepWrongType=*/false, &why);
    } else {
        char* end;
        const unsigned long n = strtoul(w, &end, 10);
        if (end != w + len || n >= c.headCount) { Serial.println("err usage"); return true; }
        axesSelectHead((uint8_t)n, &why);
    }
    if (why) Serial.printf("err %s\n", why);
    else     Serial.println("ok");
    return true;
}

// A job's XY is held from `place ok` on; these commands are not admitted before it.
static bool xyHeld(void) { return machineContext == CTX_JOB; }

bool cmdWzero(const char* args) {
    bool want[3] = { false, false, false };
    bool onSwitch = false;   // z_switch: the tip is on the switch, not the bed
    if (*args == '\0') {
        want[SLOT_X] = want[SLOT_Y] = true;
        want[SLOT_Z] = framesZHead() != FRAMES_NONE;
    }
    for (const char* p = args; *p; ) {
        size_t len;
        const char* w = word(&p, &len);
        if (len == 0) break;
        if (len == 8 && strncmp(w, "z_switch", 8) == 0) {
            want[SLOT_Z] = onSwitch = true;
            continue;
        }
        const uint8_t k = axisSlot(w, len);
        if (k == SLOT_NONE) { Serial.println("err usage"); return true; }
        want[k] = true;
    }
    if (xyHeld() && (want[SLOT_X] || want[SLOT_Y])) { Serial.println("err bad_state"); return true; }

    // Check every axis before setting any.
    for (uint8_t k = 0; k < 3; k++)
        if (want[k] && framesWorkSet(k)) {
            Serial.printf("err zero_already_set %c\n", "xyz"[k]); return true;
        }
    float switchZ = 0;
    if (onSwitch) {
        const uint8_t h = framesZHead();
        if (h == FRAMES_NONE) { Serial.println("err no_head"); return true; }
        const CfgHead& hd = machineCfg().heads[h];
        if (!hd.probeSwitch.hasZ) { Serial.println("err no_switch_height"); return true; }
        switchZ = hd.probeSwitch.z;
    }
    float tip[3];
    float dx = 0, dy = 0;
    if ((want[SLOT_X] || want[SLOT_Y]) &&
        (!framesTipOffset(&dx, &dy) || !framesTipMPos(&tip[SLOT_X], &tip[SLOT_Y]))) {
        Serial.println("err no_head"); return true;
    }
    for (uint8_t k = 0; k < 3; k++) {
        if (!want[k]) continue;
        if (!(axes_homed & (1u << k))) { Serial.printf("err not_homed %c\n", "xyz"[k]); return true; }
        if (k == SLOT_Z && !framesMPos(k, &tip[k])) { Serial.println("err no_head"); return true; }
        tip[k] += k == SLOT_X ? dx : k == SLOT_Y ? dy : 0;
    }
    // XY first: the mesh's offset is relative to the new work origin. Z is
    // stored flat, so a Z zeroed away from the origin is not corrected twice.
    for (uint8_t k = 0; k < 2; k++)
        if (want[k]) framesSetWork(k, tip[k]);
    if (want[SLOT_Z]) framesSetWork(SLOT_Z, tip[SLOT_Z] - framesMeshOffset() - switchZ);
    Serial.println("ok");
    return true;
}

bool cmdWset(const char* args) {
    uint8_t ks[3];
    float vs[3];
    uint8_t n = 0;
    for (const char* p = args; *p; ) {
        size_t len;
        const char* w = word(&p, &len);
        if (len == 0) break;
        const uint8_t k = axisSlot(w, len);
        char* end;
        while (*p == ' ') p++;
        const float v = strtof(p, &end);
        if (k == SLOT_NONE || end == p || n == 3) { Serial.println("err usage"); return true; }
        p = end;
        ks[n] = k;
        vs[n++] = v;
    }
    if (n == 0) { Serial.println("err usage"); return true; }
    for (uint8_t i = 0; i < n; i++)
        if (xyHeld() && ks[i] != SLOT_Z) { Serial.println("err bad_state"); return true; }
    for (uint8_t i = 0; i < n; i++)
        if (ks[i] == SLOT_Z && framesZHead() == FRAMES_NONE) { Serial.println("err no_head"); return true; }
    for (uint8_t i = 0; i < n; i++) framesSetWork(ks[i], vs[i]);
    Serial.println("ok");
    return true;
}

bool cmdWclear(const char* args) {
    bool want[3] = { false, false, false };
    if (*args == '\0') {
        want[SLOT_X] = want[SLOT_Y] = true;
        want[SLOT_Z] = framesZHead() != FRAMES_NONE;
    }
    for (const char* p = args; *p; ) {
        size_t len;
        const char* w = word(&p, &len);
        if (len == 0) break;
        const uint8_t k = axisSlot(w, len);
        if (k == SLOT_NONE) { Serial.println("err usage"); return true; }
        want[k] = true;
    }
    if (xyHeld() && (want[SLOT_X] || want[SLOT_Y])) { Serial.println("err bad_state"); return true; }
    const uint8_t h = framesZHead();
    if (want[SLOT_Z] && h == FRAMES_NONE) { Serial.println("err no_head"); return true; }
    for (uint8_t k = 0; k < 2; k++)
        if (want[k]) framesResetWorkAxis(k);
    if (want[SLOT_Z]) framesUnsetWorkZ(h);
    Serial.println("ok");
    return true;
}

bool cmdMesh(const char* args) {
    const bool on = strcmp(args, "on") == 0;
    if (!on && strcmp(args, "off") != 0) { Serial.println("err usage"); return true; }
    meshEnable(on);
    Serial.println("ok");
    return true;
}
