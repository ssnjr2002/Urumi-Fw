// axis.cpp — the commands that bind, datum, energise, or step an axis.
//
// The only command file that writes the position model; the rest of the
// writers are in ops/ (the axis-map commit, homing, probe). Origin
// invalidation once scattered across one 1000-line file bred "updated one
// frame, forgot the other" bugs, so every write goes through position.h's
// named operations.

#include <Arduino.h>
#include <string.h>            // memcpy
#include <stdlib.h>            // strtol / strtoul
#include "table.h"
#include "parse.h"
#include "gate.h"
#include "../ops/position.h"
#include "../ops/frames.h"
#include "../ops/mesh.h"
#include "../ops/homing.h"
#include "../ops/traverse.h"
#include "../ops/sequence.h"
#include "../ops/leg_effects.h"
#include "../ops/machine.h"
#include "../ops/probe.h"
#include "../ops/slot_map.h"
#include "../ops/axes_map.h"
#include "../ops/bus.h"
#include "../config/machine_cfg.h"
#include "../planner/queue.h"
#include "../../ipc/shared_state.h"
#include "../../ipc/core1_rpc.h"
#include "hardware/sync.h"     // __dmb

// `ok` for nullptr, else `err <why>`.
static void replyWhy(const char* why) {
    if (why) Serial.printf("err %s\n", why);
    else     Serial.println("ok");
}

// Close the probe session (probe_end, or axes_map while probing). `switch=1`
// on the way out is worth an operator's attention -- the tool may be resting
// on the bed, or the far switch may be stuck -- but it is information, not a
// refusal. `switch=?` means the read itself failed.
static void replyProbeExit(const uint8_t* newMap) {
    int8_t sw;
    if (const char* why = probeExit(newMap, &sw)) Serial.printf("err %s\n", why);
    else if (sw < 0) Serial.println("ok switch=?");
    else             Serial.printf("ok switch=%d\n", sw);
}

// The gate shared by every command here that goes to the bus: Core 1 services
// channel 1 only after draining the ring, so a request issued mid-stream waits
// out the whole queue while Core 0 blocks and stops reading serial.
// A down node is decided (bus_include, bus_exclude, or reset) before any map: nothing could
// run on one anyway.
static bool degradedDenies() {
    if (machineFaults() & F_BUS) {
        Serial.println("err degraded");
        return true;
    }
    return false;
}

// ── axes_enable <on|off> (IDLE/paused job/ALARM) ─────────────────────────────────
// Targets the bound axes (position.h), and no one else: a node lent a slot by
// slot_map is not an axis. This replaces the old `enable all` / `disable all`, whose name read
// bus-wide while the code always walked the axis map — a distinction that
// stopped being academic once vacuum and knife nodes joined the bus.
// Peripherals hold no slot, so they are addressed only by `enable <id>`.
bool cmdAxesEnable(const char* args) {
    if (*args == '\0') { Serial.println("err usage"); return true; }
    // Nothing bound refuses: this command's target IS the axis map. Walking zero
    // slots and answering `ok` would read as "the axes are now off" on a
    // machine that has no axes. Same string as setorigin.
    bool bound = false;
    for (uint8_t i = 0; i < MOTION_SLOTS; i++)
        if (axisNode(i) != SLOT_NONE) bound = true;
    if (!bound) { Serial.println("err unbound"); return true; }
    // NOT gated by alarmDeniesOn, and not by ALARM generally: ALARM is where
    // axis recovery happens, and the post-estop flow is axes_enable on →
    // setorigin → unalarm. `enable <id>` stays ungated in every alarm —
    // it addresses a bus node directly rather than through the map, which is how
    // peripherals are reached and does not depend on a map existing at all. The
    // peripheral commands gate because energising a pump under alarm has no
    // recovery role.
    bool on = parseState(args);       // accepts "1"/"on" and "0"/"off"
    for (uint8_t i = 0; i < MOTION_SLOTS; i++) {
        uint8_t n = axisNode(i);
        if (n == SLOT_NONE) continue;
        // No bookkeeping here: Core 1 folds each ack into nodeEnabled as it
        // relays, and projectEnabled projects that onto the slots before the
        // next command is served (ipc/shared_state.h).
        rpcNodeCmd(on ? CMD_ENABLE : CMD_DISABLE, n, 0);
    }
    // De-energised → back-drivable → every bound origin is void. Keyed on the
    // node, not the slot, so a node that loses holding torque while PARKED
    // still loses its origin (see originInvalidate).
    if (!on)
        for (uint8_t i = 0; i < MOTION_SLOTS; i++)
            if (axisNode(i) != SLOT_NONE) originInvalidate(axisNode(i));
    Serial.println("ok");
    return true;
}

// ── bus_enable <on|off> (IDLE/PAUSED/ALARM) ──────────────────────────────────
// Whole-bus broadcast: ONE unacknowledged frame reaches every node at once,
// peripherals included. This is the genuinely bus-wide verb that the old
// `enable all` only claimed to be; `axes_enable` remains the axis-map form.
//
// Nobody answers a broadcast, so this cannot learn what actually happened. The
// energisation half of that asymmetry now lives where the frame goes out
// (core1/rpc_server.cpp's broadcast path): off clears nodeEnabled, on touches
// nothing. What stays here is the half Core 1 has no business in — origins are
// Core 0's, and a de-energised bus is back-drivable, so every datum dies.
bool cmdBusEnable(const char* args) {
    if (*args == '\0') { Serial.println("err usage"); return true; }
    bool on = parseState(args);
    rpcNodeCmd(on ? CMD_ENABLE : CMD_DISABLE, BUS_ADDR_BROADCAST, 0);
    if (!on) originInvalidateAll();
    Serial.println("ok");
    return true;
}

