#pragma once
#include <stdint.h>
#include "shared_state.h"

// core1_rpc.h — channel 1 of the core boundary: command/reply RPC.
//
// Core 0 is always the initiator; Core 1 never opens a transaction, it only
// answers. This header is the contract: ipc/core1_rpc.cpp is the client side
// (Core 0), core1/rpc_server.cpp the server side (Core 1).
//
// Carried on two pico_util queue_t rings rather than the hardware inter-core
// FIFO. pico/multicore.h calls those FIFOs "a very precious resource" and says
// "the majority of cases for transferring data between cores can be equally well
// handled by using a queue". Three concrete reasons here:
//
//   - RP2350's FIFO is 4 entries deep (RP2040's was 8), and the old FIFO_HOME
//     sequence pushed exactly 4 words back to back — precisely at capacity.
//   - arduino-pico uses the same hardware FIFO. RP2040Support.h's _MFIFO pushes
//     a _GOTOSLEEP sentinel for rp2040.idleOtherCore(). Latent rather than live
//     (this project hand-rolls the flash_op_requested handshake instead), but it
//     is a standing constraint on ever using the FIFO here.
//   - multicore_fifo_pop_blocking() has no timeout. A wedged Core 1 hangs Core 0
//     forever, which is what forced the IDLE/PAUSED/ALARM gate onto every relay
//     command in control_plane.cpp.

// ─── Request ──────────────────────────────────────────────────────────────────
// One shape for every bus transaction. The old encoding packed cmd, node and a
// single argument byte into one 32-bit word, which is why CMD_HOME_LEG (11 bytes of
// payload) and the debug step (an int32) each needed their own multi-word opcode
// in the FIFO_* namespace. A struct has room, so those opcodes are gone: `cmd`
// is always a CMD_* from common.h, and the arguments are just bytes.

// Sized by the largest thing that rides a request, which is no longer a node
// command payload: RPC_OP_PROBE_LEG marshals 19 bytes of leg parameters to Core
// 1 (rpcProbeLeg below). CMD_HOME_LEG's 11 is still the largest payload that
// goes on the WIRE, and the static_assert keeps the two from silently parting.
#define RPC_ARG_MAX      20
static_assert(RPC_ARG_MAX >= CMD_HOME_LEG_PAYLOAD_LEN,
              "RPC_ARG_MAX must still hold the largest node command payload");

// The probe leg is the largest LOCAL op, and it now fills the buffer exactly.
// Asserted because argLen is written by hand in rpcProbeLegStart: adding a field
// there and forgetting this would overflow args[] with no diagnostic at all.
#define RPC_PROBE_LEG_ARGLEN  20
static_assert(RPC_ARG_MAX >= RPC_PROBE_LEG_ARGLEN,
              "RPC_ARG_MAX must hold a ProbeLegReq -- raise it if a field was added");
#define RPC_PAYLOAD_MAX  32                     // max node reply payload

// What Core 1 should DO with this request. The old encoding had no such field,
// so a Core-1-local action (the debug step burst) had to disguise itself as a
// node opcode: FIFO_STEP_DEBUG = 0xF0 sat in the same byte as CMD_*, chosen to
// be a value the node protocol did not use yet. A separate field ends the
// shadowing -- `cmd` is now always a real CMD_*, and never has to be checked
// against a private range first.
typedef enum {
    RPC_OP_NODE = 0,     // relay `cmd` to `node` over RS485 and report the reply
    RPC_OP_STEP_DEBUG,   // Core-1-local: emit a stream-byte step burst, no reply
    // Core-1-local: run one probe leg under lockstep and REPLY with the result.
    // Unlike STEP_DEBUG this is not fire-and-forget -- a leg's outcome is the
    // entire point of running it, and Core 0's supervisor is waiting on it.
    RPC_OP_PROBE_LEG,
    // One page of a node's application flash, through nodeflashPages[args[0]]
    // at address args[1..4]: written as CMD_BOOT_WRITE chunks, acked once the
    // node has programmed it, or read as CMD_BOOT_READ chunks.
    RPC_OP_NODEFLASH_WRITE,
    RPC_OP_NODEFLASH_READ,
} RpcOp;

// ─── Node flash pages ────────────────────────────────────────────────────────
// Shared by the two cores. Safe without a lock: the node-flash context holds
// the machine still, one page op is in flight, and Core 0 touches a slot only
// while no op names it. The request queue's spinlock orders the accesses.
#define NODEFLASH_PAGE   512    // the node's flash page
#define NODEFLASH_CHUNK  240    // bytes per bus frame: 240 + 240 + 32
#define NODEFLASH_SLOTS  2      // one on the bus, one arriving
extern uint8_t nodeflashPages[NODEFLASH_SLOTS][NODEFLASH_PAGE];

