// nodeflash.cpp — the node-flash context's text commands (ops/nodeflash.h).
// Each relays one CMD_BOOT_* to the target and restarts the silence timer.

#include <Arduino.h>
#include <stdlib.h>
#include "table.h"
#include "parse.h"
#include "../ops/nodeflash.h"
#include "../ops/machine.h"
#include "common.h"
#include "../../ipc/core1_rpc.h"

// INVALIDATE erases a page; COMMIT reads the whole image for its CRC.
#define NODEFLASH_INVALIDATE_MS  100
#define NODEFLASH_COMMIT_MS     1500

static uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Pages own the channel while they move.
static bool pagesBusy() {
    if (!nodeflashBusy()) return false;
    Serial.println("err busy");
    return true;
}

static RpcResult bootCmd(uint8_t cmd, const uint8_t* args, uint8_t len,
                         uint16_t timeoutMs, RpcReply* rep) {
    nodeflashTouch();
    RpcRequest req = {};
    req.op        = RPC_OP_NODE;
    req.cmd       = cmd;
    req.node      = nodeflashTarget();
    req.timeoutMs = timeoutMs;
    req.argLen    = len;
    if (len) memcpy(req.args, args, len);
    const RpcResult r = rpcCall(&req, rep, RPC_CALL_TIMEOUT_MS);
    nodeflashTouch();
    return r;
}

static void replyBus(RpcResult r) {
    if (r == RPC_OK) Serial.println("ok");
    else             Serial.printf("node %d %s\n", nodeflashTarget(), rpcResultText(r));
}

// ── nodeflash <id> — open the context on one node ────────────────────────────
bool cmdNodeflash(const char* args) {
    char* end;
    const uint8_t n = parseNode(args, &end);
    if (!n || *end) { Serial.println("err bad_node"); return true; }
    nodeflashOpen(n);
    return true;
}

// ── nodeflash_info — the bootloader's identity and image trailer ─────────────
// Reply [id][version][valid][length u32][crc u32][type].
bool cmdNodeflashInfo(const char* args) {
    if (*args) { Serial.println("err usage"); return true; }
    if (pagesBusy()) return true;
    RpcReply rep;
    const RpcResult r = bootCmd(CMD_BOOT_INFO, nullptr, 0, 0, &rep);
    if (r != RPC_OK) { replyBus(r); return true; }
    if (rep.len < 12) { replyBus(RPC_BAD_REPLY); return true; }
    const uint8_t* p = rep.payload;
    Serial.printf("ok id=%u version=%u valid=%u len=%lu crc=%08lx type=%u\n",
                  p[0], p[1], p[2], (unsigned long)be32(p + 3),
                  (unsigned long)be32(p + 7), p[11]);
    return true;
}

// ── nodeflash_invalidate — wipe the trailer; the node won't run until commit ─
bool cmdNodeflashInvalidate(const char* args) {
    if (*args) { Serial.println("err usage"); return true; }
    if (pagesBusy()) return true;
    RpcReply rep;
    replyBus(bootCmd(CMD_BOOT_INVALIDATE, nullptr, 0, NODEFLASH_INVALIDATE_MS, &rep));
    return true;
}

// ── nodeflash_commit <len> <crc> — check the image and write its trailer ─────
// Numbers in C syntax: decimal, or 0x for hex.
bool cmdNodeflashCommit(const char* args) {
    char* end;
    const uint32_t len = strtoul(args, &end, 0);
    if (pagesBusy()) return true;
    if (end == args) { Serial.println("err usage"); return true; }
    const char* p = end;
    const uint32_t crc = strtoul(p, &end, 0);
    if (end == p || *end) { Serial.println("err usage"); return true; }
    const uint8_t a[8] = {
        (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len,
        (uint8_t)(crc >> 24), (uint8_t)(crc >> 16), (uint8_t)(crc >> 8), (uint8_t)crc,
    };
    RpcReply rep;
    replyBus(bootCmd(CMD_BOOT_COMMIT, a, sizeof a, NODEFLASH_COMMIT_MS, &rep));
    return true;
}

// ── nodeflash_end — close the context, the target's exclusion as on open ─────
bool cmdNodeflashEnd(const char* args) {
    if (*args) { Serial.println("err usage"); return true; }
    nodeflashClose(false);   // drops a page in flight
    Serial.println("ok");
    return true;
}
