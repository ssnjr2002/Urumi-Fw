// rpc_server.cpp — Core 1's side of channel 1. See ipc/core1_rpc.h.
//
// This is core1's control_plane: it was a 236-line switch inside processBus with
// the same disease, every arm hand-packing its own frame and hand-packing its
// own reply into FIFO words. The framing moved to bus/packet.h and the reply
// moved to RpcReply, so what is left here is the part that is actually specific
// to each command: how many argument bytes it carries, and whether its ack is a
// bare ok or a status payload.
#include <Arduino.h>
#include "../ipc/core1_rpc.h"
#include "../ipc/shared_state.h"
#include "bus/packet.h"
#include "emit/emit.h"
#include "common.h"

// Longest frame we build here: [id][cmd][len][payload…][crc].
#define PKT_MAX (3 + RPC_ARG_MAX + 1)

// Reply staging. Every path fills one of these and posts it exactly once, which
// is the property the old code could not state: there, eleven separate sites
// each pushed their own words, and a missed push wedged Core 0 in
// pop_blocking() forever.
static void replyWith(const RpcRequest* req, RpcResult result,
                      const uint8_t* payload, uint8_t len,
                      uint8_t nakReason = 0) {
    RpcReply rep = {};
    rep.id     = req->id;
    rep.cmd    = req->cmd;                 // the REQUEST's opcode, even for a NAK:
                                           // rpcCall asserts the echo, and the
                                           // refusal travels in `result` instead.
    rep.node   = req->node;
    rep.result = result;
    rep.nakReason = nakReason;
    if (payload && len) {
        if (len > RPC_PAYLOAD_MAX) len = RPC_PAYLOAD_MAX;
        memcpy(rep.payload, payload, len);
        rep.len = len;
    }
    rpcServerReply(&rep);
}

// Which commands answer with a status payload ([type][flags][tail…]) rather than
// a bare ack. The node has one serializer (buildNodeStatus), so this is a
// property of the command, not a per-command reply shape.
static bool answersWithStatus(uint8_t cmd) {
    return cmd == CMD_NODE_STATUS || cmd == CMD_DATUM_SET ||
           cmd == CMD_ENGAGE      || cmd == CMD_HOME_LEG ||
           cmd == CMD_PARK_LEG    || cmd == CMD_LEG_ABORT ||
           cmd == CMD_MAKE_SAFE;
}

// Expand a request's argument bytes into the node's on-wire payload.
//
// Only CMD_SERVO_SET differs from a straight copy: the host talks on/off, but
// the node wants a raw angle, so `on` expands to SERVO_ON_ANGLE here. That
// translation stayed on this side because it is a property of the node's wire
// format, not of the operator's vocabulary.
static uint8_t buildPayload(const RpcRequest* req, uint8_t* out) {
    if (req->cmd == CMD_SERVO_SET) {
        out[0] = (req->args[0] >> 4) & 0x0F;                       // channel idx
        out[1] = (req->args[0] & 0x01) ? SERVO_ON_ANGLE : 0;       // angle
        return 2;
    }
    // CMD_PING, CMD_NODE_STATUS, CMD_DATUM_SET, CMD_SWITCH_GET, CMD_BUS_STATS and
    // CMD_MAKE_SAFE carry nothing; the rest carry their argument bytes verbatim.
    if (req->cmd == CMD_PING || req->cmd == CMD_NODE_STATUS ||
        req->cmd == CMD_DATUM_SET || req->cmd == CMD_SWITCH_GET ||
        req->cmd == CMD_BUS_STATS || req->cmd == CMD_MAKE_SAFE) {
        return 0;
    }
    uint8_t n = req->argLen;
    if (n > RPC_ARG_MAX) n = RPC_ARG_MAX;
    memcpy(out, req->args, n);
    return n;
}

