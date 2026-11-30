// unalarm.cpp — clear the event faults and fix what can be fixed at once.

#include <Arduino.h>
#include "table.h"
#include "../../ops/machine.h"
#include "../../ops/slot_map.h"
#include "../../ops/axes_map.h"
#include "../../ops/bus.h"
#include "../seq/home.h"
#include "../../../ipc/shared_state.h"

// The event bits' cleanup ran when they were raised, so they just clear. The
// held bits are fixed in dependency order and the first that cannot be stops
// it: every down node behind F_BUS gets bus_include (one that fails is left to
// `bus_exclude`), then an unmet slot request is retried
// once (docs/system/bus.md §5; one from axes_map re-checks its
// pending axes first). F_LATCHED starts the `recovery` sequence, `ok` once it
// runs; F_CONFIG has no fix here (a config) and is reported in what is left.
bool cmdUnalarm(const char*) {
    if (!machineFaults()) { Serial.println("err bad_state"); return true; }
    // The estop's exit is `unstop`: a map retry here would leave its nodes
    // unconfirmed.
    if (estopLatched()) { Serial.println("err estop"); return true; }
    faultsClearEvents();
    if (machineFaults() & F_BUS) {
        const uint16_t down = busDown() & ~busExcluded();
        for (uint8_t n = 1; n <= BUS_ADDR_MAX; n++)
            if (down & (1u << n)) busInclude(n);
    }
    if (machineFaults() & F_BUS) {
        machinePublish();
        Serial.println("err degraded"); return true;
    }
    if (!slotMapComplete()) {
        bool met;
        if (slotMapFromAxes()) { axesMapRetry(); met = slotMapComplete(); }
        else                   met = slotMapRetry();
        if (!met) {
            machinePublish();
            Serial.println("err unmapped"); return true;
        }
    }
    if (machineFaults() & F_LATCHED) {
        if (const char* why = recoveryStart()) {
            machinePublish();
            Serial.printf("err %s\n", why); return true;
        }
    }
    machinePublish();
    // Position is still invalid: run setorigin.
    Serial.printf("ok faults=0x%04x\n", machineFaults());
    return true;
}