// ── enable / disable <id> (IDLE/PAUSED/ALARM) ────────────────────────────────
// Relays to any bus node — the generic CMD_ENABLE effect is delegated per type
// (motor energize / pump on …); the axis bookkeeping applies only when the id
// is an axis node (docs/archive/engage_and_axis_map.md §9).
bool cmdEnable(const char* args) {
    uint8_t node = parseNode(args, nullptr);
    if (!node) { Serial.println("err bad_node"); return true; }
    // The axis bookkeeping this used to do by hand is gone: it keyed on the slot
    // and set the bit unconditionally, discarding the RpcResult entirely — so a
    // node that timed out still printed `ok` and still read as energised. Core 1
    // now records it from the ack, and only from an ack.
    rpcNodeCmd(CMD_ENABLE, node, 0);
    Serial.println("ok");
    return true;
}

bool cmdDisable(const char* args) {
    uint8_t node = parseNode(args, nullptr);
    if (!node) { Serial.println("err bad_node"); return true; }
    rpcNodeCmd(CMD_DISABLE, node, 0);
    // Unconditional: a de-energised node is back-drivable whether or not
    // it currently holds a slot, so its origin is void either way. This
    // is exactly the case slot-indexed bookkeeping could not express —
    // a PARKED head losing holding torque and sagging under gravity.
    // (The energisation bit itself is Core 1's now; only the origin is ours.)
    originInvalidate(node);
    Serial.println("ok");
    return true;
}

// Parse exactly four slot tokens: a bus id, or '-'/'0' = empty. Prints the
// error and returns false on a bad token or a node named twice.
static bool parseFourNodes(const char* args, uint8_t* out) {
    const char* p = args;
    for (int i = 0; i < 4; i++) {
        while (*p == ' ') p++;
        if (*p == '\0') { Serial.println("err usage"); return false; }
        if (*p == '-') { out[i] = SLOT_NONE; p++; continue; }
        char* endPtr;
        unsigned long v = strtoul(p, &endPtr, 10);
        if (endPtr == p) { Serial.println("err usage"); return false; }
        p = endPtr;
        if (v == 0)                 out[i] = SLOT_NONE;
        else if (v <= BUS_ADDR_MAX) out[i] = (uint8_t)v;
        else { Serial.println("err bad_node"); return false; }
    }
    // A bus id can occupy only one slot.
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++)
            if (out[i] != SLOT_NONE && out[i] == out[j]) {
                Serial.println("err dup"); return false;
            }
    return true;
}

// ── slot_map [<n0> <n1> <n2> <n3>] — bind bus nodes to stream slots ──────────
// The primitive under axes_map: any node type, no config. No-arg: read back
// the binding ('-' = empty slot). The four ids become the slot request; if
// every node engages F_UNMAPPED clears, otherwise it is raised
// (slotMapComplete). It knows nothing about axes: a node in a slot other than
// its axes_map one is not an axis (position.h). Valid IDLE/PAUSED/ALARM;
// rebinding mid-RUNNING corrupts motion (§6.2), and a probe owns its binding.
bool cmdSlotMap(const char* args) {
    if (*args == '\0') {                          // read-back form
        Serial.print("slot_map");                 // `!n` = fenced on node n
        for (uint8_t i = 0; i < MOTION_SLOTS; i++) {
            if (slotNodeAt(i) == SLOT_NONE) Serial.print(" -");
            else if (slotFencedAt(i))       Serial.printf(" !%d", slotNodeAt(i));
            else                            Serial.printf(" %d", slotNodeAt(i));
        }
        Serial.println();
        return true;
    }
    if (degradedDenies()) return true;
    uint8_t desired[4];
    if (!parseFourNodes(args, desired)) return true;
    replyWhy(slotMapApply(desired));
    return true;
}

// ── bus_include <id> — restart a node through its bootloader and include it ──
// A down or excluded id (`err included` otherwise), with nothing running and
// no context; not under the estop (`err estop`). `ok`, or
// `err down <reason>` (ops/bus.h): the node is then down, and an excluded id
// stays excluded. It does not map: an axis is bound by axes_map or unalarm.
bool cmdBusInclude(const char* args) {
    char* end;
    const uint8_t n = parseNode(args, &end);
    if (!n || *end) { Serial.println("err bad_node"); return true; }
    if (estopLatched()) { Serial.println("err estop"); return true; }
    if (busIncluded() & (1u << n)) { Serial.println("err included"); return true; }
    const BusDown why = busInclude(n);
    machinePublish();
    if (why == DOWN_NONE) Serial.println("ok");
    else                  Serial.printf("err down %s\n", busDownText(why));
    return true;
}

// ── bus_exclude <id> … — run without these nodes ─────────────────────────────
// Included or down ids (`err not_included` otherwise), with nothing running and
// no context: make-safe, the
// datum void; an unconfirmed make-safe fences the node's slot. Commands to an
// excluded node then answer `excluded`, make-safe exempt, until bus_include or
// the next boot. With no down node left that counts, F_BUS clears.
bool cmdBusExclude(const char* args) {
    uint16_t ids = 0;
    const char* p = args;
    while (*p) {
        char* end;
        const uint8_t n = parseNode(p, &end);
        if (!n) { Serial.println("err bad_node"); return true; }
        ids |= (1u << n);
        p = end;
        while (*p == ' ') p++;
    }
    if (!ids) { Serial.println("err usage"); return true; }
    if (!busExclude(ids)) { Serial.println("err not_included"); return true; }
    machinePublish();
    Serial.println("ok");
    return true;
}