// Fold an energisation fact out of a CONFIRMED reply into nodeEnabled.
//
// Core 1 is the sole writer of that mask (ipc/shared_state.h) and this is the
// only place a bus transaction produces one, so every path that could learn it
// -- enable, disable, axes_enable's per-node relay, bind-time ENGAGE, a nodestat
// poll, a homing leg -- funnels through here. Core 0 used to do this at four
// separate call sites, each keying on the slot and each ASSUMING success:
// cmdEnable discarded the RpcResult entirely and set the bit even on a timeout.
//
// Two evidence kinds, because the node answers CMD_ENABLE/CMD_DISABLE with a
// bare ack (node/dispatch.cpp) and everything else with a status payload:
//   ack     -> the command we sent IS the fact, since the node acked doing it
//   status  -> read NODE_FLAG_ENABLED, the node's own live self-report
//
// ONLY CONFIRMED REPLIES WRITE. A timeout or a NAK leaves the mask alone rather
// than guessing in either direction -- see busStopAll() in bus/packet.cpp for
// what that costs and why it is still the honest choice.
//
// Decoded rather than peeking buf[1]: core1_rpc.h keeps the NS_* offsets inside
// that module, and nodeStatusDecode is a pure function either core may call.
static void noteEnabled(const RpcRequest* req, const uint8_t* buf, uint8_t rxLen) {
    if (req->node > BUS_ADDR_MAX) return;
    const uint16_t bit = 1u << req->node;

    if (req->cmd == CMD_ENABLE)  { nodeEnabled |=  bit; return; }
    if (req->cmd == CMD_DISABLE) { nodeEnabled &= ~bit; return; }

    if (!answersWithStatus(req->cmd)) return;
    NodeStatus ns;
    if (!nodeStatusDecode(buf, rxLen, &ns)) return;
    if (ns.flags & NODE_FLAG_ENABLED) nodeEnabled |=  bit;
    else                              nodeEnabled &= ~bit;
}

// One node transaction: build, send, wait, reply.
static void serveNodeCmd(const RpcRequest* req) {
    // Broadcast: one frame to every node, answered by none. RPC_OK here means
    // "the frame went out", NOT "the nodes acted" — nothing on this path can
    // know the latter, and rpcNodeCmd's contract says so.
    //
    // TODO(verify): follow with a per-node CMD_NODE_STATUS poll and check
    // NODE_FLAG_ENABLED to turn this into a real result. What to do about a node
    // that answers with the wrong state — retry, fault mask, alarm — is still
    // undecided, so today the broadcast is fire-and-forget and the estop path
    // keeps its serial CMD_DISABLE sweep as the actual guarantee.
    if (req->node == BUS_ADDR_BROADCAST) {
        busQuiesce();
        const bool sent = sendBroadcast(req->cmd);
        // Asymmetric on purpose, and in the direction that is safe to be wrong
        // in -- the doctrine cmdBusEnable used to carry on Core 0, now applied
        // where the frame actually goes out. OFF clears the whole mask: if a
        // node missed the frame we under-claim, and the operator is told less is
        // armed than is. ON touches NOTHING: motion gates on these bits, so
        // believing a node armed when it never heard us is the direction that
        // moves a machine that is not ready. `axes_enable on` relays per node
        // and gets an ack for each; that is what actually arms the map.
        if (sent && req->cmd == CMD_DISABLE) nodeEnabled = 0;
        replyWith(req, sent ? RPC_OK : RPC_BAD_REPLY, nullptr, 0);
        return;
    }

    uint8_t pkt[PKT_MAX];
    uint8_t payload[RPC_ARG_MAX];
    const uint8_t plen = buildPayload(req, payload);

    pkt[0] = req->node;
    pkt[1] = req->cmd;
    pkt[2] = plen;
    memcpy(&pkt[3], payload, plen);

    busQuiesce();
    sendPacket(pkt, 3 + plen + 1);

    // CMD_PING is the one command whose answer is a DIFFERENT opcode.
    const uint8_t expect = (req->cmd == CMD_PING) ? CMD_PONG : req->cmd;

    uint8_t buf[RPC_PAYLOAD_MAX];
    uint8_t gotCmd = 0;
    const uint32_t timeout = req->timeoutMs ? req->timeoutMs : RESPONSE_TIMEOUT_MS;
    const uint8_t rxLen = receivePacket(req->node, expect, buf, sizeof buf, timeout, &gotCmd);

    if (rxLen == 0xFF) { replyWith(req, RPC_TIMEOUT, nullptr, 0); return; }

    // The node refused. Payload is [orig_cmd][reason]; a NAK too short to carry
    // one is still a refusal, just an unattributed one, so report it as a NAK
    // with no reason rather than downgrading it to BAD_REPLY — the fact worth
    // having here is "it is there and it said no".
    if (gotCmd == CMD_NAK) {
        replyWith(req, RPC_NAK, nullptr, 0, rxLen >= 2 ? buf[1] : 0);
        return;
    }

    // A status-bearing command that came back too short to be a status is a node
    // talking a protocol we do not know — reportable now that RPC_BAD_REPLY
    // exists, where the old one-bit result had to call it a timeout.
    if (answersWithStatus(req->cmd) && rxLen < 2) {
        replyWith(req, RPC_BAD_REPLY, nullptr, 0);
        return;
    }
    noteEnabled(req, buf, rxLen);      // confirmed — fold in what it told us
    replyWith(req, RPC_OK, buf, rxLen);
}

