// Core 0 data plane: binary ingest for the USB CDC stream.
//
// One byte-dispatcher (dataPlaneConsume) serves two receivers, selected by the
// leading magic byte and tracked in rxKind (docs/reference/packets.md):
//   RX_PACKET  — BEZIER (0xAD), 62 bytes; LAYER_HDR (0xA1), 20 bytes; JOB_HDR
//                (0xB8), 17 bytes; TOOL_HDR (0xB9), 21 bytes; continuous jog
//                (0xAF), 7 bytes; NODEFLASH_PAGE (0xBD), 520 bytes;
//                NODEFLASH_READ (0xBE), 10 bytes
//   RX_CFG     — config write (0xB0), a variable-length transfer
//   (CFG_GET 0xB1 is answered inline — no receive state)
//
// Packet layouts: usb_protocol.h. Every packet is magic first, CRC8 last over
// the rest, with a rolling seq byte at a per-magic offset.
//
// CFG_SET transfer layout (after the 0xB0 magic):
//   [0..3]   length  uint32 LE  (1..CFG_MAX_BYTES)
//   [4..7]   crc32   uint32 LE  (host CRC32 of the payload)
//   [8..]    payload  <length> bytes  → staged, CRC folded incrementally

#include <Arduino.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "../ipc/shared_state.h"
#include "usb_protocol.h"
#include "hardware/sync.h"
#include "data_plane.h"
#include "config/config_store.h"
#include "config/machine_cfg.h"
#include "ops/axes_map.h"
#include "ops/bus.h"
#include "ops/frames.h"
#include "ops/position.h"          // originValid
#include "ops/layer.h"
#include "ops/mesh.h"
#include "ops/tools.h"
#include "ops/cjog.h"
#include "ops/nodeflash.h"
#include "cmd/gate.h"           // stateName
#include "ops/machine.h"           // jobAbort
#include "controller/seq/toolchange.h"
#include "controller/seq/place.h"
#include "planner/queue.h"
#include "host_watch.h"
#include <planner/bezier.h>

// ─── Receiver dispatch ────────────────────────────────────────────────────────

enum RxKind : uint8_t { RX_NONE, RX_PACKET, RX_CFG };
static RxKind rxKind = RX_NONE;

// ─── Packet (BEZIER / jog) state ───────────────────────────────────────────────

static uint8_t  pktBuf[NODEFLASH_PAGE_SIZE];  // the largest packet
static uint16_t pktIdx      = 0;
static uint16_t pktSize     = 0;   // set from the magic by the dispatcher
static uint32_t pktLastMs   = 0;   // millis() of last packet byte — inter-byte timeout
static uint8_t  expectedSeq = 0;   // next wire seq we will execute;
                                   // also the cumulative ACK value (see sendAck)
static uint8_t  pendingAcks = 0;   // accepted packets not yet confirmed on the wire

// ─── CFG_SET receive state ────────────────────────────────────────────────────

static uint8_t  cfgHdr[8];         // length(4) + crc32(4)
static uint8_t  cfgHdrIdx  = 0;
static uint32_t cfgLen     = 0;    // expected payload length
static uint32_t cfgCrc     = 0;    // host-declared CRC32
static uint32_t cfgRxCnt   = 0;    // payload bytes received so far
static uint32_t cfgRunCrc  = 0;    // incremental CRC32 accumulator (pre-final-XOR)
static uint32_t cfgLastMs  = 0;    // millis() of last CFG byte — inter-byte timeout

static inline uint32_t crc32Byte(uint32_t crc, uint8_t b) {
    crc ^= b;
    for (uint8_t k = 0; k < 8; k++)
        crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    return crc;
}

// ─── ACK / NACK ───────────────────────────────────────────────────────────────

static void flushAck() {                        // cumulative stream ACK
    // Byte 1 is expectedSeq — the next wire seq we want, i.e. "I have accepted
    // every packet with a lower seq" (TCP-style cumulative ACK). Because it is
    // cumulative, ONE frame confirms every packet accepted since the last flush;
    // that is what makes coalescing free rather than a tradeoff. The host
    // advances its window to this point, so a lost ACK self-heals via the next
    // one. Byte 2 is reserved (0).
    //
    // One Serial.write of the whole frame, not three: USB CDC costs per
    // transaction, and a partial frame must never be able to interleave.
    pendingAcks = 0;
    const uint8_t frame[3] = { MSEG_ACK, expectedSeq, 0x00 };
    Serial.write(frame, sizeof(frame));
}

// Accept-path ACK. Deferred — flushed when the input drains (dataPlaneTick),
// when ACK_COALESCE_MAX pile up, or immediately by anything that must not be
// reordered behind them.
static inline void markAck() {
    if (++pendingAcks >= ACK_COALESCE_MAX) flushAck();
}

// The NACK frame: [magic] [reason] [len] [text] [CRC8]. `fmt` (printf) words the
// check that failed, on a refusal that ends the job; nullptr for none. Text
// past NACK_TEXT_MAX is cut.
static void vsendNack(uint8_t reason, const char* fmt, va_list ap) {
    // Ordering matters more than latency here: a NACK rewinds the host's window,
    // so any ACK earned before it must land first. Otherwise the host applies a
    // rewind and then an advance past it, and re-skips packets it just resent.
    if (pendingAcks) flushAck();
    uint8_t frame[3 + NACK_TEXT_MAX + 1 + 1];   // + 1 for vsnprintf's NUL
    uint8_t len = 0;
    if (fmt) {
        const int n = vsnprintf((char*)&frame[3], NACK_TEXT_MAX + 1, fmt, ap);
        len = n < 0 ? 0 : n > NACK_TEXT_MAX ? NACK_TEXT_MAX : (uint8_t)n;
    }
    frame[0] = MSEG_NACK;
    frame[1] = reason;
    frame[2] = len;
    frame[3 + len] = crc8(frame, 3 + len);
    Serial.write(frame, 4 + len);
}

static void reattach();

static void sendNack(uint8_t reason, const char* fmt = nullptr, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsendNack(reason, fmt, ap);
    va_end(ap);
}

static void cjogReply(uint8_t r);               // Continuous jog, below

