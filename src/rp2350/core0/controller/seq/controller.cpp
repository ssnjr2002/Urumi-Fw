// Controller — see controller.h.

#include <Arduino.h>
#include "controller.h"
#include "../../config/machine_cfg.h"
#include "../../ops/position.h"      // SLOT_NONE
#include "../../ops/axes_map.h"
#include "../../ops/frames.h"
#include "../../ops/machine.h"

void controllerApplyDefaultMap() {
    framesReset();
    if (!machineCfgValid()) {
        machinePublish();                  // F_CONFIG, or IDLE after uncfg
        return;
    }
    controllerSelectDefault();
}

void controllerSelectDefault() {
    if (!machineCfgValid() || (machineFaults() & F_BUS)) return;
    // Quiet: nothing asked for this, so there is no command to answer. The
    // outcome is the state axesMapApply leaves behind. A wrong type in the
    // config is kept pending rather than refused, so it shows as NODE_FAULT.
    const MachineCfg& cfg = machineCfg();
    if (cfg.laser.node) { axesSelectAnchor(/*keepWrongType=*/true, nullptr); return; }
    uint8_t map[4];
    configSlotMap(cfg, cfg.defaultHead, SLOT_NONE, map);
    axesMapApply(map, /*keepWrongType=*/true);
}