// ── axes_map [<x> <y> <z> <a>] — the axis request ────────────────────────────
// No-arg: read back the request ('-' = no axis, '?n' = pending). Every named
// id must be an axis node the config marks present and answer as a stepper
// (axes_map.h's axesMapApply); the request is then applied as a slot_map of the
// same ids. A partial map is accepted as asked for. Refused without a config.
// Valid IDLE/PAUSED/ALARM.
bool cmdAxesMap(const char* args) {
    if (*args == '\0') {                          // read-back form
        Serial.print("axes_map");
        for (uint8_t k = 0; k < MOTION_SLOTS; k++) {
            const uint8_t n = axesReqAt(k);
            if (n == SLOT_NONE)                         Serial.print(" -");
            else if (axesReqPending() & (1 << k))       Serial.printf(" ?%d", n);
            else                                        Serial.printf(" %d", n);
        }
        Serial.println();
        return true;
    }

    if (degradedDenies()) return true;
    if (!machineCfgValid()) { Serial.println("err unconfigured"); return true; }

    uint8_t desired[4];
    if (!parseFourNodes(args, desired)) return true;
    for (int i = 0; i < 4; i++)
        if (desired[i] != SLOT_NONE && !axisNodeInConfig(desired[i])) {
            Serial.printf("err node %d not_in_config\n", desired[i]); return true;
        }

    // Committing a map is also the OTHER way out of a probe session (§5.5):
    // any committed map ends the session, and `probe_end` is sugar for
    // committing the one that was already there.
    if (machineContext == CTX_PROBE) { replyProbeExit(desired); return true; }

    const char* why;
    axesMapApply(desired, /*keepWrongType=*/false, &why);
    replyWhy(why);
    return true;
}

// ── setorigin <node>:<steps> [<node>:<steps> …] (IDLE/PAUSED/ALARM, HOMING
//    between legs) ─────────────────────────────────────────────────────────────
//
// `<steps>` is the machine position node `<node>` is AT right now, in the WIRE
// frame — steps, signed — because machinePos is; the host owns the mm
// conversion (docs/homing.md §2.5).
//
// NODE-ADDRESSED: the unselected head's nodes hold no slot while they home, and
// the datum is node-framed anyway (position.h).
//
// The datum stays here rather than folding into `home` so that `home` remains
// purely about motion: the retract and slow re-approach passes carry no datum
// baggage, and this inherits the estop-window handling below, which is subtle
// enough that it should not exist twice.
//
// Every pair is tried. One reply line: `ok`, or `err node <id> <why>` for the
// first node that failed, the others keeping their datum. In a homing session
// an `ok` commits and closes the session; an `err` leaves it open for a retry.
// It clears no alarm.
static bool parseNode(const char** p, uint8_t* node);

bool cmdSetOrigin(const char* args) {

    // Parse and check every pair before any bus I/O. No pair, a repeated
    // node, or a token without `:` is a usage error, so the old slot form is
    // refused outright.
    uint8_t nodes[LEG_MAX];
    int32_t steps[LEG_MAX];
    uint8_t count = 0;
    const char* p = args;
    for (;;) {
        while (*p == ' ') p++;
        if (!*p) break;
        uint8_t node;
        if (count == LEG_MAX || !parseNode(&p, &node) || *p != ':') {
            Serial.println("err usage"); return true;
        }
        p++;
        char* end;
        const long v = strtol(p, &end, 10);
        if (end == p || (*end && *end != ' ')) { Serial.println("err usage"); return true; }
        p = end;
        for (uint8_t i = 0; i < count; i++)
            if (nodes[i] == node) { Serial.println("err usage"); return true; }
        nodes[count] = node;
        steps[count] = (int32_t)v;
        count++;
    }
    if (count == 0) { Serial.println("err usage"); return true; }
    for (uint8_t i = 0; i < count; i++)
        if (!axisNodeInConfig(nodes[i])) {
            Serial.printf("err node %d not_in_config\n", nodes[i]); return true;
        }

    // setorigin does bus I/O below — one round trip per node, so it can be in
    // flight for tens of milliseconds. An estop landing inside that window
    // would otherwise be ERASED by the alarm-clearing block at the end, which
    // cannot tell "the fault I was invoked to recover from" apart from "a
    // fault that arrived while I was working". Snapshot the latch on entry
    // and only clear what we came in with.
    const bool estopAtEntry = estopLatched();
    uint8_t badNode;
    const char* badWhy = originDatum(nodes, steps, count, &badNode);
    // A fault that arrived while we were on the bus outranks this command. The
    // datum we just recorded describes a machine that has since stopped hard,
    // so refuse rather than clear it; the estop has dropped the masks, and the
    // operator retries after unalarm.
    if (estopLatched() != estopAtEntry) {
        Serial.println("err estop"); return true;
    }
    if (badWhy) { Serial.printf("err node %d %s\n", badNode, badWhy); return true; }
    // Closing the context publishes what its legs left: IDLE, or F_LATCHED.
    contextClose(CTX_HOMING);
    Serial.println("ok");
    return true;
}

// ── home_end — close a homing session without a datum ───────────────────────
// Every leg already dropped its node's origin, so nothing is recorded.
bool cmdHomeEnd(const char*) {
    if (sequenceLive()) { Serial.println("err busy"); return true; }
    if (!homingWaiting()) { Serial.println("err bad_state"); return true; }
    contextClose(CTX_HOMING);
    Serial.println("ok");
    return true;
}