static void sendCfgRdy()         { Serial.write(CFG_RDY); }   // header ok — send payload
static void sendCfgAck()           { Serial.write(CFG_ACK); }   // committed
static void sendCfgNack(uint8_t r) { Serial.write(CFG_NACK); Serial.write(r); }

static void acceptBezier();
static void acceptLayer();
static void acceptJobHdr();
static void acceptToolHdr();
static void acceptCjog();
static void acceptNodeflash();

// ─── Packet state machine ─────────────────────────────────────────────────────
// Receives bytes [1..pktSize-1]; byte [0] (magic) was stored by the dispatcher.

static void feedPacket(uint8_t b) {
    pktBuf[pktIdx++] = b;
    pktLastMs = millis();

    if (pktIdx < pktSize) return;               // still accumulating

    rxKind = RX_NONE;                           // packet complete (any outcome)
    pktIdx = 0;

    uint8_t expected = crc8(pktBuf, pktSize - 1);
    if (pktBuf[pktSize - 1] != expected) {
        if (pktBuf[0] == CJOG_MAGIC) cjogReply(MSEG_NACK_CRC);
        else                         sendNack(MSEG_NACK_CRC);
        return;
    }

    // Before the abort barrier: a direction change brakes with it raised.
    if (pktBuf[0] == CJOG_MAGIC) { acceptCjog(); return; }
    // Its own context, outside the job's barriers.
    if (pktBuf[0] == NODEFLASH_PAGE_MAGIC || pktBuf[0] == NODEFLASH_READ_MAGIC) {
        acceptNodeflash();
        return;
    }

    // Abort is a barrier — reject everything until the machine reaches IDLE,
    // with a reason distinct from BAD_STATE so the host waits and reopens rather
    // than surfacing an error.
    if (abortRequested || (machineContext == CTX_JOB && jobReason == JOB_ABORTING)) {
        sendNack(MSEG_NACK_ABORTING);
        return;
    }

    // A closed session takes nothing until the job's own JOB_HDR reattaches it.
    if (const char* why = hostWatchRefusal()) {
        if (pktBuf[0] != JOB_HDR_MAGIC) { sendNack(MSEG_NACK_CONN_LOST, "%s", why); return; }
        if (pktBuf[BEZIER_SEQ_OFFSET] != expectedSeq) { flushAck(); return; }
        reattach();
        return;
    }

    // A job holding for a tool change takes nothing until it is back, except a
    // layer header in TOOL_WAIT, which may bring it back.
    const bool layer = pktBuf[0] == LAYER_HDR_MAGIC;
    if (toolChangeHolding() && !(layer && toolChangeWaiting())) {
        sendNack(MSEG_NACK_TOOL_CHANGE);
        return;
    }

    // A job header opens a job from IDLE and a layer header resumes a paused one;
    // the planner's admit narrows JOB to the reasons that take records.
    const uint8_t st = machineView();
    if (st == STATE_JOB && jobReason == JOB_PAUSED && !layer) { sendNack(MSEG_NACK_PAUSED); return; }
    if (st != STATE_IDLE && st != STATE_JOB)        { sendNack(MSEG_NACK_BAD_STATE, "%s", stateName(st)); return; }

    // Duplicate guard: the seq byte carries the host's rolling 8-bit seq. After a
    // NACK the host rewinds (Go-Back-N) and may resend packets we already
    // accepted; executing them again would duplicate motion — a permanent
    // position offset. A seq we are not expecting is a stale retransmit: ACK it
    // (so the host's window advances) but do not execute. The host resets this
    // counter with SEQRESET before each stream.
    if (pktBuf[BEZIER_SEQ_OFFSET] != expectedSeq) {
        flushAck();     // immediate: this duplicate ACK is the host's resync signal
        return;
    }

    switch (pktBuf[0]) {
        case LAYER_HDR_MAGIC: acceptLayer();   break;
        case JOB_HDR_MAGIC:   acceptJobHdr();  break;
        case TOOL_HDR_MAGIC:  acceptToolHdr(); break;
        default:              acceptBezier();  break;
    }
}

// ─── The job's headers ────────────────────────────────────────────────────────

static uint8_t     preCount, preSeen;          // this job's tool headers: promised, ACKed
static uint32_t    jobId;                      // the open job's JOB_HDR id
static uint8_t     preIds[JOB_MAX_TOOLS];
static OriginRange preX, preY;                 // the valid work origins so far
static float       preBox[4];                  // xmin, xmax, ymin, ymax over the tools so far
static uint8_t     curTool, curHead;           // the last opened layer's

static bool      heldLayer;                    // a new LAYER_HDR waiting on its TOOL_HDR
static bool      reattachHeld;                 // reattached into a tool hold; its next TOOL_WAIT header is refused
// A layer's tool-header box, job XY, kept by layer number: the layer last
// opened, and the one a tool change holds for. A layer resumed by its header
// alone is checked against its own box.
struct LayerBox { bool known; uint16_t no; float b[4]; };
static LayerBox openBox, changeBox;
static LayerHdr  heldHdr;
static uint16_t  heldNo;
static uint32_t  heldRecord;

static bool inPreflight() { return machineContext == CTX_JOB && jobReason == JOB_PREFLIGHT; }

// Any preflight refusal ends the session; the host fixes the job and starts over.
static void preflightFail(uint8_t reason, const char* fmt = nullptr, ...) {
    plannerClosePreflight();
    va_list ap;
    va_start(ap, fmt);
    vsendNack(reason, fmt, ap);
    va_end(ap);
}

static const char* axisName(uint8_t k) { return k ? "y" : "x"; }

