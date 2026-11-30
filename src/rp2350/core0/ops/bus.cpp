// bus.cpp — see bus.h.

#include <Arduino.h>
#include "bus.h"
#include "machine.h"
#include "position.h"
#include "slot_map.h"
#include "../config/machine_cfg.h"
#include "../usb_protocol.h"   // BUS_ADDR_MAX
#include "../../ipc/core1_rpc.h"
#include "../../ipc/shared_state.h"

// Every bus id, 1..BUS_ADDR_MAX.
static constexpr uint16_t ALL_IDS = (uint16_t)(((1u << (BUS_ADDR_MAX + 1)) - 1) & ~1u);

// Bench placeholder: how long a node gets to answer as the expected program
// after ENTER_BOOT or RUN, pinged every BUS_INCLUDE_POLL_MS.
#define BUS_INCLUDE_WAIT_MS 300
#define BUS_INCLUDE_POLL_MS 20
#define BUS_INCLUDE_RUNS    3

// Power-on: nothing is included until an include says so.
static uint16_t s_down     = 0;
static uint16_t s_excluded = ALL_IDS;
static BusDown  s_reason[BUS_ADDR_MAX + 1];
static bool     s_degraded = false;   // busDegraded() at the last busTick

const char* busDownText(BusDown d) {
    switch (d) {
        case DOWN_NONE:        return "none";
        case DOWN_TIMEOUT:     return "timeout";
        case DOWN_NO_IMAGE:    return "no_image";
        case DOWN_CRASH:       return "crash";
        case DOWN_RESET:       return "reset";
        case DOWN_UNSUPPORTED: return "unsupported";
    }
    return "?";
}

// Every node id the config names, axes and peripherals.
static uint16_t configNodes(void) {
    if (!machineCfgValid()) return 0;
    const MachineCfg& c = machineCfg();
    uint16_t m = 0;
    auto add = [&m](const CfgNode& n) { if (n.required) m |= (1u << n.id); };
    add(c.x.node);
    add(c.y.node);
    for (uint8_t h = 0; h < c.headCount; h++) { add(c.heads[h].z.node); add(c.heads[h].a.node); }
    for (uint8_t p = 0; p < c.periphCount; p++) add(c.peripherals[p]);
    return m;
}

uint16_t busTouched(void) {
    uint16_t m = nodeEnabled;
    for (uint8_t s = 0; s < MOTION_SLOTS; s++)
        if (slotNodeAt(s) != SLOT_NONE) m |= (1u << slotNodeAt(s));
    return m & ALL_IDS;
}

uint16_t busDown(void)     { return s_down; }
uint16_t busExcluded(void) { return s_excluded; }
uint16_t busIncluded(void) { return ALL_IDS & ~(s_down | s_excluded); }

BusDown busDownReason(uint8_t n) {
    return (n <= BUS_ADDR_MAX && (s_down & (1u << n))) ? s_reason[n] : DOWN_NONE;
}

bool busDegraded(void) {
    return (s_down & ~s_excluded & (configNodes() | busTouched())) != 0;
}

// ── include ──────────────────────────────────────────────────────────────────

// An ack-only command with no payload.
static RpcResult nodeCmd(uint8_t cmd, uint8_t n, RpcReply* rep) {
    RpcRequest req = {};
    req.op   = RPC_OP_NODE;
    req.cmd  = cmd;
    req.node = n;
    return rpcCall(&req, rep, RPC_CALL_TIMEOUT_MS);
}

// The node's GET_TYPE answer, or 0 for none.
static uint8_t nodeType(uint8_t n) {
    RpcReply rep;
    if (nodeCmd(CMD_GET_TYPE, n, &rep) != RPC_OK || rep.len < 1) return 0;
    return rep.payload[0];
}

// Ping with GET_TYPE until the answer is (`boot`) or is not (!`boot`)
// NODE_TYPE_BOOT. Returns the last answer, 0 for none.
static uint8_t waitType(uint8_t n, bool boot) {
    const uint32_t t0 = millis();
    uint8_t t = 0;
    do {
        delay(BUS_INCLUDE_POLL_MS);
        t = nodeType(n);
        if (t && (t == NODE_TYPE_BOOT) == boot) return t;
    } while (millis() - t0 < BUS_INCLUDE_WAIT_MS);
    return t;
}

static bool nakIs(RpcResult r, uint8_t reason) {
    return r == RPC_NAK && rpcLastNakReason() == reason;
}

static BusDown includeRun(uint8_t n) {
    RpcReply rep;
    NodeStatus st;
    const uint8_t t = nodeType(n);
    if (!t) return DOWN_TIMEOUT;
    if (t != NODE_TYPE_BOOT) {
        slotMakeSafe(n, &st);
        const RpcResult r = nodeCmd(CMD_ENTER_BOOT, n, &rep);
        if (nakIs(r, NAK_UNSUPPORTED)) return DOWN_UNSUPPORTED;
        if (r != RPC_OK && !nakIs(r, NAK_IN_BOOTLOADER)) return DOWN_TIMEOUT;
        if (waitType(n, true) != NODE_TYPE_BOOT) return DOWN_TIMEOUT;
    }
    BusDown why = DOWN_TIMEOUT;
    for (uint8_t i = 0; i < BUS_INCLUDE_RUNS; i++) {
        const RpcResult r = nodeCmd(CMD_BOOT_RUN, n, &rep);
        if (nakIs(r, NAK_BOOT_NO_IMAGE)) return DOWN_NO_IMAGE;
        if (r != RPC_OK) { why = DOWN_TIMEOUT; continue; }
        const uint8_t now = waitType(n, false);
        if (now && now != NODE_TYPE_BOOT) {
            if (slotMakeSafe(n, &st) != RPC_OK) return DOWN_TIMEOUT;
            return DOWN_NONE;
        }
        why = now ? DOWN_CRASH : DOWN_TIMEOUT;
    }
    return why;
}