// Bus tries per read chunk. A read is idempotent; a write chunk is not (the
// node appends in order), so a failed write fails the page and Core 0 resends
// it from offset 0.
#define NODEFLASH_READ_TRIES 3

// One CMD_BOOT_WRITE or CMD_BOOT_READ chunk: [addr u32][data… | n]. A read's
// reply must echo the address and carry exactly n bytes.
static RpcResult nodeflashChunk(const RpcRequest* req, bool write, uint32_t addr,
                                uint8_t* data, uint8_t n, uint8_t* nak) {
    uint8_t pkt[3 + 4 + NODEFLASH_CHUNK + 1];
    pkt[0] = req->node;
    pkt[1] = req->cmd;
    pkt[3] = (uint8_t)(addr >> 24);
    pkt[4] = (uint8_t)(addr >> 16);
    pkt[5] = (uint8_t)(addr >>  8);
    pkt[6] = (uint8_t)(addr);
    uint8_t plen = 4;
    if (write) { memcpy(&pkt[7], data, n); plen += n; }
    else       { pkt[7] = n; plen += 1; }
    pkt[2] = plen;

    busQuiesce();
    sendPacket(pkt, 3 + plen + 1);

    const uint32_t timeout = req->timeoutMs ? req->timeoutMs : RESPONSE_TIMEOUT_MS;
    uint8_t buf[4 + NODEFLASH_CHUNK];
    uint8_t gotCmd = 0;
    const uint8_t rxLen = receivePacket(req->node, req->cmd, buf, sizeof buf,
                                        timeout, &gotCmd);
    if (rxLen == 0xFF) return RPC_TIMEOUT;
    if (gotCmd == CMD_NAK) { *nak = rxLen >= 2 ? buf[1] : 0; return RPC_NAK; }
    if (write) return RPC_OK;
    if (rxLen != 4 + n || memcmp(buf, &pkt[3], 4) != 0) return RPC_BAD_REPLY;
    memcpy(data, &buf[4], n);
    return RPC_OK;
}