// A planner refusal as a NACK. `contour` is what PQ_BAD_CURVE means here: a
// layer header inside a contour, else a record's curve.
static void plannerNack(PlannerQueueResult r, bool contour) {
    switch (r) {
        case PQ_FULL:       sendNack(MSEG_NACK_FULL); return;
        case PQ_BAD_CURVE:  if (contour) sendNack(MSEG_NACK_ORDER, "layer inside a contour");
                            else         sendNack(MSEG_NACK_BAD_CURVE, "curve fails its checks");
                            return;
        case PQ_SOFT_LIMIT: sendNack(MSEG_NACK_OUT_OF_RANGE, "%s", plannerSoftLimitWhy()); return;
        case PQ_NO_JOB:     sendNack(MSEG_NACK_ORDER, "no layer open"); return;
        case PQ_NO_RESUME:  sendNack(MSEG_NACK_NO_RESUME); return;
        case PQ_NOT_HOMED:  sendNack(MSEG_NACK_NOT_HOMED, "a axis not homed, home a"); return;
        case PQ_NO_CONFIG:  sendNack(MSEG_NACK_NO_CONFIG, "no machine config, upload one"); return;
        case PQ_NO_LIMITS:  sendNack(MSEG_NACK_NO_CONFIG, "feed or accel is 0 in config"); return;
        case PQ_NO_FEED:    sendNack(MSEG_NACK_NO_CONFIG, "record before any feed"); return;
        default:            sendNack(MSEG_NACK_BAD_STATE, "job is stopping"); return;
    }
}

static uint32_t hdrId() {
    return (uint32_t)pktBuf[3] | (uint32_t)pktBuf[4] << 8 | (uint32_t)pktBuf[5] << 16 | (uint32_t)pktBuf[6] << 24;
}

// The open job's JOB_HDR again, after its session closed: the session opens
// and the job stays where it is, mid-move included. Nothing of the opening
// runs.
static void reattach() {
    const uint32_t id = hdrId();
    if (id != jobId) { sendNack(MSEG_NACK_JOB_MISMATCH, "%08lx", (unsigned long)id); return; }
    hostWatchReattached();
    reattachHeld = toolChangeHolding();
    expectedSeq++;
    markAck();
}

static void acceptJobHdr() {
    if (const uint8_t st = machineView(); st != STATE_IDLE) { sendNack(MSEG_NACK_BAD_STATE, "%s", stateName(st)); return; }
    if (!machineCfgValid()) { sendNack(MSEG_NACK_NO_CONFIG, "no machine config, upload one"); return; }
    const MachineCfg& c = machineCfg();
    const CfgAxis* axes[2] = { &c.x, &c.y };
    // By node, as Z below: the job selects for itself, so X and Y may be unmapped here.
    for (uint8_t k = 0; k < 2; k++)
        if (!originValid(axes[k]->node.id)) { sendNack(MSEG_NACK_NOT_HOMED, "%s not homed, home %s", axisName(k), axisName(k)); return; }
    // Placement parks every Z and points with the laser.
    for (uint8_t h = 0; h < c.headCount; h++) {
        const CfgNode& z = c.heads[h].z.node;
        if (busIncludes(z.id) && !originValid(z.id)) { sendNack(MSEG_NACK_NOT_HOMED, "head %u z not homed, home z", h); return; }
    }
    if (c.laser.node) {
        const uint16_t bit = 1u << c.laser.node;
        if (busExcluded() & bit) { sendNack(MSEG_NACK_TOOL_UNAVAILABLE, "laser node %u excluded", c.laser.node); return; }
        if (busDown() & bit)     { sendNack(MSEG_NACK_TOOL_UNAVAILABLE, "laser node %u down", c.laser.node); return; }
    }
    for (uint8_t k = 0; k < 2; k++) {
        if (!axes[k]->softLimits) {
            sendNack(MSEG_NACK_NO_CONFIG, "%s soft limits off in config", axisName(k));
            return;
        }
    }
    const uint8_t count = pktBuf[15];
    if (pktBuf[1] != JOB_HDR_VERSION) { sendNack(MSEG_NACK_BAD_FIELD, "version %u", pktBuf[1]); return; }
    if (count < 1 || count > JOB_MAX_TOOLS) { sendNack(MSEG_NACK_BAD_FIELD, "tool count %u", count); return; }
    switch (plannerOpenJob()) {
        case PQ_OK:        break;
        case PQ_NO_CONFIG: sendNack(MSEG_NACK_NO_CONFIG, "no machine config, upload one"); return;
        default:
            // In IDLE, so the ring refused: a jog still owns it.
            if (machineMoving()) sendNack(MSEG_NACK_BUSY);
            else                 sendNack(MSEG_NACK_BAD_STATE, "planner busy, try again");
            return;
    }
    jobId = hdrId();
    reattachHeld = false;
    preCount = count;
    preSeen = 0;
    preX = preY = { -INFINITY, INFINITY };
    preBox[0] = preBox[2] = INFINITY;
    preBox[1] = preBox[3] = -INFINITY;
    heldLayer = false;
    openBox.known = changeBox.known = false;
    expectedSeq++;
    markAck();
}

// Tool `tool` on `head`, its bbox [bmin, bmax] on axis k: the work origins it
// allows, inside the work area if there is one.
static bool toolOrigins(uint8_t k, uint8_t tool, uint8_t head, float bmin, float bmax, OriginRange* out) {
    const MachineCfg& c = machineCfg();
    float lo, hi, dx, dy, blade, off;
    if (!configAxisRange(k ? c.y : c.x, &lo, &hi) || !framesTipOffset(&dx, &dy, head, tool)) return false;
    framesBlade(&blade, &off, head, tool);
    *out = layerOrigins(lo, hi, bmin, bmax, k ? dy : dx, blade);
    const CfgWorkArea& w = c.workArea;
    if (w.present) {
        bool high;
        layerOriginsNarrow(out, layerOrigins(k ? w.yMin : w.xMin, k ? w.yMax : w.xMax, bmin, bmax, 0, blade), &high);
    }
    return true;
}

// A work point's tip inside the work area, its blade included. The tolerance
// is for a job placed against the border.
static bool inWorkArea(float wx, float wy) {
    const CfgWorkArea& w = machineCfg().workArea;
    if (!w.present) return true;
    float blade, off;
    framesBlade(&blade, &off);
    const float margin = blade - 0.01f;
    const float x = wx + framesWork(SLOT_X), y = wy + framesWork(SLOT_Y);
    return x >= w.xMin + margin && x <= w.xMax - margin && y >= w.yMin + margin && y <= w.yMax - margin;
}