BusDown busInclude(uint8_t n) {
    if (n < 1 || n > BUS_ADDR_MAX) return DOWN_TIMEOUT;
    const uint16_t bit = 1u << n;
    // The include talks to an excluded id; the restarted node has no datum.
    rpcSetExcluded(s_excluded & ~bit);
    const BusDown why = includeRun(n);
    originInvalidate(n);
    if (why == DOWN_NONE) {
        s_down     &= ~bit;
        s_excluded &= ~bit;
    } else {
        s_down     |= bit;
        s_reason[n] = why;
    }
    rpcSetExcluded(s_excluded);
    rpcTakeResets(bit);   // the bootloader's NAKs were expected
    return why;
}

// ── exclude ──────────────────────────────────────────────────────────────────

bool busExclude(uint16_t ids) {
    ids &= ALL_IDS;
    if (ids & ~(busIncluded() | s_down)) return false;
    for (uint8_t n = 1; n <= BUS_ADDR_MAX; n++) {
        if (!(ids & (1u << n))) continue;
        NodeStatus st;
        slotMakeSafe(n, &st);   // unconfirmed fences the slot
        originInvalidate(n);
    }
    s_excluded |= ids;
    rpcSetExcluded(s_excluded);
    rpcTakeResets(ids);
    return true;
}

// ── node flash ───────────────────────────────────────────────────────────────

bool busFlashOpen(uint8_t n, bool* wasExcluded) {
    const uint16_t bit = 1u << n;
    const uint16_t excluded = s_excluded;
    const uint16_t down     = s_down;
    *wasExcluded = (excluded & bit) != 0;
    if (!*wasExcluded) busExclude(bit);   // make-safe, datum void, F_BUS cleared
    rpcSetExcluded(s_excluded & ~bit);
    bool ok = nodeType(n) == NODE_TYPE_BOOT;
    if (!ok) {
        RpcReply rep;
        const RpcResult r = nodeCmd(CMD_ENTER_BOOT, n, &rep);
        ok = (r == RPC_OK || nakIs(r, NAK_IN_BOOTLOADER)) &&
             waitType(n, true) == NODE_TYPE_BOOT;
    }
    if (!ok) {
        s_excluded = excluded;
        s_down     = down;
        rpcSetExcluded(s_excluded);
    }
    rpcTakeResets(bit);   // the bootloader's NAKs were expected
    return ok;
}

void busFlashClose(uint8_t n, bool wasExcluded, bool quiet) {
    const uint16_t bit = 1u << n;
    if (!wasExcluded) {
        s_excluded &= ~bit;
        if (quiet) {
            s_down     |= bit;
            s_reason[n] = DOWN_RESET;
        } else {
            busInclude(n);
        }
    }
    rpcSetExcluded(s_excluded);
    rpcTakeResets(bit);
}

// ── boot ─────────────────────────────────────────────────────────────────────

void busBoot(void) {
    const uint16_t touched = busTouched();
    const uint16_t want    = configNodes() | (touched & busIncluded());
    // An id not wanted is excluded. A wanted one whose include fails is down
    // and not excluded: F_BUS if the config names it or it is touched.
    s_excluded = ALL_IDS & ~want;
    for (uint8_t n = 1; n <= BUS_ADDR_MAX; n++) {
        const uint16_t bit = 1u << n;
        if (want & bit) {
            busInclude(n);
        } else if (touched & bit) {
            // Make-safe, then into the bootloader, which drives the outputs
            // safe; a NAK_IN_BOOTLOADER says it is already there.
            RpcReply rep;
            NodeStatus st;
            rpcSetExcluded(s_excluded & ~bit);
            slotMakeSafe(n, &st);
            nodeCmd(CMD_ENTER_BOOT, n, &rep);
        }
    }
    rpcSetExcluded(s_excluded);
    rpcTakeResets(ALL_IDS);
    s_degraded = busDegraded();
}

// ── runtime ──────────────────────────────────────────────────────────────────

void busTick(void) {
    const uint16_t reset = rpcTakeResets(ALL_IDS) & busIncluded();
    for (uint8_t n = 1; n <= BUS_ADDR_MAX; n++) {
        if (!(reset & (1u << n))) continue;
        s_down     |= (1u << n);
        s_reason[n] = DOWN_RESET;
        originInvalidate(n);
    }
    const bool degraded = busDegraded();
    if (degraded && !s_degraded) machineTeardown(false);
    s_degraded = degraded;
}
