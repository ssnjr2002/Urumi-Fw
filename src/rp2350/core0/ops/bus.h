#pragma once
#include <stdint.h>

// bus.h — which nodes are on the bus. Two flags per bus id (bit n = id n):
//
//   down      a failed include, or a node found in its bootloader at runtime;
//             cleared only by a successful include.
//   excluded  bus_exclude, and at boot every id not included; cleared by a
//             successful include. Commands to an excluded node answer
//             `excluded`, make-safe exempt.
//
// Included is neither: only an included node is usable, and nodes join only
// through busInclude. Touched is derived: the node is in nodeEnabled or holds
// a slot, bound or fenced; it is what `stop` makes safe.
//
// F_BUS (busDegraded): a node down, not excluded, and named by the config or
// touched.

// Why a node is down; DOWN_NONE when it is not.
enum BusDown : uint8_t {
    DOWN_NONE = 0,
    DOWN_TIMEOUT,       // no answer: absent, unplugged, or no identity
    DOWN_NO_IMAGE,      // the bootloader NAKed RUN
    DOWN_CRASH,         // back in its bootloader after a good RUN
    DOWN_RESET,         // found in its bootloader at runtime
    DOWN_UNSUPPORTED,   // NAKed ENTER_BOOT: an application older than the bootloader
};

const char* busDownText(BusDown d);

// Boot sequence, after Core 1 is released: include every node the config names
// and every touched node that was included; ENTER_BOOT every other touched
// node; exclude every other id.
void busBoot(void);

// Restart node `n` through its bootloader and include it: GET_TYPE; an
// application is made safe and sent to ENTER_BOOT; then RUN (up to three) and
// make-safe. Returns DOWN_NONE when included, else the reason it is now down;
// an excluded id stays excluded. The caller checks `n` is down or excluded and
// the bus is free.
BusDown busInclude(uint8_t n);

// Exclude included or down nodes: make-safe (a slot is fenced if unconfirmed),
// datum void. Returns false, changing nothing, if a bit in `ids` is neither.
bool busExclude(uint16_t ids);

// The node-flash context's target (ops/nodeflash.h). Open records whether `n`
// was excluded, excludes it, lifts it from the RPC exclusion mask, and brings
// it into its bootloader; false if it doesn't get there, the masks restored.
// Close puts the exclusion back: an excluded id stays excluded; an included or
// down one is included again, restarting it, or with `quiet` (the estop, no
// bus traffic) is marked down `reset` for the operator to include.
bool busFlashOpen(uint8_t n, bool* wasExcluded);
void busFlashClose(uint8_t n, bool wasExcluded, bool quiet);

// Fold in nodes the relay found in their bootloader (down, `reset`); when
// F_BUS rises, tear down what runs. Each main-loop pass.
void busTick(void);

bool     busDegraded(void);
uint16_t busDown(void);
uint16_t busExcluded(void);
uint16_t busIncluded(void);
inline bool busIncludes(uint8_t id) { return id < 16 && (busIncluded() >> id) & 1u; }
uint16_t busTouched(void);
BusDown  busDownReason(uint8_t n);