// Why the tool's power node can't be used, or nullptr: it answers on the bus.
static const char* powerUnavailable(const CfgPower& p) {
    if (!p.node.id) return nullptr;
    const uint16_t bit = 1u << p.node.id;
    if (busExcluded() & bit) return "excluded";
    if (busDown() & bit)     return "down";
    return nullptr;
}

// Refuse tool `t` on `head` with TOOL_UNAVAILABLE if it can't run there; true
// if refused, including when its power node is down or excluded.
static bool nackHeadFit(const MachineCfg& c, const CfgTool& t, uint8_t head, bool pre) {
    if (head >= c.headCount) {
        if (pre) preflightFail(MSEG_NACK_TOOL_UNAVAILABLE, "head %u not in config", head);
        else     sendNack(MSEG_NACK_TOOL_UNAVAILABLE, "head %u not in config", head);
        return true;
    }
    if (!layerHeadFits(c, t, head)) {
        if (pre) preflightFail(MSEG_NACK_TOOL_UNAVAILABLE, "head %u has no a axis", head);
        else     sendNack(MSEG_NACK_TOOL_UNAVAILABLE, "head %u has no a axis", head);
        return true;
    }
    if (const char* why = powerUnavailable(t.power)) {
        if (pre) preflightFail(MSEG_NACK_TOOL_UNAVAILABLE, "power node %u %s", t.power.node.id, why);
        else     sendNack(MSEG_NACK_TOOL_UNAVAILABLE, "power node %u %s", t.power.node.id, why);
        return true;
    }
    return false;
}

// A preflight TOOL_HDR: the tool can run on its head, and some origin keeps its
// bbox and the anchor (the job's preview) in range.
static void preflightTool(uint8_t id, uint8_t head, const float* box) {
    const MachineCfg& c = machineCfg();
    const CfgTool* t = configTool(c, id);
    if (!t) { preflightFail(MSEG_NACK_TOOL_UNKNOWN, "tool %u", id); return; }
    for (uint8_t i = 0; i < preSeen; i++)
        if (preIds[i] == id) { preflightFail(MSEG_NACK_TOOL_LIST, "tool %u twice", id); return; }
    if (nackHeadFit(c, *t, head, true)) return;
    // A tool change turns an `unlockRange` head's A to 0; these tools cut with A.
    const CfgHead& hd = c.heads[head];
    if (busIncludes(hd.a.node.id) && !originValid(hd.a.node.id) &&
        (configUnlockRange(hd) > 0 || t->tangential || t->chamberCount > 0)) {
        preflightFail(MSEG_NACK_NOT_HOMED, "head %u a not homed, home a", head);
        return;
    }
    for (uint8_t k = 0; k < 2; k++) {
        OriginRange tip;
        float lo, hi;
        const float bmin = box[2 * k], bmax = box[2 * k + 1];
        if (!toolOrigins(k, id, head, bmin, bmax, &tip) ||
            !configAxisRange(k ? c.y : c.x, &lo, &hi)) {
            preflightFail(MSEG_NACK_OUT_OF_RANGE, "%s no origin fits tool %u", axisName(k), id);
            return;
        }
        OriginRange& r = k ? preY : preX;
        bool high;
        const bool fits = layerOriginsNarrow(&r, tip, &high) &&
                          layerOriginsNarrow(&r, layerOrigins(lo, hi, bmin, bmax, 0, 0), &high);
        if (!fits) {
            preflightFail(MSEG_NACK_OUT_OF_RANGE, "%s past %s with tool %u", axisName(k), high ? "max" : "min", id);
            return;
        }
    }
    for (uint8_t i = 0; i < 2; i++) {
        preBox[2 * i]     = fminf(preBox[2 * i], box[2 * i]);
        preBox[2 * i + 1] = fmaxf(preBox[2 * i + 1], box[2 * i + 1]);
    }
    preIds[preSeen++] = id;
    if (preSeen == preCount) {
        if (!plannerJobSwap(JOB_PREFLIGHT, JOB_PLACE)) {   // unreachable: nothing moves in preflight
            preflightFail(MSEG_NACK_BAD_STATE, "preflight ended early");
            return;
        }
        placeBegin(preX, preY, preBox);
    }
    expectedSeq++;
    markAck();
}

static void keepBox(LayerBox* k, uint16_t no, const float* box) {
    k->known = box != nullptr;
    k->no = no;
    if (box) memcpy(k->b, box, sizeof k->b);
}

static const float* boxOf(uint16_t no) {
    if (changeBox.known && changeBox.no == no) return changeBox.b;
    if (openBox.known && openBox.no == no) return openBox.b;
    return nullptr;
}

// Why `tool` on `head` isn't ready, as NACK text.
static void notReady(uint8_t head, uint8_t tool, char* why, size_t n) {
    if (toolsMounted(head) != tool)    snprintf(why, n, "tool %u not on head %u, mount it", tool, head);
    else if (!framesWorkZSet(head))    snprintf(why, n, "head %u z not zeroed, wzero z", head);
    else                               snprintf(why, n, "tool change not done");
}

// The layer's travel and cut heights inside Z's soft range at the selected
// head's work Z, the mesh's lowest and highest offset over the box included.
// Without a box (a resume whose layer's box isn't kept) only the records check.
static bool layerZFits(const LayerMotion& mo, const float* box, char* why, size_t n) {
    const CfgAxis* a = framesAxis(SLOT_Z);
    if (!box || !a || !a->softLimits || !(axes_homed & (1u << SLOT_Z))) return true;
    const float wx = framesWork(SLOT_X), wy = framesWork(SLOT_Y);
    float mlo, mhi;
    meshOffsetRange(wx + box[0], wx + box[1], wy + box[2], wy + box[3], &mlo, &mhi);
    float up, down;
    plannerLayerHeights(mo, &up, &down);
    const struct { const char* name; float z; } h[2] = { {"travel", up}, {"cut", down} };
    float lo, hi;
    // Z's max stays put, so the highest offset is the worst for it; the lowest
    // is for the min.
    if (framesTipRange(SLOT_Z, &lo, &hi, mhi))
        for (const auto& e : h)
            if (e.z + mhi > hi) { snprintf(why, n, "z %s %.2f mm over max, zero lower", e.name, e.z + mhi - hi); return false; }
    if (framesTipRange(SLOT_Z, &lo, &hi, mlo))
        for (const auto& e : h)
            if (e.z + mlo < lo) { snprintf(why, n, "z %s %.2f mm under min, zero higher", e.name, lo - e.z - mlo); return false; }
    return true;
}