static void serveNodeflash(const RpcRequest* req) {
    const bool     write = (req->op == RPC_OP_NODEFLASH_WRITE);
    const uint8_t  slot  = req->args[0];
    const uint32_t base  = ((uint32_t)req->args[1] << 24) | ((uint32_t)req->args[2] << 16) |
                           ((uint32_t)req->args[3] <<  8) |  (uint32_t)req->args[4];
    if (req->argLen != 5 || slot >= NODEFLASH_SLOTS) {
        replyWith(req, RPC_BAD_REPLY, nullptr, 0);
        return;
    }
    uint8_t* page = nodeflashPages[slot];

    for (uint16_t off = 0; off < NODEFLASH_PAGE; off += NODEFLASH_CHUNK) {
        const uint8_t n = (NODEFLASH_PAGE - off < NODEFLASH_CHUNK)
                        ? (uint8_t)(NODEFLASH_PAGE - off) : NODEFLASH_CHUNK;
        RpcResult r = RPC_TIMEOUT;
        uint8_t nak = 0;
        uint8_t tries = write ? 1 : NODEFLASH_READ_TRIES;
        // The estop sweep waits on this op: stop between chunks rather than
        // finish a page nobody will use.
        while (!estopRequested && tries--) {
            r = nodeflashChunk(req, write, base + off, page + off, n, &nak);
            if (r == RPC_OK || r == RPC_NAK) break;
        }
        if (r != RPC_OK) {
            const uint8_t at[2] = { (uint8_t)(off >> 8), (uint8_t)off };
            replyWith(req, r, at, sizeof at, nak);
            return;
        }
    }
    replyWith(req, RPC_OK, nullptr, 0);
}

bool rpcServerPoll(void) {
    RpcRequest req;
    if (!rpcServerTake(&req)) return false;

    switch (req.op) {
        case RPC_OP_STEP_DEBUG: {
            // Fire-and-forget: no reply, and Core 0 is not waiting on one.
            const uint8_t  slot = req.args[0];
            const uint16_t sps  = (uint16_t)((req.args[1] << 8) | req.args[2]);
            const int32_t  steps = (int32_t)(((uint32_t)req.args[3] << 24) |
                                             ((uint32_t)req.args[4] << 16) |
                                             ((uint32_t)req.args[5] <<  8) |
                                              (uint32_t)req.args[6]);
            emitDebugSteps(slot, sps, steps);
            return true;
        }
        case RPC_OP_PROBE_LEG: {
            // Unpack, run, reply. Nothing here interprets the leg -- which leg of
            // four it is and what its failure costs are Core 0's, exactly as this
            // server does not know seek from retract for CMD_HOME_LEG.
            const uint8_t* a = req.args;
            ProbeLegReq rq;
            rq.zSlot      = a[0];
            rq.vacSlot    = a[1];
            rq.vacNode    = a[2];
            rq.dir        = a[3];
            rq.startUs    = (uint16_t)((a[4]  << 8) | a[5]);
            rq.ceilUs     = (uint16_t)((a[6]  << 8) | a[7]);
            rq.rampSteps  = (uint16_t)((a[8]  << 8) | a[9]);
            rq.pollDiv    = a[10];
            rq.maxSteps   = ((uint32_t)a[11] << 24) | ((uint32_t)a[12] << 16) |
                            ((uint32_t)a[13] <<  8) |  (uint32_t)a[14];
            rq.deadlineUs = (uint16_t)((a[15] << 8) | a[16]);
            rq.confirmPolls = a[17];
            rq.retryLimit   = a[18];
            rq.retract      = a[19];

            ProbeLegOut res;
            emitProbeLeg(&rq, &res);

            const uint32_t st = (uint32_t)res.steps;
            const uint8_t payload[7] = {
                res.cause, res.retries, res.level,
                (uint8_t)(st >> 24), (uint8_t)(st >> 16),
                (uint8_t)(st >>  8), (uint8_t)(st),
            };
            // RPC_OK means "the leg ran and here is what happened", never "the
            // probe succeeded" -- the outcome is in the payload. Conflating the
            // two would make a BUDGET failure indistinguishable from a bus
            // fault at the one call site that has to tell them apart.
            replyWith(&req, RPC_OK, payload, sizeof(payload));
            return true;
        }
        case RPC_OP_NODEFLASH_WRITE:
        case RPC_OP_NODEFLASH_READ:
            serveNodeflash(&req);
            return true;
        case RPC_OP_NODE:
        default:
            serveNodeCmd(&req);
            return true;
    }
}