// ─── Probe leg outcome (docs/tool_probe.md §5.10) ──────────────────────────────
// Split by WHERE TO LOOK, following LEGFAIL_*. The Z-datum column is the part
// that matters most: MOST probe failures do not destroy it, and only the two
// marked below do -- for the same reason in both cases, an unknown number of
// steps went unaccounted for.
#define PROBE_OK            0   // contacted and confirmed          datum intact
#define PROBE_BUDGET        1   // ran the budget, never contacted  datum intact
                                // tool length, bad travel figure, or dead switch
#define PROBE_POLL          2   // the vacuum stopped answering     datum intact
                                // the bus is the suspect; the motion may have
                                // been fine. Lockstep makes that stronger than
                                // LEGFAIL_POLL: the Pico physically cannot have
                                // emitted a step it did not get a reply for, so
                                // it stops at a count it knows exactly.
#define PROBE_CHATTER       3   // retry limit exhausted            datum intact
                                // switch or cable noise
#define PROBE_ALREADY_OPEN  4   // switch open at arm time          datum intact
#define PROBE_NOT_CLEARED   5   // retract done, switch still open  datum intact
#define PROBE_POS_MISMATCH  6   // node counter != dead reckoning   DATUM VOID
#define PROBE_DEADLINE      7   // supervisor timeout               DATUM VOID
                                // points at the emitter, not the switch
#define PROBE_ESTOP         8   // stopped by an estop mid-leg      DATUM VOID
                                // (the estop path voids it anyway, by its own
                                //  route -- named so the leg result does not
                                //  have to lie about why it stopped)

// True for the causes that lose the Z datum; the rest leave the measurement
// sound, so a probe failure does not void it wholesale.
static inline bool probeCauseVoidsDatum(uint8_t c) {
    return c == PROBE_POS_MISMATCH || c == PROBE_DEADLINE || c == PROBE_ESTOP;
}

const char* probeCauseText(uint8_t c);

struct ProbeLegReq {
    uint8_t  zSlot, vacSlot, vacNode;
    uint8_t  dir;             // 0/1, as `leg`
    // true = IGNORE the switch and run the budget out; false = stop when it
    // opens. Exactly stepper.cpp's homing split, and the budget means opposite
    // things in the two modes: a seek's is a runaway cap for a move the switch
    // was meant to cut short, a retract's IS the move.
    //
    // Decided by Core 0 from ONE real read of the switch at arm time, never from
    // the host's `intent` -- which is checked against that read, not used to
    // make it (§5.7). A declaration whose only job is to be contradicted must
    // not be the thing that decides.
    uint8_t  retract;
    uint16_t startUs;         // first step interval
    uint16_t ceilUs;          // interval floor == the feed CEILING (§2.3)
    uint16_t rampSteps;       // 0 = no ramp
    uint8_t  pollDiv;         // poll every N steps; 1 = every step
    uint32_t maxSteps;        // budget
    uint16_t deadlineUs;      // per-leg poll deadline — NOT RESPONSE_TIMEOUT_MS
    uint8_t  confirmPolls;    // zero-step confirm polls after a trigger (§5.9)
    uint8_t  retryLimit;      // how many noise retries before CHATTER
};

// What the leg did. `steps` is what was actually emitted on every path,
// including estop -- the caller decides what to do with it, and machinePos has
// already been advanced by exactly this much.
struct ProbeLegOut {
    uint8_t cause;            // PROBE_* (ipc/core1_rpc.h)
    uint8_t retries;          // noise retries spent; reported even on success
    uint8_t level;            // switch level at the end: 1 = open, 0 = closed
    int32_t steps;
};


typedef struct {
    uint8_t  op;                   // RpcOp
    uint8_t  cmd;                  // CMD_* (common.h) — RPC_OP_NODE only
    uint8_t  node;                 // bus id, or BUS_ADDR_BROADCAST
    uint16_t id;                   // echoed in the reply; 0 = fire-and-forget
    uint16_t session;              // node session token; 0 until §8.2 lands
    uint16_t timeoutMs;            // reply wait; 0 = RESPONSE_TIMEOUT_MS
    uint8_t  argLen;
    uint8_t  args[RPC_ARG_MAX];
} RpcRequest;