// Hold the job for a tool change at this layer, the refusal saying why. False
// if no change could begin.
static bool holdForTool(const LayerHdr& l, uint16_t layerNo, uint32_t record, const float* box,
                        const char* why) {
    if (!toolChangeBegin(l.head, l.tool, layerNo, record)) {
        sendNack(MSEG_NACK_BAD_STATE, "no tool change");
        return false;
    }
    heldLayer = false;   // the job resumes at it, after the change
    keepBox(&changeBox, layerNo, box);
    sendNack(MSEG_NACK_TOOL_CHANGE, "%s", why);
    return true;
}

// Start or resume the layer on `l`'s tool and head. A head switch maps axes over
// the bus, so it happens here only while the bus is free (a paused job resuming);
// otherwise, with the tool not mounted on the head, or with the layer's heights
// outside Z's range, the job holds for a tool change and the header is NACKed,
// not consumed. `box` is the layer's, or null if unknown. False if refused.
static bool takeLayer(const LayerHdr& l, uint16_t layerNo, uint32_t record, const float* box) {
    const MachineCfg& c = machineCfg();
    uint8_t mounted[CFG_MAX_HEADS];
    for (uint8_t h = 0; h < CFG_MAX_HEADS; h++) mounted[h] = toolsMounted(h);
    LayerMotion mo;
    const LayerResult res = layerResolve(c, mounted, l, plannerMachineFeed(), &mo);
    switch (res) {
        case LAYER_OK:           break;
        case LAYER_NOT_MOUNTED:  break;
        case LAYER_TOOL_UNKNOWN: sendNack(MSEG_NACK_TOOL_UNKNOWN, "tool %u", l.tool); return false;
        case LAYER_NO_HEAD:      sendNack(MSEG_NACK_TOOL_UNAVAILABLE, "head %u not in config", l.head); return false;
        case LAYER_NO_A:         sendNack(MSEG_NACK_TOOL_UNAVAILABLE, "head %u has no a axis", l.head); return false;
        case LAYER_P_ZERO:       sendNack(MSEG_NACK_BAD_FIELD, "plunge depth must be over 0"); return false;
        case LAYER_P_OVERCUT:
            sendNack(MSEG_NACK_BAD_FIELD, "plunge %.2f mm into bed, max overcut %.2f",
                     l.p - l.thickness, machineCfg().maxOvercut);
            return false;
        case LAYER_BAD_CHAMBER:  sendNack(MSEG_NACK_BAD_FIELD, "chamber %u not on tool %u", l.chamber, l.tool); return false;
    }
    // In TOOL_WAIT only this header leaves: its tool mounted and zeroed, the
    // job goes back and the header is taken as any other.
    char why[NACK_TEXT_MAX + 1];
    // The first one after a reattach is the new session asking why it holds.
    if (toolChangeWaiting() && reattachHeld) {
        reattachHeld = false;
        if (toolsMounted(l.head) == l.tool && framesWorkZSet(l.head)) snprintf(why, sizeof why, "ready, Resume");
        else notReady(l.head, l.tool, why, sizeof why);
        sendNack(MSEG_NACK_TOOL_CHANGE, "%s", why);
        return false;
    }
    if (toolChangeWaiting() && !toolChangeLeave(l.head, l.tool)) {
        notReady(l.head, l.tool, why, sizeof why);
        sendNack(MSEG_NACK_TOOL_CHANGE, "%s", why);
        return false;
    }
    // Lifts and plunges are heights over the head's work Z: a head not zeroed
    // since its tool was mounted stops for it as for a mount.
    const bool ready = res == LAYER_OK && framesWorkZSet(l.head);

    // Checked before the select or the change, so a refused layer changes nothing.
    PlannerQueueResult r = plannerLayerCheck(mo.cutFeed, layerNo, record);
    if (r == PQ_OK && (!ready || l.head != framesSelected())) {
        if (!ready || !machineBusFree()) {
            if (!ready) notReady(l.head, l.tool, why, sizeof why);
            else        snprintf(why, sizeof why, "head %u waits for the bus to rest", l.head);
            holdForTool(l, layerNo, record, box, why);
            return false;
        }
        const char* sel = nullptr;
        axesSelectHead(l.head, &sel);
        if (!sel && framesSelected() != l.head) sel = "unmapped";
        if (sel) { sendNack(MSEG_NACK_AXIS_UNAVAILABLE, "head %u not selected: %s", l.head, sel); return false; }
    }
    // The heights need the layer's head selected: its work Z and Z range. A
    // zero that doesn't fit is cleared, so the change waits for a new one.
    if (r == PQ_OK && !layerZFits(mo, box, why, sizeof why)) {
        if (holdForTool(l, layerNo, record, box, why)) framesUnsetWorkZ(l.head);
        return false;
    }
    if (r == PQ_OK) r = plannerOpenLayer(mo, layerNo, record);
    if (r != PQ_OK) { plannerNack(r, true); return false; }
    curTool = l.tool;
    curHead = l.head;
    keepBox(&openBox, layerNo, box);
    return true;
}