// ── leg seek|retract|sweep|span|unlatch <node> <dir> <start_us> <floor_us> <ramp> <max>
//    leg park <node> <target> <start_us> <floor_us> <ramp>
//    leg probe <node> <dir> <start_us> <ceil_us> <ramp> <poll_div> <max> <deadline_us> <intent>
//    leg_abort <node>
//
// docs/homing.md §2.2. ONE LEG, NOT A HOME. The firmware runs a leg and reports
// what it measured; sequencing legs into a home, deciding when a pair is done,
// and turning the result into a datum all belong to the host (§3). The intent
// decides the leg's end effects and the state it runs in (legAdmitDenies).
// `sweep` is the rotary leg and has no seek/retract intent: there is no pin to
// predict. `park` runs to an absolute node counter and needs the node homed;
// `span` seeks a switch within the datum, its travel read from `nodestat`;
// `unlatch` retracts a latched node within the datum.
//
// ADDRESSES A BUS ID, not an axis. Every output of a leg is node-framed: the
// span, the index in the node's own counter, the limit latch (a switch is wired
// to a NODE). Not one of them is slot-framed. position.h's rule is that the node
// frame is the truth and the slot frame is a view, so routing a command that
// writes only truths through a view was backwards -- and it cost a real thing on
// the bench: homing a node that no slot claimed needed a throwaway
// `axis_map - - - 4` to borrow a slot first. It also means the config gate is
// gone from here. An axis cannot be resolved without a committed map, but a node
// id needs no map at all, so a leg now runs during commissioning -- which is
// exactly when homing matters.
//
// The datum survives either way: originInvalidate() is node-framed and clears
// the slot's homed bit only if a slot happens to point here (position.cpp), and
// slotAdoptStatus recomputes machinePos from nodeOrigin on every later bind. A
// leg run before the map and a map committed after it land correctly.
//
// Still raw and positional in its numbers: no mm, no steps/mm, no config lookup,
// no `invert`. Composing those belongs to the host (§3), and a temporary
// Pico-side version of them is exactly how they end up living here permanently.
// The Pico relays and supervises; it does not plan.
//
// NO <seek|retract> ARGUMENT THAT STEERS ANYTHING on the linear side. The node
// picks the mode from one read of its own limit pin at arm time (§1.2), which
// reproduces §3.4's seek → retract → seek sequence on its own: after a seek the
// switch is asserted, so the next leg retracts; after the back-off it is clear,
// so the next one seeks. WHICH mode ran -- needed to interpret the terminal
// flags -- comes back in the arm ack; see homingBegin().
//
// `seek` / `retract` is the host's prediction of that same thing, checked
// rather than obeyed: the host's own plan (§3.4) knows whether this leg is
// SUPPOSED to start on the switch, so it says so, and the node NAKs
// (NAK_INTENT_MISMATCH) rather than silently running under the wrong leg's
// budget semantics. The Pico is a pure relay for it.

// `dummy_leg`'s states, those of a homing leg. Prints its own error; callers
// return on true.
static bool legGateDenies() {
    // IDLE opens a session; HOMING continues one, beside any legs on other
    // nodes (a busy node is leg.h's refusal). F_LATCHED is the one fault a
    // leg leaves (by retracting); every other fault has its own exit.
    const uint8_t s = machineView();
    const bool admitted = s == STATE_IDLE || s == STATE_HOMING ||
        (s == STATE_ALARM && machineFaults() == F_LATCHED);
    if (!admitted) { Serial.println("err bad_state"); return true; }
    return false;
}


// Parse a node id; advances *p past it. False on a bad token.
static bool parseNode(const char** p, uint8_t* node) {
    char* end;
    const unsigned long v = strtoul(*p, &end, 10);
    if (end == *p || v > BUS_ADDR_MAX) return false;
    *node = (uint8_t)v;
    *p = end;
    return true;
}

// Routed to the probe session, not the runner.
#define LEG_PROBE 0xFF

static bool parseIntent(const char** p, uint8_t* intent) {
    static const struct { const char* name; uint8_t intent; } names[] = {
        { "seek",    LEG_SEEK    }, { "retract", LEG_RETRACT },
        { "sweep",   LEG_SWEEP   }, { "park",    LEG_PARK    },
        { "span",    LEG_SPAN    }, { "unlatch", LEG_UNLATCH },
        { "probe",   LEG_PROBE   },
    };
    while (**p == ' ') (*p)++;
    const char* w = *p;
    while (**p && **p != ' ') (*p)++;
    const size_t n = (size_t)(*p - w);
    for (const auto& e : names)
        if (strlen(e.name) == n && strncmp(w, e.name, n) == 0) { *intent = e.intent; return true; }
    return false;
}

// The arming table (docs/homing.md §2.2): the states each intent may start
// from. Seek, retract and sweep run in HOMING; park runs in HOMING or as a
// traverse; span and unlatch run as a traverse; probe runs in PROBING. A live
// leg is already `err busy` (K_STEP). Prints its own error; callers return
// on true.
static bool legAdmitDenies(uint8_t intent) {
    const uint8_t s       = machineView();
    const bool    latched = s == STATE_ALARM && machineFaults() == F_LATCHED;
    bool ok = false;
    switch (intent) {
        case LEG_SEEK:
        case LEG_SWEEP:   ok = s == STATE_IDLE || s == STATE_HOMING; break;
        case LEG_RETRACT: ok = s == STATE_IDLE || s == STATE_HOMING || latched; break;
        case LEG_PARK:    ok = s == STATE_IDLE || s == STATE_HOMING; break;
        case LEG_SPAN:    ok = s == STATE_IDLE; break;
        case LEG_UNLATCH: ok = latched; break;
        case LEG_PROBE:   ok = s == STATE_PROBING; break;
    }
    if (ok) return false;
    if (intent == LEG_PROBE)
        Serial.println("err not_probing");
    else
        Serial.println("err bad_state");
    return true;
}

static bool probeLeg(uint8_t node, const char* p);