// How long rpcCall() waits before declaring Core 1 unresponsive.
//
// This is a WEDGE DETECTOR, not a latency budget. Core 1 services requests
// only between microsegments, so a request issued mid-stream legitimately
// waits out the queue -- measured at 4 s of it. The value is therefore well
// above any honest wait; what it buys over multicore_fifo_pop_blocking() is
// that it RETURNS, so a wedged Core 1 can no longer hang Core 0 forever.
//
// Callers that must stay responsive mid-job should use rpcStart/rpcFinish and
// keep running their loop, not shorten this.
#define RPC_CALL_TIMEOUT_MS 6000

// ─── Reply ────────────────────────────────────────────────────────────────────
// The result of a bus transaction is currently ONE BIT: Core 1 computes
// `rxLen != 0xFF ? 1u : 0u` at eleven sites and Core 0 reads `resp & 0xFFFF`.
// There is nowhere for a reason to live, which is why control_plane.cpp:405
// prints "nak_or_timeout" with a comment admitting the two cannot be told apart.
//
// An enum, so every call site is written against three cases from the start.
// RPC_NAK is unreachable until the node learns CMD_NAK (§8.1) — that is the
// point: adding it later is then a node-firmware change, not a 30-site rewrite.
typedef enum {
    RPC_OK = 0,      // node answered as expected
    RPC_TIMEOUT,     // no answer within RESPONSE_TIMEOUT_MS
    RPC_NAK,         // node refused — see nakReason (§8.1)
    RPC_BAD_REPLY,   // node answered, but not with something we can read:
                     // payload too short, or a shape this decoder does not know.
                     // Distinct from RPC_TIMEOUT on purpose — folding the two is
                     // exactly the nak_or_timeout conflation this module exists
                     // to remove, and "it is there but talking nonsense" wants a
                     // different response from "it is not there".
    RPC_PENDING,     // rpcFinish only: no reply yet
    RPC_EXCLUDED,    // rpcStart only: the node is excluded (rpcSetExcluded)
} RpcResult;

typedef struct {
    uint16_t  id;                        // echoes the request's
    uint8_t   cmd, node;                 // echoed so the caller can ASSERT, not
                                         // discard as `resp & 0xFFFF` did
    RpcResult result;
    uint8_t   nakReason;                 // valid only when result == RPC_NAK
    uint8_t   len;                       // payload bytes (0 for ack-only)
    uint8_t   payload[RPC_PAYLOAD_MAX];
} RpcReply;

// The word this result prints as: "ok", "timeout", "bad_reply", or
// "nak <reason>". One place, because eight call sites printed the literal
// "timeout" for every non-OK result and each would otherwise have to learn the
// new cases separately.
//
// Reads the reason from the LAST completed call, which is sound only because
// one transaction is in flight at a time (see rpcStart). Call it on the result
// you just received, before issuing another.
const char* rpcResultText(RpcResult r);

// The NAK_* reason of the last completed call, 0 unless it was RPC_NAK. Same
// rule as rpcResultText: read it before issuing another call.
uint8_t rpcLastNakReason(void);

// ─── Decoded node status ──────────────────────────────────────────────────────
// Every command that reports node state answers with the same bytes, from one
// serializer on the node (buildNodeStatus): [type][flags][type tail…], stepper
// tail [pos int32 BE][slot]. Decode once, here; consumers read st.pos and never
// buf[NS_STEP_POS]. The NS_* offsets do not leave this module.
//
// KEEP the `len` parameter. It lets the decoder branch on payload length and
// zero-fill absent fields, which is the difference between a staged firmware
// rollout and having to flash every node at once.
typedef struct {
    uint8_t  type;
    uint8_t  flags;                // NODE_FLAG_* from common.h
    uint16_t session;              // 0 until §8.2
    uint8_t  resetCause;           // SET_SESSION ack only (§8.2)
    uint8_t  fwId;                 // SET_SESSION ack only (§8.2)
    int32_t  pos;                  // stepper tail
    uint8_t  slot;                 // stepper tail
    bool     hasStepperTail;       // false when the payload stopped at [flags]
    int32_t  homeSpan;             // stepper tail, homing-capable boards only
    bool     hasHomeSpan;          // false on a node that cannot home
    int32_t  indexPos;             // stepper tail, rotary (Hall index) only —
                                   // NOT the same as `pos`: the sweep runs
                                   // through the dip, so it stops past it
    uint8_t  indexCause;           // ROTARY_IDX_* — indexPos is meaningful only
                                   // for ROTARY_IDX_OK
    bool     hasIndex;             // false on a node with no Hall index
    int16_t  hallRaw;              // live sensor value — bring-up diagnostic
    int16_t  hallBaseline;         // last sweep's away-from-magnet level
    uint8_t  homingKind;           // HOMING_KIND_*, declared by the node itself
    // Measured on the sweep, not configured. stepsPerRev is the mean interval
    // between index crossings; crossings is how many the sweep completed, which
    // is the only thing that separates "never saw the magnet" from "ran out of
    // budget" when the cause is notfound.
    int32_t  stepsPerRev;
    uint8_t  crossings;
    bool     hasLap;               // false on firmware older than the lap tail

    // The type-specific tail, verbatim, already offset past the generic head.
    // Decoding it means knowing what a vacuum node or a knife node puts there,
    // which is not this module's business -- so it hands the bytes on instead of
    // growing a case per node type.
    uint8_t  tail[RPC_PAYLOAD_MAX];
    uint8_t  tailLen;
} NodeStatus;

