#pragma once

// nodeflash.h — the node-flash context: one node held in its bootloader while
// the host reads or writes its application flash (docs/plans/node-bootloader.md,
// branch 4b). Opens from IDLE or ALARM with no context open; closes on
// `nodeflash_end`, an estop, or NODEFLASH_SILENCE_MS without host traffic, and
// puts the target's exclusion back as it was on open (busFlashClose).

#include <stdint.h>
#include "../../ipc/core1_rpc.h"

// How long the host may be silent before the context closes.
#define NODEFLASH_SILENCE_MS 10000

// Prints its own reply: `ok`, `err bad_state`, or `node <id> timeout` when the
// target doesn't reach its bootloader.
void nodeflashOpen(uint8_t n);

// No-op unless the context is open. `quiet` closes without bus traffic.
void nodeflashClose(bool quiet);

// The target while the context is open.
uint8_t nodeflashTarget(void);

// Host traffic for the context: restarts the silence timer.
void nodeflashTouch(void);

// Closes the context on host silence. Each main-loop pass.
void nodeflashTick(void);

// ── pages ─────────────────────────────────────────────────────────────────────
// Writes queue into the two slots of nodeflashPages (ipc/core1_rpc.h) and go to
// the node one at a time; a read pulls pages through slot 0. One kind at a time.

// A page or a read is queued or on the bus.
bool nodeflashBusy(void);

// Pages accepted and not yet written: 0..NODEFLASH_SLOTS.
uint8_t nodeflashPending(void);

// Queue one page for `addr` (page-aligned). False with both slots taken or a
// read running.
bool nodeflashWrite(uint32_t addr, const uint8_t* data);

// Read [start, start + len), both page-aligned. False while busy.
bool nodeflashRead(uint32_t start, uint32_t len);

enum NodeflashEventKind : uint8_t {
    NF_NONE,
    NF_WRITTEN,   // the oldest pending page is on the node
    NF_FAILED,    // a page failed at `addr`, with `result`; pending pages dropped
    NF_DATA,      // a read page: `addr`, `data`
    NF_READ_DONE, // the read range is done: `crc`, CRC-32 over it
};

struct NodeflashEvent {
    NodeflashEventKind kind;
    uint32_t           addr;
    RpcResult          result;
    const uint8_t*     data;
    uint32_t           crc;
};

// Drives the page ops; at most one event per call. Each main-loop pass.
NodeflashEvent nodeflashPoll(void);