bool cmdLeg(const char* args) {
    const char* p = args;
    uint8_t intent, node;
    if (!parseIntent(&p, &intent) || !parseNode(&p, &node)) {
        Serial.println("err usage"); return true;
    }
    if (legAdmitDenies(intent)) return true;
    if (intent == LEG_PROBE) return probeLeg(node, p);
    const bool park = intent == LEG_PARK;

    // A de-energised node accepts CMD_HOME_LEG and pulses into a motor that
    // cannot turn: the terminator is never reached, so the leg burns its entire
    // max_steps budget -- tens of seconds on a seek -- and then reports a
    // failure that reads as a broken switch rather than a motor nobody turned
    // on.
    //
    // The state gate above says whether a leg may run; this says whether the
    // axis can move.
    //
    // Reads nodeEnabled, not axes_enabled. axes_enabled is only the projection
    // of this mask through the axis map (position.cpp), so on a bound node the
    // two agree, and on an unbound one only this exists.
    if (!(nodeEnabled & (1u << node))) {
        Serial.println("err not_enabled"); return true;
    }

    // The target is in the node's own frame, so it means something only while
    // the Pico holds that node's origin. Checked before any bus I/O.
    if (park && !originValid(node)) { Serial.println("err not_homed"); return true; }
    // A span's latch reaches the machine (F_LATCHED) only through a
    // bound axis.
    if (intent == LEG_SPAN && !node_isAxis(node)) { Serial.println("err unbound"); return true; }
    if (intent == LEG_UNLATCH && !nodeLatchGet(node)) {
        Serial.println("err not_latched"); return true;
    }

    // Five numbers: the first is <dir> (0/1) or a park's signed <target>; the
    // rest are start, floor, ramp, and for a non-park leg the budget.
    char* end;
    const long first = strtol(p, &end, 10);
    if (end == p) { Serial.println("err usage"); return true; }
    p = end;
    const int want = park ? 3 : 4;
    unsigned long v[4] = {0};
    for (int i = 0; i < want; i++) {
        v[i] = strtoul(p, &end, 10);
        if (end == p) { Serial.println("err usage"); return true; }
        p = end;
    }
    if ((!park && (first < 0 || first > 1)) ||
        v[0] > 0xFFFF || v[1] > 0xFFFF || v[2] > 0xFFFF) {
        Serial.println("err range"); return true;
    }
    // A zero interval would divide the pulser's ramp by nothing and free-run the
    // step pin; a zero budget is a command that cannot move and cannot fail.
    if (v[0] == 0 || v[1] == 0 || (!park && v[3] == 0)) {
        Serial.println("err range"); return true;
    }

    if (park) {
        if (const char* why = framesCheckNode(node, (int32_t)first - originTarget(node, 0))) {
            replyWhy(why); return true;
        }
    }

    const uint16_t startUs = (uint16_t)v[0], floorUs = (uint16_t)v[1], ramp = (uint16_t)v[2];
    const char* why;
    if (park && machineContext == CTX_HOMING)
        why = homingParkBegin(node, (int32_t)first, startUs, floorUs, ramp);
    else if (park)
        why = traverseParkBegin(node, (int32_t)first, startUs, floorUs, ramp);
    else if (intent == LEG_SPAN || intent == LEG_UNLATCH)
        why = traverseBegin(intent, node, (uint8_t)first, startUs, floorUs, ramp, (uint32_t)v[3]);
    else
        why = homingBegin(node,
                          intent == LEG_SWEEP ? HOMING_KIND_INDEX : HOMING_KIND_LIMIT,
                          (uint8_t)first, intent == LEG_RETRACT,
                          startUs, floorUs, ramp, (uint32_t)v[3]);
    replyWhy(why);
    return true;
}

// Allowed in every state but JOB and JOGGING, where no leg can run and the
// bus belongs to the stream. An idle node just acks.
bool cmdLegAbort(const char* args) {
    if (machineContext == CTX_JOB || machineStep() == STEP_RING) { Serial.println("err bad_state"); return true; }
    const char* p = args;
    uint8_t node;
    if (!parseNode(&p, &node)) { Serial.println("err usage"); return true; }
    // The reply is the command's; a leg it failed alarms on its own.
    replyWhy(homingAbort(node));
    return true;
}

// ── dummy_leg <0|1> [ms] — a leg with no node, for testing the session ───────
// 1 succeeds, 0 fails (homefail=7), after `ms` (default 1000). No bus, no
// motion, no latch, no origin.
bool cmdDummyLeg(const char* args) {
    if (legGateDenies()) return true;
    char* end;
    const unsigned long ok = strtoul(args, &end, 10);
    if (end == args || ok > 1) { Serial.println("err usage"); return true; }
    unsigned long ms = 1000;
    const char* p = end;
    while (*p == ' ') p++;
    if (*p) {
        ms = strtoul(p, &end, 10);
        if (end == p) { Serial.println("err usage"); return true; }
        if (ms > 600000UL) { Serial.println("err range"); return true; }
    }
    replyWhy(homingDummyBegin(ok == 1, (uint32_t)ms));
    return true;
}

// ── step <node> <count> [sps] — debug stepping (bring-up only) ───────────────
// <node> is a BUS id resolved to its ENGAGE-bound stream slot, so the node must
// hold a slot first (slot_map or axes_map); it need not be an axis. count is a full int32, its
// sign the direction, clamped to STEP_DEBUG_MAX. [sps] defaults to
// STEP_DEBUG_SPS and is clamped to STEP_DEBUG_SPS_MAX.
//
// The datum SURVIVES a debug burst. The node is engaged, so it counts these
// bytes into its own position exactly as during a job, and Core 1 adds the
// same steps to machinePos — both frames stay consistent. This used to clear
// axes_homed, which made sense only while position was slot-framed.
//
// Hence the enabled requirement: a node counts stream bytes whether or not its
// motor is energised, so stepping a de-energised axis would advance both
// counters while the shaft stayed put — the one case where the two agree and
// are both wrong. Refuse it rather than record a fiction.
bool cmdStep(const char* args) {
    char* end;
    uint8_t node = (uint8_t)strtoul(args, &end, 10);
    long count = strtol(end, &end, 10);
    if (count == 0) { Serial.println("err usage"); return true; }
    if (labs(count) > STEP_DEBUG_MAX) { Serial.println("err too_many"); return true; }
    uint32_t sps = strtoul(end, &end, 10);   // optional — 0 if absent
    if (sps == 0) sps = STEP_DEBUG_SPS;
    if (sps > STEP_DEBUG_SPS_MAX) sps = STEP_DEBUG_SPS_MAX;
    uint8_t slot = nodeSlot(node);
    if (slot == SLOT_NONE) { Serial.println("err not_engaged"); return true; }
    // Node-framed: a node bound by slot_map alone is no axis, but steps.
    if (!(nodeEnabled & (1u << node))) {
        Serial.println("err not_enabled"); return true;
    }
    // Both parameters ride the request so back-to-back `step`s cannot steal
    // each other's rate — see ipc/core1_rpc.h.
    rpcStepDebug(slot, (uint16_t)sps, (int32_t)count);
    Serial.printf("ok %ld steps %lu sps\n", count, (unsigned long)sps);
    return true;
}