bool nodeStatusDecode(const uint8_t* buf, uint8_t len, NodeStatus* out);

// The word a ROTARY_IDX_* cause prints as. One place, for the same reason
// rpcResultText is one place.
const char* rotaryIdxCauseText(uint8_t cause);

// ─── Transport ────────────────────────────────────────────────────────────────
// Call once from setup(), before Core 1 launches.
void rpcInit(void);

// Discard every queued request and reply, and clear the in-flight claim.
// For the soft-reset path only, which parks Core 1 first -- there is no
// locking here, and none is needed while the far side cannot run.
void rpcReset(void);

// Stamp an id and post a request without waiting; `req->id` is ignored. Every
// op that replies gets a fresh id and the in-flight claim; RPC_OP_STEP_DEBUG
// gets 0 (fire-and-forget). *idOut receives the id to pass to rpcFinish.
// RPC_TIMEOUT if a transaction is already in flight or the queue is full.
//
// ONE TRANSACTION IN FLIGHT AT A TIME. The RS485 bus is serial, so serialising
// requests costs no throughput, and it buys two things: replies cannot arrive
// out of order, and the existing alarmAtEntry compare stays sufficient (Core 0
// cannot process the command that would clear an alarm while another command is
// outstanding). Do not relax this without revisiting both.
//
// A request addressed to an excluded node returns RPC_EXCLUDED without being
// posted; CMD_MAKE_SAFE is exempt.
RpcResult rpcStart(const RpcRequest* req, uint16_t* idOut);

// Bit n = bus id n is excluded (core0/ops/bus.h).
void rpcSetExcluded(uint16_t ids);

// The nodes in `ids` that answered a request with NAK_IN_BOOTLOADER since the
// last take; their bits are cleared (core0/ops/bus.h's busTick).
uint16_t rpcTakeResets(uint16_t ids);

// Collect the reply to `id`. Never blocks: RPC_PENDING until it arrives, then
// the reply's result, or RPC_BAD_REPLY if its echo does not match the request.
// Replies to other ids (late ones to an abandoned request) are discarded.
RpcResult rpcFinish(uint16_t id, RpcReply* out);

// Give up waiting on `id` and release the in-flight claim. Its reply, if it
// ever comes, is discarded by the next rpcFinish.
void rpcAbandon(uint16_t id);

// True while a started request has not been finished or abandoned.
bool rpcBusy(void);

// Start and wait. Convenience over start/finish for callers that have nothing
// else to do. Returns RPC_TIMEOUT if Core 1 does not answer within timeoutMs
// — which, unlike multicore_fifo_pop_blocking(), actually returns.
RpcResult rpcCall(const RpcRequest* req, RpcReply* out, uint32_t timeoutMs);

// ─── Convenience wrappers ─────────────────────────────────────────────────────
// Built on rpcCall. These are what most of control_plane.cpp calls.

// Ack-only command with at most one argument byte (PING, ENABLE, DISABLE,
// SERVO_SET, SSR_SET, KNIFE_OSC, KNIFE_BLOWER, LASER).
//
// `node` may be BUS_ADDR_BROADCAST, in which case nothing answers and RPC_OK
// degrades to "the frame was sent" — never "a node acted on it". Callers must
// not read a broadcast's RPC_OK as evidence of node state.
RpcResult rpcNodeCmd(uint8_t cmd, uint8_t node, uint8_t arg);

// The last CMD_LASER rpcNodeCmd sent `node`, as its ack left it; off once a
// make-safe of that node is confirmed (make-safe turns the laser off), or after
// the estop sweep. Unknown before the first CMD_LASER and after a refused or
// unanswered one. Not the pin: a rebooted node is off whatever this says, and
// a job's tool switching goes by Core 1's bus.
enum LaserState : uint8_t { LASER_UNKNOWN, LASER_OFF, LASER_ON };
LaserState rpcLaserState(uint8_t node);
// The estop sweep made every node safe: an on laser is off. Core 0.
void rpcLaserSwept(void);

