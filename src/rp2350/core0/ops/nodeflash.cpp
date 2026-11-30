// nodeflash.cpp — see nodeflash.h.

#include <Arduino.h>
#include <string.h>
#include "nodeflash.h"
#include "bus.h"
#include "machine.h"
#include "../../ipc/shared_state.h"

// Per chunk: the last chunk of a write waits for the erase and program, ~15 ms.
#define NODEFLASH_CHUNK_MS 50

static uint8_t  s_target;
static bool     s_wasExcluded;
static uint32_t s_lastSeen;

// Writes: s_pending pages, oldest in slot s_head.
static uint8_t  s_head, s_pending;
static uint32_t s_addr[NODEFLASH_SLOTS];

// A read: the next page and the end of the range.
static bool     s_reading;
static uint32_t s_readNext, s_readEnd, s_readCrc;

// The op on Core 1.
static bool     s_inFlight;
static uint16_t s_id;
static uint32_t s_startMs;

static void pagesReset(void) {
    if (s_inFlight) rpcAbandon(s_id);
    s_inFlight = false;
    s_pending  = 0;
    s_reading  = false;
}

void nodeflashOpen(uint8_t n) {
    const uint8_t v = machineView();
    if (machineContext != CTX_IDLE || (v != STATE_IDLE && v != STATE_ALARM)) {
        Serial.println("err bad_state");
        return;
    }
    if (!busFlashOpen(n, &s_wasExcluded)) {
        machinePublish();
        Serial.printf("node %d timeout\n", n);
        return;
    }
    s_target   = n;
    s_lastSeen = millis();
    pagesReset();
    contextOpen(CTX_NODEFLASH);
    Serial.println("ok");
}

void nodeflashClose(bool quiet) {
    if (machineContext != CTX_NODEFLASH) return;
    pagesReset();
    busFlashClose(s_target, s_wasExcluded, quiet);
    contextClose(CTX_NODEFLASH);
}

uint8_t nodeflashTarget(void) { return s_target; }

void nodeflashTouch(void) { s_lastSeen = millis(); }

void nodeflashTick(void) {
    if (machineContext == CTX_NODEFLASH && !nodeflashBusy() &&
        millis() - s_lastSeen > NODEFLASH_SILENCE_MS)
        nodeflashClose(false);
}

// ── pages ─────────────────────────────────────────────────────────────────────

bool nodeflashBusy(void) { return s_inFlight || s_pending || s_reading; }

uint8_t nodeflashPending(void) { return s_pending; }

bool nodeflashWrite(uint32_t addr, const uint8_t* data) {
    if (s_reading || s_pending >= NODEFLASH_SLOTS) return false;
    const uint8_t slot = (s_head + s_pending) % NODEFLASH_SLOTS;
    memcpy(nodeflashPages[slot], data, NODEFLASH_PAGE);
    s_addr[slot] = addr;
    s_pending++;
    nodeflashTouch();
    return true;
}

bool nodeflashRead(uint32_t start, uint32_t len) {
    if (nodeflashBusy()) return false;
    s_reading  = true;
    s_readNext = start;
    s_readEnd  = start + len;
    s_readCrc  = 0xFFFFFFFFu;
    nodeflashTouch();
    return true;
}

static uint32_t crc32Fold(uint32_t crc, const uint8_t* p, uint16_t n) {
    while (n--) {
        crc ^= *p++;
        for (uint8_t k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc;
}

NodeflashEvent nodeflashPoll(void) {
    NodeflashEvent ev = {};
    if (machineContext != CTX_NODEFLASH) return ev;

    if (!s_inFlight) {
        if (!s_pending && s_reading && s_readNext >= s_readEnd) {
            s_reading = false;
            ev.kind = NF_READ_DONE;
            ev.crc  = ~s_readCrc;
            return ev;
        }
        uint8_t op, slot;
        uint32_t addr;
        if (s_pending)      { op = RPC_OP_NODEFLASH_WRITE; slot = s_head; addr = s_addr[s_head]; }
        else if (s_reading) { op = RPC_OP_NODEFLASH_READ;  slot = 0;      addr = s_readNext; }
        else return ev;
        const RpcResult r = rpcNodeflashStart(op, s_target, slot, addr, NODEFLASH_CHUNK_MS, &s_id);
        if (r == RPC_TIMEOUT) return ev;   // another call holds the channel: next pass
        if (r != RPC_OK) {
            ev.kind = NF_FAILED; ev.addr = addr; ev.result = r;
            s_pending = 0; s_reading = false;
            return ev;
        }
        s_inFlight = true;
        s_startMs  = millis();
        return ev;
    }

    RpcReply rep;
    RpcResult r = rpcFinish(s_id, &rep);
    if (r == RPC_PENDING) {
        if (millis() - s_startMs < RPC_CALL_TIMEOUT_MS) return ev;
        rpcAbandon(s_id);   // Core 1 is wedged
        r = RPC_TIMEOUT;
        rep.len = 0;
    }
    s_inFlight = false;
    nodeflashTouch();

    const bool write = s_pending != 0;
    const uint32_t base = write ? s_addr[s_head] : s_readNext;
    if (r != RPC_OK) {
        ev.kind   = NF_FAILED;
        ev.addr   = base + (rep.len >= 2 ? ((uint16_t)rep.payload[0] << 8 | rep.payload[1]) : 0);
        ev.result = r;
        s_pending = 0;
        s_reading = false;
        return ev;
    }
    if (write) {
        s_head = (s_head + 1) % NODEFLASH_SLOTS;
        s_pending--;
        ev.kind = NF_WRITTEN;
        ev.addr = base;
        return ev;
    }
    ev.kind = NF_DATA;
    ev.addr = base;
    ev.data = nodeflashPages[0];
    s_readCrc = crc32Fold(s_readCrc, ev.data, NODEFLASH_PAGE);
    s_readNext += NODEFLASH_PAGE;
    return ev;
}