// ── line <x> <y> <feed> — debug planner move (bring-up only) ─────────────────
// Queues one line through plannerQueueLine: work mm (ops/frames.h), feed in
// mm/s. Lines sent back to back join at their junction speed. Refused outside
// the soft range on homed axes; no homing or enabled-axis check.
// Parse `n` floats; the last is a feed and must be positive.
static bool parseFloats(const char* args, float* out, int n) {
    const char* p = args;
    for (int i = 0; i < n; i++) {
        char* end;
        out[i] = strtof(p, &end);
        if (end == p) return false;
        p = end;
    }
    return out[n - 1] > 0;
}

static void replyQueued(PlannerQueueResult r) {
    static const char* const kErr[] = {"", "bad_state", "unconfigured", "no_limits", "full", "bad_curve",
                                       "no_feed", "soft_limit z"};
    if (r == PQ_OK) Serial.printf("ok %d\n", plannerQueueDepth());
    else Serial.printf("err %s\n", kErr[r]);
}

// Work-coordinate points `v[0..2n)` to machine mm in place, each inside the
// soft range. nullptr, or why not.
static const char* toMachine(float* v, int n) {
    for (int i = 0; i < n; i++) {
        float* p = &v[2 * i];
        if (const char* why = framesToMachine(p[0], p[1], &p[0], &p[1])) return why;
        if (const char* why = framesCheckXY(p[0], p[1])) return why;
    }
    return nullptr;
}

bool cmdLine(const char* args) {
    float v[3];
    if (!parseFloats(args, v, 3)) { Serial.println("err usage"); return true; }
    if (const char* why = toMachine(v, 1)) { Serial.printf("err %s\n", why); return true; }
    replyQueued(plannerQueueLine(v[0], v[1], v[2], RING_JOG_STEP));
    return true;
}

// ── bez <p1x> <p1y> <p2x> <p2y> <p3x> <p3y> <feed> — debug Bézier (bring-up) ──
// Queues one cubic through plannerQueueBezier: p0 is where the last move ends,
// work mm, feed in mm/s. The Pico analyses the curve itself (~0.6 ms). The
// curve lies inside its control points' hull, so checking them bounds it.
bool cmdBez(const char* args) {
    float v[7];
    if (!parseFloats(args, v, 7)) { Serial.println("err usage"); return true; }
    if (const char* why = toMachine(v, 3)) { Serial.printf("err %s\n", why); return true; }
    replyQueued(plannerQueueBezier(v[0], v[1], v[2], v[3], v[4], v[5], v[6]));
    return true;
}

// ── jog <x|y|z|a> <dist> [scale], jog xy <dx> <dy> [scale] — step jog ────────
// Moves one axis by `dist` machine mm (A: degrees) from where the queued jogs
// end, at the axis's jogFeed (jogFeedUnhomed before homing, with jogUnhomed)
// times `scale`, capped at maxFeed. Z and A are the selected head's. Clicks
// join the running jog, up to JOG_MAX_QUEUED blocks. An unhomed jog moves at
// most maxTravel, or one turn on a rotary axis.
#define JOG_MAX_QUEUED 4

// Queue a jog to machine mm `to`; a NAN coordinate stays where the queued jogs
// end. `rel` adds `to` to that end instead. Replies.
static void queueJog(const float to[2], bool rel, float feed) {
    if (plannerQueueDepth() >= JOG_MAX_QUEUED) { Serial.println("err busy"); return; }
    float at[4];
    if (!plannerJogFrom(at, RING_JOG_STEP)) { Serial.println("err bad_state"); return; }
    float target[2];
    for (uint8_t k = 0; k < 2; k++) {
        target[k] = framesDotClamp(k, isnan(to[k]) ? at[k] : rel ? at[k] + to[k] : to[k]);
        float left;
        if (const char* why = framesCheckMove(k, at[k], target[k], &left)) {
            Serial.printf("err %s %.2f\n", why, left); return;
        }
    }
    replyQueued(plannerQueueLine(target[0], target[1], feed, RING_JOG_STEP));
}

// Queue a jog of slot k (Z or A) by `d`. Replies.
static void queueAxisJog(uint8_t k, float d, float feed) {
    if (plannerQueueDepth() >= JOG_MAX_QUEUED) { Serial.println("err busy"); return; }
    float at[4];
    if (!plannerJogFrom(at, RING_JOG_STEP)) { Serial.println("err bad_state"); return; }
    float left;
    const float off = k == SLOT_Z ? meshLatchedOffset(at[0], at[1]) : 0;
    if (const char* why = framesCheckMove(k, at[k], at[k] + d, &left, off)) {
        Serial.printf("err %s %.2f\n", why, left); return;
    }
    // A swings a blade's axis about the tip: the tip inside its range keeps it in.
    if (k == SLOT_A)
        if (const char* why = framesCheckXY(at[0], at[1])) { Serial.printf("err %s\n", why); return; }
    replyQueued(plannerQueueAxis(k, d, feed, RING_JOG_STEP));
}

// `jog xy <dx> <dy> [scale]`: one line at the slower of X's and Y's feeds.
static void jogXY(const char* p) {
    float d[2];
    char* end;
    for (int i = 0; i < 2; i++) {
        d[i] = strtof(p, &end);
        if (end == p || !isfinite(d[i])) { Serial.println("err usage"); return; }
        p = end;
    }
    float scale = strtof(p, &end);
    if (end == p) scale = 1;
    if (!(scale > 0) || !isfinite(scale) || (d[0] == 0 && d[1] == 0)) {
        Serial.println("err usage"); return;
    }
    if (!machineCfgValid()) { Serial.println("err unconfigured"); return; }

    const MachineCfg& cfg = machineCfg();
    float feed = INFINITY;
    for (uint8_t k = 0; k < 2; k++) {
        const CfgAxis& a = k ? cfg.y : cfg.x;
        const bool homed = axes_homed & (1u << k);
        if (!homed && !cfg.jogUnhomed) { Serial.println("err not_homed"); return; }
        if (!homed && fabsf(d[k]) > a.maxTravel) { Serial.println("err too_far"); return; }
        float f = (homed ? a.jogFeed : a.jogFeedUnhomed) * scale;
        if (a.maxFeed > 0 && f > a.maxFeed) f = a.maxFeed;
        feed = fminf(feed, f);
    }
    if (!(feed > 0)) { Serial.println("err no_feed"); return; }
    queueJog(d, true, feed);
}