// Command whose ack is a full status payload (NODE_STATUS, DATUM_SET, ENGAGE).
// Decodes on the way out, so callers never see raw bytes.
RpcResult rpcNodeStatus(uint8_t cmd, uint8_t node, uint8_t arg, NodeStatus* out);

// CMD_SWITCH_GET — replies with a single level byte.
RpcResult rpcSwitchGet(uint8_t node, uint8_t* level);

// CMD_BUS_STATS — the node's receive-error counters (include/common.h).
struct BusStats { uint16_t ferr, ovf, crc; };
RpcResult rpcBusStats(uint8_t node, BusStats* out);

// CMD_HOME_LEG. Core 1 only marshals: it does not know seek from retract, does not
// interpret the reply and runs no supervision. The node decides the mode from
// its own limit pin; Core 0 polls for the outcome. `intendedRetract` rides
// along unexamined -- it is Core 0's prediction for the node to check itself
// against, not a Core 1 concern.
RpcResult rpcHomeLeg(uint8_t node, uint8_t dir, bool intendedRetract,
                     uint16_t startIntervalUs, uint16_t floorIntervalUs,
                     uint16_t rampSteps, uint32_t maxSteps, NodeStatus* out);

// CMD_PARK_LEG: run to the absolute node counter `target`. Marshalling only.
RpcResult rpcParkLeg(uint8_t node, int32_t target, uint16_t startIntervalUs,
                     uint16_t floorIntervalUs, uint16_t rampSteps, NodeStatus* out);

// CMD_LEG_ABORT: stop the node's pulser, motor left energised.
RpcResult rpcLegAbort(uint8_t node, NodeStatus* out);

// ─── Server side (Core 1) ─────────────────────────────────────────────────────
// core1/rpc_server.cpp implements these; nothing on Core 0 calls them.

// Service at most one pending request: take it, run the bus transaction, post
// the reply. Returns false if there was nothing to do. Call from Core 1's loop
// AFTER the segment queue is drained -- a request must never delay a step.
bool rpcServerPoll(void);

// Queue accessors, so the server does not need the queue_t handles themselves.
bool rpcServerTake(RpcRequest* out);
bool rpcServerReply(const RpcReply* rep);

// ─── Debug step burst — fire-and-forget, no reply ─────────────────────────────
//
// Both parameters ride the request rather than sitting in shared globals, and
// that is not tidiness: a second burst issued before Core 1 picked up the first
// would otherwise have overwritten a shared rate and run burst #1 at burst #2's
// speed. Queued, each burst carries its own.
RpcResult rpcStepDebug(uint8_t slot, uint16_t sps, int32_t steps);

// ─── Probe leg — started, then finished by the Core 0 supervisor ─────────────
// Start/finish rather than rpcCall, and for the reason rpcCall's own comment
// gives: a leg runs for seconds and Core 0 must keep serving `get` and
// `stop` throughout. *idOut receives the id to pass to rpcFinish.
RpcResult rpcProbeLegStart(const ProbeLegReq* rq, uint16_t* idOut);

// Decode a collected reply's payload back into a result. False if the payload is
// not the shape this decoder knows.
bool rpcProbeLegDecode(const RpcReply* rep, ProbeLegOut* out);

// ─── Node flash page — started, then finished with rpcFinish ────────────────
// `op` is RPC_OP_NODEFLASH_WRITE or _READ; `addr` is page-aligned. Each chunk
// waits up to `timeoutMs` for the node. On a failure the reply's payload is
// the failing chunk's offset in the page, u16 big-endian.
RpcResult rpcNodeflashStart(uint8_t op, uint8_t node, uint8_t slot,
                            uint32_t addr, uint16_t timeoutMs, uint16_t* idOut);

// ─── Debug-step limits ───────────────────────────────────────────────────────
// Argument bounds for RPC_OP_STEP_DEBUG. Core 0 validates against these before
// posting and core1/emit/debug_step.cpp applies the default, so they are part
// of the channel-1 contract rather than either side's private business.
#define STEP_DEBUG_SPS       1000        // default emit rate (steps/sec)
#define STEP_DEBUG_SPS_MAX  60000        // must fit the 16-bit field; also stays
                                         // under the ~92k bytes/s the bus can do
                                         // at 921.6 kbaud (one byte per step)
#define STEP_DEBUG_MAX  100000000L       // ~28 min at the max rate — a ceiling on
                                         // typos, not on anything useful