// A TOOL_HDR after preflight opens the held layer, its bbox in reach from the
// origin as it stands.
static void layerTool(uint8_t id, uint8_t head, const float* box) {
    if (!heldLayer) { sendNack(MSEG_NACK_ORDER, "tool header with no layer held"); return; }
    bool seen = false;
    for (uint8_t i = 0; i < preCount; i++) seen = seen || preIds[i] == id;
    if (!seen) { sendNack(MSEG_NACK_TOOL_LIST, "tool %u not declared", id); return; }
    const CfgTool* t = configTool(machineCfg(), id);
    if (!t) { sendNack(MSEG_NACK_TOOL_UNKNOWN, "tool %u", id); return; }
    if (nackHeadFit(machineCfg(), *t, head, false)) return;
    for (uint8_t k = 0; k < 2; k++) {
        OriginRange r;
        const float work = framesWork(k);
        if (!toolOrigins(k, id, head, box[2 * k], box[2 * k + 1], &r)) {
            sendNack(MSEG_NACK_OUT_OF_RANGE, "%s no origin fits tool %u", axisName(k), id);
            return;
        }
        if (work < r.lo || work > r.hi) {
            sendNack(MSEG_NACK_OUT_OF_RANGE, "%s past %s with tool %u", axisName(k), work > r.hi ? "max" : "min", id);
            return;
        }
    }
    LayerHdr l = heldHdr;
    l.tool = id;
    l.head = head;
    if (!takeLayer(l, heldNo, heldRecord, box)) return;
    heldLayer = false;
    expectedSeq++;
    markAck();
}

static void acceptToolHdr() {
    if (pauseRequested) { sendNack(MSEG_NACK_PAUSED); return; }
    if (machineContext != CTX_JOB) { sendNack(MSEG_NACK_ORDER, "tool header outside a job"); return; }
    if (!machineCfgValid()) { sendNack(MSEG_NACK_NO_CONFIG, "no machine config, upload one"); return; }
    float box[4];
    memcpy(box, &pktBuf[4], sizeof box);
    bool good = true;
    for (uint8_t k = 0; k < 2; k++)
        good = good && isfinite(box[2 * k]) && isfinite(box[2 * k + 1]) && box[2 * k] <= box[2 * k + 1];
    const bool pre = inPreflight();
    if (!good) {
        if (pre) preflightFail(MSEG_NACK_BAD_FIELD, "layer box empty or inverted");
        else     sendNack(MSEG_NACK_BAD_FIELD, "layer box empty or inverted");
        return;
    }
    if (pre) preflightTool(pktBuf[1], pktBuf[3], box);
    else     layerTool(pktBuf[1], pktBuf[3], box);
}

static void acceptBezier() {
    if (pauseRequested) { sendNack(MSEG_NACK_PAUSED); return; }
    if (inPreflight()) { preflightFail(MSEG_NACK_ORDER, "record in preflight"); return; }
    if (machineContext != CTX_JOB) { sendNack(MSEG_NACK_ORDER, "record outside a job"); return; }
    if (heldLayer) { sendNack(MSEG_NACK_ORDER, "record before its tool header"); return; }
    if (!plannerLayerOpened()) { sendNack(MSEG_NACK_ORDER, "no layer open"); return; }

    planner::Bezier bz;
    const uint8_t* p = &pktBuf[3];
    for (int i = 0; i < 4; i++) {
        memcpy(&bz.p[i].x, p, 4); p += 4;
        memcpy(&bz.p[i].y, p, 4); p += 4;
    }
    memcpy(&bz.length,     p, 4); p += 4;
    memcpy(&bz.kappa_max,  p, 4); p += 4;
    memcpy(&bz.dkappa_max, p, 4); p += 4;
    memcpy(&bz.ts[1],      p, 4); p += 4;
    memcpy(&bz.ts[2],      p, 4); p += 4;
    uint16_t breakDist;
    int16_t sweepMin, sweepMax;
    memcpy(&breakDist,     p, 2); p += 2;
    memcpy(&sweepMin,      p, 2); p += 2;
    memcpy(&sweepMax,      p, 2);

    // Work → machine: a translation, so the analysed fields stand as sent.
    for (int i = 0; i < 4; i++) {
        planner::Vec2& q = bz.p[i];
        if (!inWorkArea(q.x, q.y)) { sendNack(MSEG_NACK_OUT_OF_RANGE, "past the work area"); return; }
        if (const char* why = framesToMachine(q.x, q.y, &q.x, &q.y)) { sendNack(MSEG_NACK_BAD_STATE, "%s", why); return; }
        if (framesCheckXY(q.x, q.y)) { sendNack(MSEG_NACK_OUT_OF_RANGE, "past the soft range"); return; }
    }

    const uint8_t flags = pktBuf[1];
    const PlannerQueueResult r = plannerQueueRecord(bz, flags & BEZIER_FLAG_START,
                                                    flags & BEZIER_FLAG_BREAK, flags & BEZIER_FLAG_END,
                                                    breakDist, sweepMin, sweepMax);
    if (r != PQ_OK) { plannerNack(r, false); return; }
    expectedSeq++;
    markAck();
}

// In JOB.PAUSED the layer resumes on the current tool and head; in TOOL_WAIT,
// on the change's, once it is back in PAUSED. Anywhere else it is new: held for
// its TOOL_HDR, and no layer numbers are compared, a retransmit stops at the
// seq guard.
static void acceptLayer() {
    if (pauseRequested) { sendNack(MSEG_NACK_PAUSED); return; }
    if (inPreflight()) { preflightFail(MSEG_NACK_ORDER, "layer header in preflight"); return; }
    if (machineContext != CTX_JOB) { sendNack(MSEG_NACK_ORDER, "layer header outside a job"); return; }
    if (jobReason == JOB_PLACE) { sendNack(MSEG_NACK_ORDER, "layer header in place"); return; }
    if (!machineCfgValid()) { sendNack(MSEG_NACK_NO_CONFIG, "no machine config, upload one"); return; }

    LayerHdr l;
    l.chamber = pktBuf[1];
    uint16_t layerNo;
    uint32_t record;
    memcpy(&layerNo, &pktBuf[3], 2);
    memcpy(&record,  &pktBuf[5], 4);
    memcpy(&l.feed,  &pktBuf[9], 4);
    memcpy(&l.p,     &pktBuf[13], 4);
    uint16_t um;
    memcpy(&um,      &pktBuf[17], 2);
    l.thickness = um * 0.001f;
    if (const char* field = layerBadField(l)) { sendNack(MSEG_NACK_BAD_FIELD, "%s", field); return; }

    if (jobReason == JOB_PAUSED) heldLayer = false;   // a pause drops the held layer
    if (jobReason == JOB_PAUSED) {
        l.tool = curTool;
        l.head = curHead;
        if (!takeLayer(l, layerNo, record, boxOf(layerNo))) return;
    } else if (toolChangeWaiting()) {
        toolChangeWant(&l.head, &l.tool);
        if (!takeLayer(l, layerNo, record, boxOf(layerNo))) return;
    } else {
        if (heldLayer) { sendNack(MSEG_NACK_ORDER, "layer header with one held"); return; }
        if (plannerInContour()) { sendNack(MSEG_NACK_ORDER, "layer inside a contour"); return; }
        heldHdr    = l;
        heldNo     = layerNo;
        heldRecord = record;
        heldLayer  = true;
    }
    expectedSeq++;
    markAck();
}