// In JOB.PLACE only the dot jogs, and only until `place set`.
static bool placeRefuses(bool xy) {
    return machineContext == CTX_JOB && jobReason == JOB_PLACE && !(xy && framesDotWindowOn());
}

bool cmdJog(const char* args) {
    const char* p = args;
    while (*p == ' ') p++;
    const bool xyCmd = (p[0] | 0x20) == 'x' && (p[1] | 0x20) == 'y' && (p[2] == ' ' || !p[2]);
    if (placeRefuses(xyCmd || (p[0] | 0x20) == 'x' || (p[0] | 0x20) == 'y')) {
        Serial.println("err bad_state"); return true;
    }
    if (xyCmd) {
        jogXY(p + 2); return true;
    }
    static const char kNames[] = "xyza";
    const char* at = strchr(kNames, *p | 0x20);
    const uint8_t k = *p && at ? (uint8_t)(at - kNames) : 0xFF;
    char* end;
    const float dist = k == 0xFF ? 0 : strtof(p + 1, &end);
    if (k == 0xFF || end == p + 1 || dist == 0 || !isfinite(dist)) {
        Serial.println("err usage"); return true;
    }
    const char* q = end;
    float scale = strtof(q, &end);
    if (end == q) scale = 1;
    if (!(scale > 0) || !isfinite(scale)) { Serial.println("err usage"); return true; }
    if (!machineCfgValid()) { Serial.println("err unconfigured"); return true; }

    const MachineCfg& cfg = machineCfg();
    const CfgAxis* ax = framesAxis(k);
    if (!ax) { Serial.println("err no_head"); return true; }
    const CfgAxis& a = *ax;
    const bool homed = axes_homed & (1u << k);
    if (!homed && !cfg.jogUnhomed) { Serial.println("err not_homed"); return true; }
    if (!homed && fabsf(dist) > (a.rotary ? 360.0f : a.maxTravel)) {
        Serial.println("err too_far"); return true;
    }
    float feed = (homed ? a.jogFeed : a.jogFeedUnhomed) * scale;
    if (a.maxFeed > 0 && feed > a.maxFeed) feed = a.maxFeed;
    if (!(feed > 0)) { Serial.println("err no_feed"); return true; }

    if (k >= SLOT_Z) { queueAxisJog(k, dist, feed); return true; }
    float to[2] = {NAN, NAN};
    to[k] = dist;
    queueJog(to, true, feed);
    return true;
}

// ── feed <cut> <travel> — feeds for streamed BEZIER records ─────────────────
// mm/s, at least 1, held until reboot; they override the config's cutFallback
// and travelDefault. A layer header's feed, then its tool's, overrides the cut.
bool cmdFeed(const char* args) {
    float v[2];
    if (!parseFloats(args, v, 2) || !(v[0] >= 1.0f && v[1] >= 1.0f)) { Serial.println("err usage"); return true; }
    plannerSetFeed(v[0], v[1]);
    Serial.println("ok");
    return true;
}

// ── hallscan <node> <stepPer> <samples> [sps] — field profile vs position ────
// The bring-up instrument the node port never had. scripts/hall_bench/hall_capture.py
// could plot the A1324's output against step count before choosing a single
// threshold; on the bus there was no equivalent, so HOME_ENTER, HOME_WIN and
// HOME_DECIM were carried over from node 4's captures and applied to node 5 on
// faith. Three bench runs failed in three different ways for the same reason:
// nobody had seen node 5's waveform. This shows it.
//
// It steps and reads rather than sampling during a move, so it is SLOW and the
// profile it draws is a static one -- which is the point. It answers, without
// any thresholding in the way: how deep is the dip, how wide is it, is there
// exactly one per revolution, and how many steps IS a revolution on this head.
//
// ONE line of output, not one per sample. The text plane is strictly
// request/response and the host reads exactly one line per command; a multi-line
// reply desyncs it for the rest of the session, which is the same trap
// documented at cmdPingNode. Paste the line into a plot.
#define HALLSCAN_MAX 300

bool cmdHallScan(const char* args) {
    char* end;
    uint8_t node = (uint8_t)strtoul(args, &end, 10);
    long stepPer = strtol(end, &end, 10);
    long samples = strtol(end, &end, 10);
    if (!node || stepPer == 0 || samples <= 0) { Serial.println("err usage"); return true; }
    if (samples > HALLSCAN_MAX) { Serial.println("err too_many"); return true; }
    uint32_t sps = strtoul(end, &end, 10);
    if (sps == 0) sps = STEP_DEBUG_SPS;
    if (sps > STEP_DEBUG_SPS_MAX) sps = STEP_DEBUG_SPS_MAX;

    uint8_t slot = nodeSlot(node);
    if (slot == SLOT_NONE) { Serial.println("err not_engaged"); return true; }
    // Same reason as cmdStep: a de-energised node still counts stream bytes, so
    // an unenabled scan would advance the count while the shaft -- and therefore
    // the field -- stayed put, drawing a flat line that looks like a dead sensor.
    if (!(nodeEnabled & (1u << node))) { Serial.println("err not_enabled"); return true; }

    NodeStatus st;
    if (rpcNodeStatus(CMD_NODE_STATUS, node, 0, &st) != RPC_OK || !st.hasIndex) {
        Serial.println("err no_index");    // not a rotary build, or not answering
        return true;
    }

    Serial.printf("hallscan node %d step %ld n %ld from %ld vals",
                  node, stepPer, samples, (long)st.pos);
    for (long i = 0; i < samples; i++) {
        Serial.printf(" %d", st.hallRaw);
        rpcStepDebug(slot, (uint16_t)sps, (int32_t)stepPer);

        // Wait for the burst to land rather than trusting a computed duration.
        // rpcStepDebug is fire-and-forget (no reply, no in-flight slot), so the
        // only evidence the steps were emitted is the node's OWN count reaching
        // the target -- which is also the check that would catch the axis being
        // stalled or the stream not arriving at all.
        const int32_t want = st.pos + (int32_t)stepPer;
        const uint32_t deadline = millis() + (uint32_t)(labs(stepPer) * 1000 / sps) + 500;
        do {
            if (rpcNodeStatus(CMD_NODE_STATUS, node, 0, &st) != RPC_OK) {
                Serial.println(" err bus"); return true;
            }
        } while (st.pos != want && (int32_t)(millis() - deadline) < 0);
        if (st.pos != want) { Serial.println(" err stalled"); return true; }
    }
    Serial.printf(" %d end %ld\n", st.hallRaw, (long)st.pos);
    return true;
}

