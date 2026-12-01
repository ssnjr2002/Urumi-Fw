// lifecycle.cpp — the job lifecycle: stop, unstop, reset, pause, cancel,
// and the data-plane sequence reset.
//
// All but unstop are state writes that Core 1 observes on its next pass, with
// no bus traffic. unstop is the estop's exit, and it has to hear every node.

#include <Arduino.h>
#include "table.h"
#include "gate.h"
#include "../data_plane.h"   // dataPlaneResetSeq (seqreset)
#include "../planner/queue.h"  // plannerEndContour
#include "../ops/slot_map.h"
#include "../ops/position.h"
#include "../ops/machine.h"
#include "../ops/sequence.h"
#include "../ops/bus.h"
#include "../controller/seq/controller.h"   // controllerSelectDefault
#include "../config/machine_cfg.h"
#include "../usb_protocol.h" // BUS_ADDR_MAX
#include "../../ipc/shared_state.h"
#include "../../ipc/core1_rpc.h"  // rpcNodeCmd (cancel switches a powered tool off)
#include "common.h"

// Core 1 flushes and sweeps the bus safe; ALARM shows once it has. The datum dies
// here, before the reply; the fenced slots' positions are cleared once Core 1
// has stopped writing them (FACT_ESTOP_SWEPT, ops/observe.cpp).
bool cmdStop(const char*) {
    estopLatch();
    originInvalidateAll();
    slotFenceAllBound();
    Serial.println("ok");
    return true;
}

// Make safe every touched node (energised, or holding a slot) that is not
// excluded; an excluded node's slot stays fenced. Each
// confirmation frees that node's slot and clears its fence. Refused, with the
// unconfirmed ids, until all confirm; then the requests are forgotten, the
// latch clears and the config's default selection is applied (the anchor,
// laser on): IDLE (or ALARM on a held fault or a node that won't map),
// de-energised, un-homed, work offsets kept. Refused until Core 1's sweep is
// done.
bool cmdUnstop(const char*) {
    if (!estopLatched() || !estopSwept) {
        Serial.println("err bad_state"); return true;
    }
    uint16_t unconfirmed = 0;
    for (uint8_t n = 1; n <= BUS_ADDR_MAX; n++) {
        if (!(busTouched() & ~busExcluded() & (1u << n))) continue;
        NodeStatus st;
        if (slotMakeSafe(n, &st) != RPC_OK || (st.flags & NODE_FLAG_ENABLED))
            unconfirmed |= (1u << n);
    }
    if (unconfirmed) {
        Serial.print("err unconfirmed");
        for (uint8_t n = 1; n <= BUS_ADDR_MAX; n++)
            if (unconfirmed & (1u << n)) Serial.printf(" %d", n);
        Serial.println();
        return true;
    }
    slotMapForget();
    axesReqForget();
    estopClear();
    controllerSelectDefault();
    Serial.println("ok");
    return true;
}

bool cmdReset(const char*) {
    if (machineContext != CTX_IDLE) {      // K_WRITE also admits a paused job
        Serial.println("err bad_state");
        return true;
    }
    soft_reset_requested = true;           // Exits loop(), triggers soft reset
    Serial.println("ok");
    return true;
}

bool cmdSeqReset(const char*) {            // data-plane support (see wire doc)
    dataPlaneResetSeq();
    Serial.println("seq reset");
    return true;
}

// A buffering, running or dwelling job holds and lands JOB.PAUSED (Core 1), dropping its
// ring; a LAYER_HDR naming where it stopped resumes it (data_plane.cpp).
bool cmdPause(const char*) {
    const uint8_t why = jobReason;
    if (machineContext != CTX_JOB || !plannerLayerOpened() ||
        (why != JOB_BUFFERING && why != JOB_RUNNING && why != JOB_DWELL)) {
        Serial.println("err bad_state"); return true;
    }
    pauseRequested = true;
    Serial.println("ok");
    return true;
}

// End a job at rest (buffering, paused, or waiting on the operator with no jog
// running): its ring is dropped and its context closed. Core 1 starts a
// buffered job only under the lock, so the check holds.
// Motion is ABORT's; placement moves outside the ring, so it is checked here.
bool cmdCancel(const char*) {
    if (machineContext == CTX_JOB && jobReason == JOB_PLACE && machineMoving()) {
        Serial.println("err bad_state");
        return true;
    }
    const uint32_t s = spin_lock_blocking(plannerLock);
    const uint8_t why = jobReason;
    const bool atRest = machineContext == CTX_JOB &&
        (why == JOB_PAUSED || why == JOB_CONN_LOST || why == JOB_BUFFERING || why == JOB_PREFLIGHT || why == JOB_PLACE ||
         (why == JOB_TOOL_WAIT && !plannerActive && plannerRing.count() == 0));
    if (atRest) {
        const planner::Pos at = plannerExec.position();
        plannerRing.reset(at);
        plannerExec.reset(at);
        plannerActive   = false;
        pauseRequested  = false;
        __dmb();
        machineContext = CTX_IDLE;
    }
    spin_unlock(plannerLock, s);
    if (atRest) plannerEndContour();
    // A job dry mid-contour still has its tool on; the bus is free at rest.
    if (atRest && toolOn) {
        if (rpcNodeCmd(jobPower.cmd, jobPower.node, 0) != RPC_OK)
            rpcNodeCmd(CMD_MAKE_SAFE, jobPower.node, 0);
        toolOn = false;
    }
    Serial.println(atRest ? "ok" : "err bad_state");
    return true;
}

#ifdef PICO_ALLOW_UNCONFIGURED
// Leave F_CONFIG unconfigured: the stored file is kept, and ignored until
// power-off.
bool cmdUncfg(const char*) {
    if (!(machineFaults() & F_CONFIG)) {
        Serial.println("err bad_state");
        return true;
    }
    machineCfgIgnore();
    machinePublish();
    Serial.println("ok");
    return true;
}
#endif