// ─── CFG_SET receiver (two-phase) ─────────────────────────────────────────────
// Phase 1: 8-byte header (length + crc32). Validate size and machine state, then
//          reply CFG_RDY (or CFG_NACK). A well-behaved host waits for CFG_RDY
//          before sending payload, so an early NACK cannot desync the stream.
// Phase 2: `length` payload bytes staged into configStageBuf(), CRC32 folded as
//          they land (one pass — the transfer-integrity gate), then decode and
//          validate (CFG_NACK_SCHEMA), commit, and re-commit the defaultHead
//          axis map from the new config before the ACK.
// A stalled transfer is aborted by dataPlaneTick() via the inter-byte timeout.

static void feedCfg(uint8_t b) {
    cfgLastMs = millis();

    if (cfgHdrIdx < sizeof(cfgHdr)) {           // ── phase 1: header ──
        cfgHdr[cfgHdrIdx++] = b;
        if (cfgHdrIdx < sizeof(cfgHdr)) return;
        memcpy(&cfgLen, &cfgHdr[0], 4);
        memcpy(&cfgCrc, &cfgHdr[4], 4);
        if (cfgLen == 0 || cfgLen > CFG_MAX_BYTES) {
            sendCfgNack(CFG_NACK_TOO_BIG); rxKind = RX_NONE; return;
        }
        if (!machineAtRest() || machineContext != CTX_IDLE) {
            sendCfgNack(CFG_NACK_BAD_STATE); rxKind = RX_NONE; return;
        }
        cfgRxCnt  = 0;
        cfgRunCrc = 0xFFFFFFFFu;
        sendCfgRdy();                           // go — host may now stream payload
        return;
    }

    configStageBuf()[cfgRxCnt] = b;             // ── phase 2: payload ──
    cfgRunCrc = crc32Byte(cfgRunCrc, b);
    if (++cfgRxCnt < cfgLen) return;

    rxKind = RX_NONE;                           // transfer complete
    if ((~cfgRunCrc) != cfgCrc) {               // final XOR, compare to host CRC
        sendCfgNack(CFG_NACK_CRC);
        return;
    }

    // A blob that does not decode never becomes the active config.
    if (machineCfgStage(configStageBuf(), cfgLen) != CFG_DEC_OK) {
        sendCfgNack(CFG_NACK_SCHEMA);
        return;
    }
    uint8_t nack;
    if (!configStoreCommit(cfgLen, cfgCrc, &nack)) { sendCfgNack(nack); return; }
    machineCfgAdopt();
    toolsReset();                           // its ids may name other tools
    sendCfgAck();
    // The boot sequence applies the new config: sweep, default map, `ready`.
    // Every push voids the datums, so no field has to be judged for whether it
    // invalidates one.
    soft_reset_requested = true;
}

// ─── CFG_GET responder ────────────────────────────────────────────────────────
// [CFG_DATA][length u32 LE][crc32 u32 LE][payload]. length 0 = no config stored.
// crc is the one verified at boot/commit; the payload streams from the file.
// A short read mid-stream cannot be signalled after the header, so it pads with
// zeros to keep the frame length and the host's CRC check rejects it.

static void handleCfgGet() {
    uint32_t len = g_cfg.valid ? g_cfg.length : 0u;
    uint32_t crc = g_cfg.valid ? g_cfg.crc32  : 0u;
    Serial.write(CFG_DATA);
    Serial.write((const uint8_t*)&len, 4);
    Serial.write((const uint8_t*)&crc, 4);

    uint8_t chunk[512];
    for (uint32_t off = 0; off < len; ) {
        uint32_t want = len - off < sizeof(chunk) ? len - off : sizeof(chunk);
        uint32_t got  = configStoreRead(off, chunk, want);
        if (got < want) memset(chunk + got, 0, want - got);
        Serial.write(chunk, want);
        off += want;
    }
}

// ─── Continuous jog ───────────────────────────────────────────────────────────
// ops/cjog.cpp; here only the replies.

static void cjogReply(uint8_t r) {
    if (r == CJOG_NO_REPLY) return;
    if (r == CJOG_ACK) { Serial.write(JOG_ACK); return; }
    const uint8_t f[2] = { JOG_NACK, r };
    Serial.write(f, 2);
}

static void acceptCjog() {
    const int8_t d[4] = { (int8_t)pktBuf[1], (int8_t)pktBuf[2], (int8_t)pktBuf[3], (int8_t)pktBuf[4] };
    cjogReply(cjogPacket(d, pktBuf[5], millis()));
}

// ─── Node flash ───────────────────────────────────────────────────────────────
// ops/nodeflash.cpp; here the records and their replies.

static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void putLe32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void acceptNodeflash() {
    const uint8_t st = machineView();
    if (st != STATE_NODEFLASH) { sendNack(MSEG_NACK_BAD_STATE, "%s", stateName(st)); return; }
    if (pktBuf[0] == NODEFLASH_READ_MAGIC) {
        const uint32_t start = le32(&pktBuf[1]), len = le32(&pktBuf[5]);
        if (!len || start % NODEFLASH_PAGE || len % NODEFLASH_PAGE) {
            sendNack(MSEG_NACK_BAD_FIELD, "range");
            return;
        }
        if (!nodeflashRead(start, len)) sendNack(MSEG_NACK_BUSY);
        return;
    }
    // A page: the next seq is the one after those already queued; another is a
    // stale retransmit, acked and dropped as in the job's stream.
    const uint8_t next = (uint8_t)(expectedSeq + nodeflashPending());
    if (pktBuf[BEZIER_SEQ_OFFSET] != next) { flushAck(); return; }
    const uint32_t addr = le32(&pktBuf[3]);
    if (addr % NODEFLASH_PAGE) { sendNack(MSEG_NACK_BAD_FIELD, "address"); return; }
    if (!nodeflashWrite(addr, &pktBuf[7])) sendNack(MSEG_NACK_FULL);
}