// ── probe_map <switch-id> ──────────────────────────────────────────────────
// One argument. Z is read from the committed map's slot 2 (probe.h).──
// Open a probe session. See core0/ops/probe.h for why this is a session and not a
// single command, and docs/tool_probe.md §5.3 for why it is a full alternative
// binding rather than an overlay.
bool cmdProbeMap(const char* args) {
    if (probeActive()) { Serial.println("err busy"); return true; }
    if (degradedDenies()) return true;
    // IDLE only: a manual context opens from nothing, and a probe is not an
    // alarm exit.
    if (machineView() != STATE_IDLE) {
        Serial.println("err bad_state"); return true;
    }
    char* end;
    const uint8_t vac = parseNode(args, &end);
    if (!vac) { Serial.println("err bad_node"); return true; }
    uint8_t z;
    bool open;
    if (const char* why = probeBegin(vac, &z, &open)) Serial.printf("err %s\n", why);
    else Serial.printf("ok probing z=%d vac=%d switch=%d\n", z, vac, open ? 1 : 0);
    return true;
}

// ── leg probe <node> <dir> <start_us> <ceil_us> <ramp_steps> <poll_div>
//              <max_steps> <deadline_us> <intent> ────────────────────────────
// The host owns the sequence and the Pico runs ONE leg: there is no leg index,
// and the Pico never learns which leg of four this is.
//
// The node is a check, not an input: the session already bound Z, so the
// binding stays the one source of truth and a node that disagrees with it is
// refused.
//
// `start_us` is not in the design document's argument table. It is here for the
// reason `leg` carries both a start and a floor: a ramp needs somewhere to
// ramp FROM, and the alternative was a hidden multiplier of ceil_us buried in
// the emitter, which is a worse place for a number that decides whether Z loses
// steps.
static bool probeLeg(uint8_t node, const char* p) {
    if (node != axisNode(SLOT_Z)) {
        Serial.printf("err node %d not_probe_z\n", node); return true;
    }
    char* end;
    unsigned long v[8];
    for (int i = 0; i < 8; i++) {
        v[i] = strtoul(p, &end, 10);
        if (end == p) { Serial.println("err usage"); return true; }
        p = end;
    }
    if (v[0] > 1 || v[1] > 0xFFFF || v[2] > 0xFFFF || v[3] > 0xFFFF ||
        v[4] > 0xFF || v[6] > 0xFFFF || v[7] > 1) {
        Serial.println("err range"); return true;
    }
    // Zero is rejected for the interval, the poll divisor, the budget and the
    // deadline, for the reason legCommon gives about a zero interval and a zero
    // budget: a command that cannot move and cannot fail. It is also why there
    // is no no-op leg, and therefore why exit-by-flag was rejected — an exit
    // flag would have made MOTION MANDATORY FOR TEARDOWN, exactly backwards for
    // the case where you most want to bail.
    if (v[1] == 0 || v[2] == 0 || v[4] == 0 || v[5] == 0 || v[6] == 0) {
        Serial.println("err range"); return true;
    }
    replyWhy(probeArmLeg((uint8_t)v[0], (uint16_t)v[1], (uint16_t)v[2],
                         (uint16_t)v[3], (uint8_t)v[4], (uint32_t)v[5],
                         (uint16_t)v[6], (uint8_t)v[7]));
    return true;
}

// ── probe_end ────────────────────────────────────────────────────────────────
// "Put it back the way it was." Takes no arguments, so it works from a console
// and in the bail-out case, where the operator is already unsure what state
// things are in.
bool cmdProbeEnd(const char*) {
    replyProbeExit(nullptr);
    return true;
}

// ── setprobe <z_steps> ───────────────────────────────────────────────────────
// Record the contact height, machine-frame steps, for the Z node in slot 2. The
// host issues it after a clean probe with the latch leg's Z.
bool cmdSetProbe(const char* args) {
    if (machineFaults()) { Serial.println("err bad_state"); return true; }
    char* end;
    const long z = strtol(args, &end, 10);
    if (end == args) { Serial.println("err usage"); return true; }
    const uint8_t zNode = axisNode(SLOT_Z);
    if (zNode == SLOT_NONE) { Serial.println("err unbound"); return true; }
    if (!originValid(zNode)) { Serial.println("err not_homed"); return true; }
    probeRecord(zNode, (int32_t)z);
    Serial.printf("ok probe node=%d z=%ld\n", zNode, z);
    return true;
}

// ── unprobe [node] ───────────────────────────────────────────────────────────
// Clear a probe. No argument means the Z node in slot 2; a node argument
// reaches the parked head, whose tool can be swapped while it holds no slot.
bool cmdUnprobe(const char* args) {
    uint8_t node;
    if (*args) {
        node = parseNode(args, nullptr);
        if (!node) { Serial.println("err bad_node"); return true; }
    } else {
        node = axisNode(SLOT_Z);
        if (node == SLOT_NONE) { Serial.println("err unbound"); return true; }
    }
    probeForget(node);
    Serial.printf("ok unprobe node=%d\n", node);
    return true;
}