static void nodeflashEvents() {
    const NodeflashEvent ev = nodeflashPoll();
    switch (ev.kind) {
        case NF_NONE:
            return;
        case NF_WRITTEN:
            expectedSeq++;
            markAck();
            return;
        case NF_FAILED:
            sendNack(MSEG_NACK_NODE, "0x%05lx %s", (unsigned long)ev.addr, rpcResultText(ev.result));
            return;
        case NF_DATA: {
            static uint8_t f[NODEFLASH_DATA_SIZE];
            f[0] = NODEFLASH_DATA_MAGIC;
            putLe32(&f[1], ev.addr);
            memcpy(&f[5], ev.data, NODEFLASH_PAGE);
            f[NODEFLASH_DATA_SIZE - 1] = crc8(f, NODEFLASH_DATA_SIZE - 1);
            Serial.write(f, sizeof f);
            return;
        }
        case NF_READ_DONE: {
            uint8_t f[NODEFLASH_READ_END_SIZE];
            f[0] = NODEFLASH_READ_END_MAGIC;
            putLe32(&f[1], ev.crc);
            f[5] = crc8(f, 5);
            Serial.write(f, sizeof f);
            return;
        }
    }
}

// ─── Public Interface ─────────────────────────────────────────────────────────

bool dataPlaneConsume(uint8_t b) {
    switch (rxKind) {
        case RX_PACKET:  feedPacket(b);  return true;
        case RX_CFG:     feedCfg(b);     return true;
        case RX_NONE:    break;
    }

    // Idle — dispatch on the leading magic byte.
    if (b == BEZIER_MAGIC || b == LAYER_HDR_MAGIC || b == JOB_HDR_MAGIC ||
        b == TOOL_HDR_MAGIC || b == CJOG_MAGIC ||
        b == NODEFLASH_PAGE_MAGIC || b == NODEFLASH_READ_MAGIC) {
        pktBuf[0] = b;
        pktIdx    = 1;
        pktSize   = b == BEZIER_MAGIC         ? BEZIER_PACKET_SIZE
                  : b == LAYER_HDR_MAGIC      ? LAYER_HDR_PACKET_SIZE
                  : b == JOB_HDR_MAGIC        ? JOB_HDR_PACKET_SIZE
                  : b == TOOL_HDR_MAGIC       ? TOOL_HDR_PACKET_SIZE
                  : b == NODEFLASH_PAGE_MAGIC ? NODEFLASH_PAGE_SIZE
                  : b == NODEFLASH_READ_MAGIC ? NODEFLASH_READ_SIZE
                  :                             CJOG_PACKET_SIZE;
        pktLastMs = millis();
        rxKind    = RX_PACKET;
        return true;
    }
    if (b == CFG_SET_MAGIC) {
        cfgHdrIdx = 0;                          // payload counters init after header (phase 1)
        cfgLastMs = millis();
        rxKind    = RX_CFG;
        return true;
    }
    if (b == CFG_GET_MAGIC) {                    // synchronous — no receive state
        handleCfgGet();
        return true;
    }
    if (b == ABORT_MAGIC && machineContext == CTX_NODEFLASH) {
        nodeflashClose(false);                   // as nodeflash_end
        return true;
    }
    if (b == ABORT_MAGIC) {                      // synchronous — no receive state
        // Record intent only; Core 1 owns the ramp and the transition (Layer 5).
        // No reply: like `stop` this correlates nothing, and confirmation
        // arrives on the status plane as the state settles to IDLE.
        jobAbort();
        plannerEndContour();
        return true;
    }
    if (b == CJOG_STOP_MAGIC) {                  // synchronous — no reply
        cjogStop();
        return true;
    }
    if (b == SEQRESET_MAGIC) {                   // synchronous — no receive state
        dataPlaneResetSeq();                     // also drops any deferred ACK
        flushAck();                              // ACK(0) — immediate: it is the
        return true;                             // host's go-ahead, not a receipt
    }
    return false;                               // control-plane (text) byte
}

// Called every Core 0 loop pass, i.e. once the inbound stream has drained — which
// makes it both the flush point for deferred ACKs and the only place the
// byte-driven receivers can notice that nothing more is coming.
void dataPlaneTick() {
    // Never go idle dirty. The host may be waiting on exactly these ACKs to open
    // its window, so holding them while there is nothing left to read deadlocks
    // the stream. Deferral is only ever an optimisation over a busy wire.
    if (pendingAcks) flushAck();

    cjogReply(cjogTick(millis()));
    nodeflashEvents();

    if (rxKind == RX_CFG && (millis() - cfgLastMs) > CFG_RX_TIMEOUT_MS) {
        rxKind = RX_NONE;
        sendCfgNack(CFG_NACK_TIMEOUT);
    }

    // A half-received packet is unrecoverable: its remaining bytes are gone, and
    // whatever arrives next would be consumed as packet body and then fail CRC.
    // Drop it silently — the host is not waiting on a reply for a frame it never
    // finished sending, and its own ACK timeout will retransmit.
    if (rxKind == RX_PACKET && (millis() - pktLastMs) > PACKET_RX_TIMEOUT_MS) {
        rxKind = RX_NONE;
        pktIdx = 0;
    }
}

void dataPlaneReset() {
    rxKind      = RX_NONE;
    pktIdx      = 0;
    expectedSeq = 0;
    pendingAcks = 0;
    cfgHdrIdx   = 0;
    cfgRxCnt    = 0;
    plannerEndContour();
}

void dataPlaneResetSeq() {
    expectedSeq = 0;
    pendingAcks = 0;    // any deferred ACK names the pre-reset numbering
    plannerEndContour();
}

uint8_t dataPlaneExpectedSeq() {
    return expectedSeq;
}

uint32_t dataPlaneJobId() { return jobId; }
